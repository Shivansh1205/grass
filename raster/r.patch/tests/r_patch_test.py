# SPDX-FileCopyrightText: 2026 GRASS Development Team
# SPDX-License-Identifier: GPL-2.0-or-later

"""Tests of r.patch"""

import os

import numpy as np
import pytest

import grass.script as gs
from grass.tools import Tools

resource = pytest.importorskip("resource", reason="needs POSIX resource limits")

NUM_TILES = 40


@pytest.fixture(scope="module")
def tools(tmp_path_factory):
    project = tmp_path_factory.mktemp("r_patch") / "xy_test"
    gs.create_project(project)
    with (
        gs.setup.init(project, env=os.environ.copy()) as session,
        Tools(session=session) as tools,
    ):
        yield tools


@pytest.fixture(scope="module")
def tiles(tools):
    """Tiles one row high stacked from south to north, valued by their number"""
    names = []
    for i in range(1, NUM_TILES + 1):
        tools.g_region(n=i, s=i - 1, w=0, e=10, res=1)
        tools.r_mapcalc(expression=f"tile_{i} = {i}")
        names.append(f"tile_{i}")
    tools.g_region(n=NUM_TILES, s=0, w=0, e=10, res=1)
    return names


@pytest.fixture
def open_file_limit():
    """Lower the soft limit of open files inherited by the tools"""
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    # One thread needs fewer than this to patch all the tiles.
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(128, hard), hard))
    yield
    resource.setrlimit(resource.RLIMIT_NOFILE, (soft, hard))


def expected_tiles():
    """Row values of the tiles from north to south"""
    return np.repeat(np.arange(NUM_TILES, 0, -1), 10).reshape(NUM_TILES, 10)


@pytest.mark.parametrize("nprocs", [1, 4])
def test_tiles_with_open_file_limit(tools, tiles, open_file_limit, nprocs):
    """Inputs are not opened once for every thread"""
    tools.r_patch(input=tiles, output=f"tiles_{nprocs}", nprocs=nprocs)
    result = tools.r_mapcalc_simple(
        expression="A", a=f"tiles_{nprocs}", output=np.array
    )
    np.testing.assert_array_equal(result, expected_tiles())


@pytest.mark.parametrize("nprocs", [1, 3])
@pytest.mark.parametrize("use_zero", [False, True])
def test_overlapping_maps(tools, nprocs, use_zero):
    """Earlier inputs take precedence and later ones fill their gaps"""
    tools.g_region(n=6, s=0, w=0, e=4, res=1)
    transparent = "0" if use_zero else "null()"
    # The first map covers the region with a gap in every second row.
    tools.r_mapcalc(
        expression=f"first = if(row() % 2, 1, {transparent})", overwrite=True
    )
    # The second map covers only the west half and the middle rows.
    tools.g_region(n=4, s=2, w=0, e=2)
    tools.r_mapcalc(expression="second = 2.5", overwrite=True)
    tools.g_region(n=6, s=0, w=0, e=4)
    # The third map covers the region.
    tools.r_mapcalc(expression="third = 3", overwrite=True)

    tools.r_patch(
        input=["first", "second", "third"],
        output="patched",
        nprocs=nprocs,
        flags="z" if use_zero else None,
        overwrite=True,
    )
    result = tools.r_mapcalc_simple(expression="A", a="patched", output=np.array)
    expected = np.array(
        [
            [1, 1, 1, 1],
            [3, 3, 3, 3],
            [1, 1, 1, 1],
            [2.5, 2.5, 3, 3],
            [1, 1, 1, 1],
            [3, 3, 3, 3],
        ]
    )
    np.testing.assert_array_equal(result, expected)
