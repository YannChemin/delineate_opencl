/*
 * MODULE:     libdelineatecl tests
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    The public API as a C program sees it, linked to the shared
 *             library (so only exported symbols are reachable): versions,
 *             options by key, model folders, errors, and, when a device and
 *             the small model are available, two contexts delineating the
 *             selftest tile from memory at the same time in two threads.
 *
 * SPDX-License-Identifier: Unlicense
 *
 * Environment: DELINEATECL_SELFTEST_DIR (default data/selftest of the
 * source tree, given as argv[1] by CTest), YOLOCL_DEVICE.
 */

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gdal.h>

#include "delineatecl.h"

static int failures;

#define CHECK(c)                                                               \
    do {                                                                       \
        if (!(c)) {                                                            \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,   \
                    #c);                                                       \
            failures++;                                                        \
        }                                                                      \
    } while (0)

struct job {
    delineatecl_ctx *ctx;
    const unsigned char *buf;
    int bands, rows, cols;
    double gt[6];
    const char *wkt;
    long long n;
    double area;
    char err[512];
    int levels; /* Messages received by this context's log function. */
};

static void on_log(void *user, int level, const char *m)
{
    struct job *j = user;

    (void)level;
    (void)m;
    j->levels++;
}

static void *run_job(void *arg)
{
    struct job *j = arg;
    delineatecl_options o;
    delineatecl_result *r = NULL;
    const char *models[] = {"small"};

    delineatecl_options_default(&o);
    o.models = models;
    o.nmodels = 1;
    o.simplify = 0;
    o.metamonitor = 0;
    j->n = -1;
    if (delineatecl_fields_from_array(j->ctx, j->buf, j->bands, j->rows,
                                      j->cols, DELINEATECL_UINT8, j->gt, j->wkt,
                                      &o, &r, j->err, sizeof(j->err)) < 0)
        return NULL;
    j->n = delineatecl_result_count(r);
    for (long long i = 0; i < j->n; i++) {
        size_t len = 0;
        const unsigned char *w = delineatecl_result_polygon_wkb(r, i, &len);

        /* ISO WKB, little endian, polygon (3) or multipolygon (6). */
        if (!w || len < 9 || w[0] != 1 || (w[1] != 3 && w[1] != 6))
            j->n = -2;
        j->area += delineatecl_result_area(r, i);
    }
    delineatecl_result_free(r);
    return NULL;
}

static void two_contexts(const char *dir)
{
    char tile[4096], err[512];
    GDALDatasetH ds;
    unsigned char *buf;
    struct job j[2];
    pthread_t th[2];
    char *model = delineatecl_find_model("small");
    int bands, rows, cols;
    double gt[6];

    if (!model) {
        printf("skipped: two contexts (no small model)\n");
        return;
    }
    free(model);
    snprintf(tile, sizeof(tile), "%s/tile.tif", dir);
    GDALAllRegister();
    ds = GDALOpen(tile, GA_ReadOnly);
    if (!ds) {
        printf("skipped: two contexts (no %s)\n", tile);
        return;
    }
    bands = GDALGetRasterCount(ds);
    rows = GDALGetRasterYSize(ds);
    cols = GDALGetRasterXSize(ds);
    GDALGetGeoTransform(ds, gt);
    buf = malloc((size_t)bands * rows * cols);
    CHECK(GDALDatasetRasterIO(ds, GF_Read, 0, 0, cols, rows, buf, cols, rows,
                              GDT_Byte, bands, NULL, 1, cols,
                              (GSpacing)rows * cols) == CE_None);
    for (int k = 0; k < 2; k++) {
        delineatecl_options o;

        memset(&j[k], 0, sizeof(j[k]));
        delineatecl_options_default(&o);
        o.log = on_log;
        o.log_user = &j[k];
        o.verbose = 1;
        j[k].ctx = delineatecl_ctx_create(&o, err, sizeof(err));
        if (!j[k].ctx) {
            printf("skipped: two contexts (%s)\n", err);
            if (k)
                delineatecl_ctx_destroy(j[0].ctx);
            free(buf);
            GDALClose(ds);
            return;
        }
        j[k].buf = buf;
        j[k].bands = bands, j[k].rows = rows, j[k].cols = cols;
        memcpy(j[k].gt, gt, sizeof(gt));
        j[k].wkt = GDALGetProjectionRef(ds);
    }
    for (int k = 0; k < 2; k++)
        pthread_create(&th[k], NULL, run_job, &j[k]);
    for (int k = 0; k < 2; k++)
        pthread_join(th[k], NULL);
    for (int k = 0; k < 2; k++) {
        if (j[k].n < 0)
            fprintf(stderr, "context %d: %s\n", k, j[k].err);
        CHECK(j[k].n > 0);
        CHECK(j[k].levels > 0);
    }
    CHECK(j[0].n == j[1].n);
    CHECK(fabs(j[0].area - j[1].area) <= 1e-9 * j[0].area);
    printf("two contexts: %lld and %lld fields, %d and %d messages\n", j[0].n,
           j[1].n, j[0].levels, j[1].levels);
    for (int k = 0; k < 2; k++)
        delineatecl_ctx_destroy(j[k].ctx);
    free(buf);
    GDALClose(ds);
}

int main(int argc, char **argv)
{
    delineatecl_options o;
    char err[512], dir[4096], *saved_path;
    const char *sdir = argc > 1 ? argv[1] : "data/selftest";

    CHECK(delineatecl_abi_version() == DELINEATECL_ABI_VERSION);
    CHECK(!strcmp(delineatecl_version(), DELINEATECL_VERSION));
    CHECK(delineatecl_options_size() == sizeof(delineatecl_options));

    delineatecl_options_default(&o);
    CHECK(o.metamonitor == 1 && o.simplify == 1 &&
          fabsf(o.conf - 0.15f) < 1e-7);
    CHECK(delineatecl_options_set(&o, "merge_iou", "0.75", err, sizeof(err)) ==
          0);
    CHECK(o.merge_iou == 0.75);
    CHECK(delineatecl_options_set(&o, "filter_classes", "[1, 10]", err,
                                  sizeof(err)) == 0);
    CHECK(o.nfilter_classes == 2 && o.filter_classes[1] == 10);
    CHECK(delineatecl_options_set(&o, "nonsense", "1", err, sizeof(err)) < 0);
    CHECK(strstr(err, "nonsense") != NULL);

    /* Model folders: the environment first, then ~/models/delineate. */
    {
        const char *e = getenv("DELINEATECL_MODEL_PATH");

        saved_path = e ? strdup(e) : NULL;
    }
    setenv("DELINEATECL_MODEL_PATH", "/nonexistent/a:/nonexistent/b", 1);
    CHECK(delineatecl_model_dir(0, dir, sizeof(dir)) == 0 &&
          !strcmp(dir, "/nonexistent/a"));
    CHECK(delineatecl_model_dir(1, dir, sizeof(dir)) == 0 &&
          !strcmp(dir, "/nonexistent/b"));
    CHECK(delineatecl_model_dir(2, dir, sizeof(dir)) == 0 &&
          strstr(dir, "/models/delineate"));
    CHECK(delineatecl_model_dir(99, dir, sizeof(dir)) < 0);
    CHECK(delineatecl_find_model("no-such-model") == NULL);
    if (saved_path)
        setenv("DELINEATECL_MODEL_PATH", saved_path, 1);
    else
        unsetenv("DELINEATECL_MODEL_PATH");
    free(saved_path);

    /* Errors come back as messages, never as an exit. */
    delineatecl_options_default(&o);
    CHECK(delineatecl_run(&o, err, sizeof(err)) < 0);
    CHECK(err[0] != 0);
    CHECK(delineatecl_result_count(NULL) == 0);
    delineatecl_result_free(NULL);
    delineatecl_ctx_destroy(NULL);

    two_contexts(sdir);
    if (failures)
        fprintf(stderr, "%d checks failed\n", failures);
    else
        printf("api_test: all checks passed\n");
    return failures != 0;
}
