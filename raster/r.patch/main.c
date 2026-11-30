/****************************************************************************
 *
 * MODULE:       r.patch
 * AUTHOR(S):    Michael Shapiro, CERL (original contributor),
 *               Hamish Bowman <hamish_b yahoo.com>,
 *               Markus Neteler <neteler itc.it>,
 *               Glynn Clements <glynn gclements.plus.com>,
 *               Jachym Cepicky <jachym les-ejk.cz>,
 *               Jan-Oliver Wagner <jan intevation.de>,
 *               Huidae Cho <grass4u gmail.com>,
 *               Aaron Saw Min Sern (OpenMP parallelization)
 * PURPOSE:
 * SPDX-FileCopyrightText: 1999-2022 GRASS Development Team
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *****************************************************************************/

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <grass/gis.h>
#include <grass/glocale.h>
#include <grass/raster.h>

#include "local_proto.h"

/* Check if a map overlaps the rows from first to last in the window. */
static bool overlaps(const struct Cell_head *map,
                     const struct Cell_head *window, int first, int last)
{
    double north = Rast_row_to_northing(first, window);
    double south = Rast_row_to_northing(last, window) - window->ns_res;

    return south < map->north && north > map->south &&
           window->west < map->east && window->east > map->west;
}

int main(int argc, char *argv[])
{
    int **infd;
    struct Categories cats;
    struct Cell_stats **thread_statf;
    struct Colors colr;
    int cats_ok;
    int colr_ok;
    int outfd;
    RASTER_MAP_TYPE out_type, map_type;
    size_t out_cell_size, in_buf_size, out_buf_size;
    struct History history;
    void **presult, **patch;
    void *outbuf;
    int bufrows;
    int nfiles;
    char *rname;
    int i, t;
    int nprocs;
    int row, nrows, ncols;
    int use_zero, no_support;
    char *new_name;
    char **names;
    char **ptr;
    struct Cell_head window;
    struct Cell_head *cellhd;

    struct GModule *module;
    struct Flag *zeroflag, *nosupportflag;
    struct Option *opt1, *opt2, *threads, *memory;

    G_gisinit(argv[0]);

    module = G_define_module();
    G_add_keyword(_("raster"));
    G_add_keyword(_("geometry"));
    G_add_keyword(_("mosaicking"));
    G_add_keyword(_("merge"));
    G_add_keyword(_("patching"));
    G_add_keyword(_("aggregation"));
    G_add_keyword(_("series"));
    G_add_keyword(_("parallel"));
    module->description =
        _("Creates a composite raster map layer by using "
          "known category values from one (or more) map layer(s) "
          "to fill in areas of \"no data\" in another map layer.");

    /* Define the different options */

    opt1 = G_define_standard_option(G_OPT_R_INPUTS);
    opt1->description = _("Name of raster maps to be patched together");

    opt2 = G_define_standard_option(G_OPT_R_OUTPUT);
    opt2->description = _("Name for resultant raster map");

    threads = G_define_standard_option(G_OPT_M_NPROCS);
    memory = G_define_standard_option(G_OPT_MEMORYMB);

    /* Define the different flags */

    zeroflag = G_define_flag();
    zeroflag->key = 'z';
    zeroflag->description = _("Use zero (0) for transparency instead of NULL");

    nosupportflag = G_define_flag();
    nosupportflag->key = 's';
    nosupportflag->description = _("Do not create color and category files");

    if (G_parser(argc, argv))
        exit(EXIT_FAILURE);

    nprocs = G_set_omp_num_threads(threads);
    nprocs = Rast_disable_omp_on_mask(nprocs);
    if (nprocs < 1)
        G_fatal_error(_("<%d> is not valid number of nprocs."), nprocs);

    use_zero = (zeroflag->answer);
    no_support = (nosupportflag->answer);

    names = opt1->answers;

    out_type = CELL_TYPE;

    for (ptr = names, nfiles = 0; *ptr != NULL; ptr++, nfiles++)
        ;

    if (nfiles < 2)
        G_fatal_error(_("The minimum number of input raster maps is two"));

    /* The inputs are opened for each thread only while its rows overlap
     * them (see below), -1 marks an input which is not open. */
    infd = G_malloc(nprocs * sizeof(int *));
    for (t = 0; t < nprocs; t++) {
        infd[t] = G_malloc(nfiles * sizeof(int));
        for (i = 0; i < nfiles; i++)
            infd[t][i] = -1;
    }
    thread_statf = G_malloc(nprocs * (nfiles * sizeof(struct Cell_stats)));
    for (t = 0; t < nprocs; t++) {
        thread_statf[t] = G_malloc(nfiles * sizeof(struct Cell_stats));
    }
    cellhd = G_malloc(nfiles * sizeof(struct Cell_head));

    for (i = 0; i < nfiles; i++) {
        const char *name = names[i];
        int fd;

        fd = Rast_open_old(name, "");
        map_type = Rast_get_map_type(fd);
        Rast_close(fd);
        if (map_type == FCELL_TYPE && out_type == CELL_TYPE)
            out_type = FCELL_TYPE;
        else if (map_type == DCELL_TYPE)
            out_type = DCELL_TYPE;

        for (t = 0; t < nprocs; t++) {
            Rast_init_cell_stats(&thread_statf[t][i]);
        }

        Rast_get_cellhd(name, "", &cellhd[i]);
    }
    out_cell_size = Rast_cell_size(out_type);

    rname = opt2->answer;
    outfd = Rast_open_new(new_name = rname, out_type);

    presult = G_malloc(nprocs * sizeof *presult);
    patch = G_malloc(nprocs * sizeof *patch);
    for (t = 0; t < nprocs; t++) {
        presult[t] = Rast_allocate_buf(out_type);
    }
    for (t = 0; t < nprocs; t++) {
        patch[t] = Rast_allocate_buf(out_type);
    }

    Rast_get_window(&window);
    nrows = Rast_window_rows();
    ncols = Rast_window_cols();

    /* memory reserved for presult and patch */
    in_buf_size = out_cell_size * ncols * nprocs * 2;
    /* memory available for output buffer */
    out_buf_size = (size_t)atoi(memory->answer) * (1 << 20);
    /* size_t is unsigned, check if any memory is left for output buffer */
    if (out_buf_size <= in_buf_size)
        out_buf_size = 0;
    else
        out_buf_size -= in_buf_size;
    /* number of buffered output rows */
    bufrows = out_buf_size / (out_cell_size * ncols);
    /* set the output buffer rows to be at most covering the entire map */
    if (bufrows > nrows) {
        bufrows = nrows;
    }
    /* but at least the number of threads */
    if (bufrows < nprocs) {
        bufrows = nprocs;
    }

    outbuf = G_malloc(out_cell_size * ncols * bufrows);

    G_verbose_message(_("Percent complete..."));

    int computed = 0;
    int written = 0;

    while (written < nrows) {
        int start = written;
        int end = start + bufrows;
        int block;

        if (end > nrows)
            end = nrows;

        /* Each thread processes one block of consecutive rows. */
        block = (end - start + nprocs - 1) / nprocs;

        /* Open only the inputs which overlap the block of each thread, so
         * that tiles of a mosaic are not all open at once in every thread.
         * This is done outside of the parallel region because opening a
         * raster map may reallocate memory used by the reading threads.
         * Inputs are closed before others are opened to keep the number of
         * open files low. */
        for (t = 0; t < nprocs; t++) {
            int first = start + t * block;
            int last = MIN(first + block, end) - 1;

            for (i = 0; i < nfiles; i++) {
                if (infd[t][i] >= 0 &&
                    (first > last ||
                     !overlaps(&cellhd[i], &window, first, last))) {
                    Rast_close(infd[t][i]);
                    infd[t][i] = -1;
                }
            }
        }
        for (t = 0; t < nprocs; t++) {
            int first = start + t * block;
            int last = MIN(first + block, end) - 1;

            for (i = 0; i < nfiles; i++) {
                if (infd[t][i] < 0 && first <= last &&
                    overlaps(&cellhd[i], &window, first, last))
                    infd[t][i] = Rast_open_old(names[i], "");
            }
        }

#pragma omp parallel for schedule(static, 1) if (nprocs > 1)
        for (t = 0; t < nprocs; t++) {
            void *local_presult = presult[t];
            void *local_patch = patch[t];
            int *local_infd = infd[t];
            int first = start + t * block;
            int last = MIN(first + block, end) - 1;

            for (int row = first; row <= last; row++) {
                G_percent(computed, nrows, 2);
                /* Rows outside of an input map are null when read. */
                if (overlaps(&cellhd[0], &window, row, row))
                    Rast_get_row(local_infd[0], local_presult, row, out_type);
                else
                    Rast_set_null_value(local_presult, ncols, out_type);

                if (out_type == CELL_TYPE && !no_support) {
                    Rast_update_cell_stats((CELL *)local_presult, ncols,
                                           &thread_statf[t][0]);
                }
                for (int i = 1; i < nfiles; i++) {
                    if (!overlaps(&cellhd[i], &window, row, row))
                        continue;

                    Rast_get_row(local_infd[i], local_patch, row, out_type);
                    if (!do_patch(local_presult, local_patch,
                                  &(thread_statf[t][i]), ncols, out_type,
                                  out_cell_size, use_zero, no_support))
                        break;
                }
                void *p = G_incr_void_ptr(outbuf, out_cell_size *
                                                      (row - start) * ncols);
                memcpy(p, local_presult, out_cell_size * ncols);

#pragma omp atomic update
                computed++;
            }

        } /* end parallel region */

        for (row = start; row < end; row++) {
            void *p =
                G_incr_void_ptr(outbuf, out_cell_size * (row - start) * ncols);
            Rast_put_row(outfd, p, out_type);
        }

        written = end;

    } /* end while loop */
    G_percent(nrows, nrows, 2);

    for (t = 0; t < nprocs; t++) {
        G_free(patch[t]);
        G_free(presult[t]);
    }
    G_free(patch);
    G_free(presult);

    for (t = 0; t < nprocs; t++)
        for (i = 0; i < nfiles; i++)
            if (infd[t][i] >= 0)
                Rast_close(infd[t][i]);

    if (!no_support) {
        /*
         * build the new cats and colors. do this before closing the new
         * file, in case the new file is one of the patching files as well.
         */
        G_verbose_message(_("Creating support files for raster map <%s>..."),
                          new_name);

        if (out_type == CELL_TYPE) {
            merge_threads(thread_statf, nprocs, nfiles);
        }

        support(names, thread_statf[0], nfiles, &cats, &cats_ok, &colr,
                &colr_ok, out_type);
    }

    for (t = 0; t < nprocs; t++) {
        G_free(thread_statf[t]);
    }
    G_free(thread_statf);

    /* now close (and create) the result */
    Rast_close(outfd);
    if (!no_support) {
        if (cats_ok)
            Rast_write_cats(new_name, &cats);
        if (colr_ok)
            Rast_write_colors(new_name, G_mapset(), &colr);
    }

    Rast_short_history(new_name, "raster", &history);
    Rast_command_history(&history);
    Rast_write_history(new_name, &history);

    exit(EXIT_SUCCESS);
}
