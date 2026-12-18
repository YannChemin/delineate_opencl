/*
 * MODULE:     delineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    delineatecl selftest: delineate the shipped tile, from its
 *             file and from memory, and compare the fields with the
 *             expected ones of that model (expected-MODEL.gpkg). The
 *             network runs in FP32 on any device, so a few detections near
 *             the confidence threshold may differ: the comparison matches
 *             fields by IoU and tolerates that. A model without a reference
 *             (one given by path) is only checked for file and memory runs
 *             giving the same fields.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cpl_conv.h>
#include <gdal.h>
#include <ogr_api.h>

#include "delineatecl.h"
#include "selftest.h"

#ifndef DELINEATECL_SELFTEST_DIR
#define DELINEATECL_SELFTEST_DIR "/usr/share/delineatecl/selftest"
#endif

/* Pass when this share of the expected fields has a match at this IoU,
 * and the counts differ by at most the larger of 2 and 10 %. */
#define MATCH_IOU 0.9
#define MATCH_SHARE 0.9

const char *selftest_default_dir(void)
{
    const char *e = getenv("DELINEATECL_SELFTEST_DIR");

    return e && *e ? e : DELINEATECL_SELFTEST_DIR;
}

typedef struct {
    OGRGeometryH *g;
    OGREnvelope *env;
    int n;
} geoms;

static void geoms_free(geoms *s)
{
    for (int i = 0; i < s->n; i++)
        OGR_G_DestroyGeometry(s->g[i]);
    free(s->g);
    free(s->env);
    memset(s, 0, sizeof(*s));
}

static int geoms_read(const char *path, geoms *s)
{
    GDALDatasetH ds =
        GDALOpenEx(path, GDAL_OF_VECTOR | GDAL_OF_READONLY, NULL, NULL, NULL);
    OGRLayerH l = ds ? GDALDatasetGetLayerByName(ds, "fields") : NULL;
    OGRFeatureH ft;
    long long cap;

    memset(s, 0, sizeof(*s));
    if (!l) {
        if (ds)
            GDALClose(ds);
        return -1;
    }
    cap = OGR_L_GetFeatureCount(l, TRUE);
    s->g = calloc((size_t)(cap > 0 ? cap : 1), sizeof(*s->g));
    s->env = calloc((size_t)(cap > 0 ? cap : 1), sizeof(*s->env));
    while (s->g && s->env && s->n < cap &&
           (ft = OGR_L_GetNextFeature(l)) != NULL) {
        OGRGeometryH g = OGR_F_GetGeometryRef(ft);

        if (g) {
            s->g[s->n] = OGR_G_Clone(g);
            OGR_G_GetEnvelope(s->g[s->n], &s->env[s->n]);
            s->n++;
        }
        OGR_F_Destroy(ft);
    }
    GDALClose(ds);
    return s->g && s->env ? 0 : -1;
}

/* Area of the polygon parts of g: the intersection of two fields that touch
 * is a line, or a collection mixing lines and polygons. */
static double surface_area(OGRGeometryH g)
{
    switch (wkbFlatten(OGR_G_GetGeometryType(g))) {
    case wkbPolygon:
    case wkbMultiPolygon:
        return OGR_G_Area(g);
    case wkbGeometryCollection: {
        double a = 0;

        for (int k = 0; k < OGR_G_GetGeometryCount(g); k++)
            a += surface_area(OGR_G_GetGeometryRef(g, k));
        return a;
    }
    default:
        return 0;
    }
}

static double iou(OGRGeometryH a, OGRGeometryH b)
{
    OGRGeometryH i = OGR_G_Intersection(a, b);
    const double ai = i ? surface_area(i) : 0;
    const double u = OGR_G_Area(a) + OGR_G_Area(b) - ai;

    if (i)
        OGR_G_DestroyGeometry(i);
    return u > 0 ? ai / u : 0;
}

/* Share of the expected fields with a field of got at IoU >= MATCH_IOU. */
static double matched_share(const geoms *exp, const geoms *got, int *matched)
{
    *matched = 0;
    for (int i = 0; i < exp->n; i++)
        for (int k = 0; k < got->n; k++) {
            const OGREnvelope *a = &exp->env[i], *b = &got->env[k];

            if (a->MaxX < b->MinX || b->MaxX < a->MinX || a->MaxY < b->MinY ||
                b->MaxY < a->MinY)
                continue;
            if (iou(exp->g[i], got->g[k]) >= MATCH_IOU) {
                (*matched)++;
                break;
            }
        }
    return exp->n ? (double)*matched / exp->n : 1;
}

/* The tile as bands x rows x cols bytes, with its georeferencing. */
static unsigned char *read_tile(const char *path, int *bands, int *rows,
                                int *cols, double gt[6], char **wkt)
{
    GDALDatasetH ds = GDALOpen(path, GA_ReadOnly);
    unsigned char *buf;

    if (!ds)
        return NULL;
    *bands = GDALGetRasterCount(ds);
    *rows = GDALGetRasterYSize(ds);
    *cols = GDALGetRasterXSize(ds);
    GDALGetGeoTransform(ds, gt);
    *wkt = strdup(GDALGetProjectionRef(ds));
    buf = malloc((size_t)*bands * *rows * *cols);
    if (buf && GDALDatasetRasterIO(ds, GF_Read, 0, 0, *cols, *rows, buf, *cols,
                                   *rows, GDT_Byte, *bands, NULL, 1, *cols,
                                   (GSpacing)*rows * *cols) != CE_None) {
        free(buf);
        buf = NULL;
    }
    GDALClose(ds);
    return buf;
}

static void usage(FILE *f)
{
    fprintf(f, "Usage: delineatecl selftest [-d DEVICE] [-p PROFILE] [-m "
               "MODEL] [--data DIR] [-v]\n"
               "Delineate the shipped tile with MODEL (default small) and "
               "compare the fields\n"
               "with the expected ones of that model (small, large or "
               "large_v2). Exit status\n"
               "0 passed, 1 failed, 77 skipped (no model).\n");
}

int cmd_selftest(int argc, char **argv)
{
    delineatecl_options o;
    delineatecl_ctx *ctx = NULL;
    delineatecl_result *res = NULL;
    const char *dir = selftest_default_dir(), *model = "small";
    char tile[PATH_MAX], expected[PATH_MAX], tmp[PATH_MAX], out[PATH_MAX + 16],
        simp[PATH_MAX + 32], err[1024] = "";
    const char *inputs[1], *models[1];
    char *path, *wkt = NULL;
    unsigned char *buf = NULL;
    geoms exp = {0}, got = {0};
    int rc = 1, matched, bands, rows, cols, have_tmp = 0, have_ref;
    long long nfile;
    double share, gt[6], area_file = 0, area_mem = 0;
    const delineatecl_run_info *ri;

    delineatecl_options_default(&o);
    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--device")) &&
            i + 1 < argc)
            o.device = argv[++i];
        else if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--profile")) &&
                 i + 1 < argc)
            o.profile = argv[++i];
        else if ((!strcmp(argv[i], "-m") || !strcmp(argv[i], "--model")) &&
                 i + 1 < argc)
            model = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc)
            dir = argv[++i];
        else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose"))
            o.verbose++;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        }
        else {
            usage(stderr);
            return 2;
        }
    }
    /* The data lie in a read-only, packaged folder: never write GDAL's
     * .aux.xml side files next to them. */
    CPLSetConfigOption("GDAL_PAM_ENABLED", "NO");
    snprintf(tile, sizeof(tile), "%s/tile.tif", dir);
    if (access(tile, R_OK) != 0) {
        fprintf(stderr, "delineatecl selftest: no tile.tif in %s\n", dir);
        return 1;
    }
    /* References exist for the named models only; a model given by path
     * has none. */
    snprintf(expected, sizeof(expected), "%s/expected-%s.gpkg", dir,
             strchr(model, '/') ? "" : model);
    have_ref = !strchr(model, '/') && access(expected, R_OK) == 0;
    path = delineatecl_find_model(model);
    if (!path) {
        printf("SKIP: model '%s' not found; install it with "
               "delineatecl-fetch %s\n",
               model, model);
        return 77;
    }
    free(path);
    models[0] = model;
    o.models = models;
    o.nmodels = 1;
    inputs[0] = tile;
    o.inputs = inputs;
    o.ninputs = 1;
    o.overwrite = 1;
    o.metamonitor = 0;

    ctx = delineatecl_ctx_create(&o, err, sizeof(err));
    if (!ctx) {
        printf("FAIL: device: %s\n", err);
        return 1;
    }
    printf("device %s (%s), profile %s, model %s\n",
           delineatecl_ctx_device_name(ctx), delineatecl_ctx_platform_name(ctx),
           delineatecl_ctx_profile(ctx), delineatecl_ctx_model_path(ctx, 0));

    {
        const char *t = getenv("TMPDIR");

        snprintf(tmp, sizeof(tmp), "%.4000s/delineatecl-selftest-XXXXXX",
                 t && *t ? t : "/tmp");
    }
    if (!mkdtemp(tmp)) {
        printf("FAIL: cannot create a temporary folder: %s\n", strerror(errno));
        goto done;
    }
    have_tmp = 1;
    snprintf(out, sizeof(out), "%s/fields.gpkg", tmp);
    snprintf(simp, sizeof(simp), "%s/fields.simp.gpkg", tmp);
    o.output = out;

    /* 1. From the file. */
    if (delineatecl_run_ctx(ctx, &o, err, sizeof(err)) < 0) {
        printf("FAIL: run: %s\n", err);
        goto done;
    }
    ri = delineatecl_ctx_last_run(ctx);
    nfile = ri->fields;
    area_file = ri->area_m2;
    if (!have_ref)
        printf("ok: file: %lld fields, %lld simplified, %.2f s (no reference "
               "for model %s: not compared)\n",
               nfile, ri->simplified_fields, ri->t_total, model);
    else {
        int tol, ok;

        if (geoms_read(expected, &exp) < 0 || geoms_read(out, &got) < 0) {
            printf("FAIL: cannot read %s or %s\n", expected, out);
            goto done;
        }
        share = matched_share(&exp, &got, &matched);
        tol = (int)fmax(2, ceil(0.1 * exp.n));
        ok = share >= MATCH_SHARE && llabs((long long)got.n - exp.n) <= tol;
        printf("%s: file: %d fields (expected %d), %d matched at IoU >= %.2f "
               "(%.0f %%), %lld simplified, %.2f s\n",
               ok ? "ok" : "FAIL", got.n, exp.n, matched, MATCH_IOU,
               100 * share, ri->simplified_fields, ri->t_total);
        if (!ok)
            goto done;
    }

    /* 2. From memory: the same fields as from the file. */
    buf = read_tile(tile, &bands, &rows, &cols, gt, &wkt);
    if (!buf) {
        printf("FAIL: cannot read %s\n", tile);
        goto done;
    }
    o.simplify = 0;
    if (delineatecl_fields_from_array(ctx, buf, bands, rows, cols,
                                      DELINEATECL_UINT8, gt, wkt, &o, &res, err,
                                      sizeof(err)) < 0) {
        printf("FAIL: in memory: %s\n", err);
        goto done;
    }
    for (long long i = 0; i < delineatecl_result_count(res); i++)
        area_mem += delineatecl_result_area(res, i);
    {
        const int ok = delineatecl_result_count(res) == nfile &&
                       fabs(area_mem - area_file) <= 1e-6 * area_file;

        printf("%s: memory: %lld fields, %.0f m2 (file: %lld, %.0f m2)\n",
               ok ? "ok" : "FAIL", delineatecl_result_count(res), area_mem,
               nfile, area_file);
        if (!ok)
            goto done;
    }
    printf("PASS\n");
    rc = 0;
done:
    geoms_free(&exp);
    geoms_free(&got);
    delineatecl_result_free(res);
    delineatecl_ctx_destroy(ctx);
    free(buf);
    free(wkt);
    if (have_tmp) {
        unlink(out);
        unlink(simp);
        rmdir(tmp);
    }
    return rc;
}
