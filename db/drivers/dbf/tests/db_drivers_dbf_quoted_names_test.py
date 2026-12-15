# SPDX-FileCopyrightText: 2026 GRASS Development Team
# SPDX-License-Identifier: GPL-2.0-or-later

"""Tests of names in double quotes with the DBF database driver"""

import json
import os
from io import StringIO

import pytest

import grass.script as gs
from grass.tools import ToolError, Tools


@pytest.fixture(scope="module")
def tools(tmp_path_factory):
    """Tools in a session which uses the DBF driver for attributes"""
    project = tmp_path_factory.mktemp("dbf_quoted_names") / "xy_test"
    gs.create_project(project)
    with (
        gs.setup.init(project, env=os.environ.copy()) as session,
        Tools(session=session) as tools,
    ):
        tools.db_connect(driver="dbf", database="$GISDBASE/$LOCATION_NAME/$MAPSET/dbf/")
        yield tools


def select(tools, sql):
    return tools.db_select(sql=sql, format="json").json["records"]


def test_statements_with_quoted_names(tools):
    """Quoted names work in each statement and mean the same as unquoted ones"""
    tools.db_execute(sql='CREATE TABLE "quoted" ("cat" integer, "label" varchar(10))')
    tools.db_execute(sql='INSERT INTO "quoted" ("cat", "label") VALUES (1, \'a\')')
    tools.db_execute(sql="INSERT INTO quoted (cat, label) VALUES (2, 'b')")
    tools.db_execute(sql='UPDATE "quoted" SET "label" = \'c\' WHERE "cat" = 2')
    tools.db_execute(sql='ALTER TABLE "quoted" ADD COLUMN "value" double precision')
    tools.db_execute(sql='UPDATE quoted SET "value" = 0.5 WHERE cat = 1')
    tools.db_execute(sql='DELETE FROM "quoted" WHERE "label" IS NULL')
    assert select(
        tools, 'SELECT "cat", "label", "value" FROM "quoted" ORDER BY "cat" DESC'
    ) == [
        {"cat": 2, "label": "c", "value": None},
        {"cat": 1, "label": "a", "value": 0.5},
    ]
    assert select(tools, 'SELECT "cat" FROM quoted WHERE "label" = \'a\'') == [
        {"cat": 1}
    ]


def test_keyword_as_quoted_name(tools):
    """A keyword can be used as a name when it is quoted"""
    tools.db_execute(sql='CREATE TABLE keywords ("desc" integer)')
    tools.db_execute(sql='INSERT INTO keywords ("desc") VALUES (3)')
    assert select(tools, 'SELECT "desc" FROM keywords') == [{"desc": 3}]


@pytest.mark.parametrize("name", ['"cat', 'cat"', '""', '"1cat"', '"two words"'])
def test_invalid_quoted_name_is_rejected(tools, name):
    tools.db_execute(sql="CREATE TABLE invalid (cat integer)")
    try:
        with pytest.raises(ToolError):
            tools.db_select(sql=f"SELECT {name} FROM invalid")
    finally:
        tools.db_execute(sql="DROP TABLE invalid")


def test_add_column_to_vector_map(tools):
    """v.db.addcolumn quotes the names of the new columns"""
    tools.v_in_ascii(input=StringIO("1|1\n2|2\n"), output="points")
    tools.v_db_addtable(map="points")
    tools.v_db_addcolumn(map="points", columns="height double precision")
    assert "height" in tools.v_info(map="points", flags="c").text


def test_import_with_attributes(tools, tmp_path):
    """v.in.ogr quotes the names of the columns it creates"""
    geojson = tmp_path / "points.geojson"
    features = [
        {
            "type": "Feature",
            "geometry": {"type": "Point", "coordinates": [1, 1]},
            "properties": {"label": "a", "count": 5},
        }
    ]
    geojson.write_text(
        json.dumps({"type": "FeatureCollection", "features": features}),
        encoding="utf-8",
    )
    tools.v_in_ogr(input=geojson, output="imported", flags="o")
    assert select(tools, "SELECT label, count FROM imported") == [
        {"label": "a", "count": 5}
    ]
