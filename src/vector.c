/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Vector stages: the output GeoPackage, polygonisation of the
 *             region raster in blocks (PolygonizationWorker), hole removal
 *             and areas in EPSG:6933, and the merge of the fields cut by
 *             block and region edges (postdelineation_merge).
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cpl_conv.h>
#include <cpl_string.h>
#include <gdal_alg.h>

#include "internal.h"

OGRSpatialReferenceH srs_from_wkt(const char *wkt)
{
    OGRSpatialReferenceH s;

    if (!wkt || !wkt[0])
        return NULL;
    s = OSRNewSpatialReference(NULL);
    if (OSRSetFromUserInput(s, wkt) != OGRERR_NONE) {
        OSRDestroySpatialReference(s);
        return NULL;
    }
    OSRSetAxisMappingStrategy(s, OAMS_TRADITIONAL_GIS_ORDER);
    return s;
}

static OGRCoordinateTransformationH equal_area_ct(const char *wkt)
{
    OGRSpatialReferenceH src = srs_from_wkt(wkt);
    OGRSpatialReferenceH dst = OSRNewSpatialReference(NULL);
    OGRCoordinateTransformationH ct = NULL;

    if (src && OSRImportFromEPSG(dst, 6933) == OGRERR_NONE) {
        OSRSetAxisMappingStrategy(dst, OAMS_TRADITIONAL_GIS_ORDER);
        ct = OCTNewCoordinateTransformation(src, dst);
    }
    if (src)
        OSRDestroySpatialReference(src);
    OSRDestroySpatialReference(dst);
    return ct;
}

int gpkg_create(const char *path, const char *layer, const char *wkt, double vx,
                double vy, int overwrite, char *err, size_t errlen)
{
    GDALDriverH drv = GDALGetDriverByName("GPKG");
    GDALDatasetH ds;
    OGRSpatialReferenceH srs;
    OGRLayerH l;
    OGRFieldDefnH fd;
    char buf[64];

    if (access(path, F_OK) == 0) {
        if (!overwrite) {
            set_err(err, errlen, "%s already exists (use --overwrite)", path);
            return -1;
        }
        if (unlink(path) != 0) {
            set_err(err, errlen, "cannot remove %s", path);
            return -1;
        }
    }
    ds = GDALCreate(drv, path, 0, 0, 0, GDT_Unknown, NULL);
    if (!ds) {
        set_err(err, errlen, "cannot create %s: %s", path,
                CPLGetLastErrorMsg());
        return -1;
    }
    snprintf(buf, sizeof(buf), "%.17g", vx);
    GDALSetMetadataItem(ds, "VERTEX_STEP_X", buf, NULL);
    snprintf(buf, sizeof(buf), "%.17g", vy);
    GDALSetMetadataItem(ds, "VERTEX_STEP_Y", buf, NULL);
    srs = srs_from_wkt(wkt);
    l = GDALDatasetCreateLayer(ds, layer, srs, wkbPolygon, NULL);
    if (srs)
        OSRDestroySpatialReference(srs);
    if (!l) {
        set_err(err, errlen, "cannot create layer %s: %s", layer,
                CPLGetLastErrorMsg());
        GDALClose(ds);
        return -1;
    }
    fd = OGR_Fld_Create("id", OFTInteger);
    OGR_L_CreateField(l, fd, TRUE);
    OGR_Fld_Destroy(fd);
    fd = OGR_Fld_Create("bg", OFTInteger);
    OGR_Fld_SetSubType(fd, OFSTBoolean);
    OGR_L_CreateField(l, fd, TRUE);
    OGR_Fld_Destroy(fd);
    fd = OGR_Fld_Create("area", OFTReal);
    OGR_L_CreateField(l, fd, TRUE);
    OGR_Fld_Destroy(fd);
    GDALClose(ds);
    return 0;
}

/* PolygonizationWorker.remove_holes. Areas are float32, as there. */
double remove_holes(OGRGeometryH poly, double min_hole,
                    OGRCoordinateTransformationH ct, OGRGeometryH *out)
{
    OGRGeometryH a = OGR_G_Clone(poly);
    const int n = OGR_G_GetGeometryCount(poly);
    float total;
    OGRGeometryH np;

    OGR_G_Transform(a, ct);
    total = (float)OGR_G_Area(OGR_G_GetGeometryRef(a, 0));
    if (n == 1) {
        OGR_G_DestroyGeometry(a);
        *out = OGR_G_Clone(poly);
        return total;
    }
    np = OGR_G_CreateGeometry(wkbPolygon);
    OGR_G_AddGeometry(np, OGR_G_GetGeometryRef(poly, 0));
    for (int i = 1; i < n; i++) {
        const float ar = (float)OGR_G_Area(OGR_G_GetGeometryRef(a, i));

        if (ar < min_hole)
            continue;
        total -= ar;
        OGR_G_AddGeometry(np, OGR_G_GetGeometryRef(poly, i));
    }
    OGR_G_DestroyGeometry(a);
    *out = np;
    return total;
}

/* ------------------------------------------------------------------------
 * Polygonisation. */

struct feat {
    OGRGeometryH g;
    double area;
    int id, bg;
};

struct poly_job {
    const region_raster *rr;
    int y0, x0, y1, x1;
    double gt[6]; /* Of the block. */
    const char *wkt;
    const delineatecl_options *o;
    const double *amin; /* minimum_area, part, hole (scaled). */
    int middle;
    struct feat *f;
    int n, cap;
    char err[256];
};

static void poly_job_run(void *arg)
{
    struct poly_job *j = arg;
    const delineatecl_options *o = j->o;
    const int w = j->x1 - j->x0, h = j->y1 - j->y0;
    GDALDriverH mem = GDALGetDriverByName("MEM");
    GDALDriverH vmem = GDALGetDriverByName("Memory");
    GDALDatasetH r = NULL, m = NULL, v = NULL;
    OGRLayerH l;
    OGRFieldDefnH fd;
    OGRFeatureH ft;
    OGRCoordinateTransformationH ct = equal_area_ct(j->wkt);
    int32_t *buf = malloc(sizeof(int32_t) * (size_t)w * h);
    uint8_t *mk = malloc((size_t)w * h);

    if (!buf || !mk || !ct || !mem || !vmem) {
        snprintf(j->err, sizeof(j->err), "polygonisation set-up failed");
        goto done;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int32_t val =
                j->rr->inst[(size_t)(j->y0 + y) * j->rr->w + j->x0 + x];

            buf[(size_t)y * w + x] = val;
            mk[(size_t)y * w + x] = val < 0 || val > 1;
        }
    r = GDALCreate(mem, "", w, h, 1, GDT_Int32, NULL);
    m = GDALCreate(mem, "", w, h, 1, GDT_Byte, NULL);
    v = GDALCreate(vmem, "", 0, 0, 0, GDT_Unknown, NULL);
    if (!r || !m || !v ||
        GDALRasterIO(GDALGetRasterBand(r, 1), GF_Write, 0, 0, w, h, buf, w, h,
                     GDT_Int32, 0, 0) != CE_None ||
        GDALRasterIO(GDALGetRasterBand(m, 1), GF_Write, 0, 0, w, h, mk, w, h,
                     GDT_Byte, 0, 0) != CE_None) {
        snprintf(j->err, sizeof(j->err), "polygonisation set-up failed");
        goto done;
    }
    l = GDALDatasetCreateLayer(v, "p", NULL, wkbPolygon, NULL);
    fd = OGR_Fld_Create("value", OFTInteger);
    OGR_L_CreateField(l, fd, TRUE);
    OGR_Fld_Destroy(fd);
    if (GDALPolygonize(GDALGetRasterBand(r, 1), GDALGetRasterBand(m, 1), l, 0,
                       NULL, NULL, NULL) != CE_None) {
        snprintf(j->err, sizeof(j->err), "GDALPolygonize: %s",
                 CPLGetLastErrorMsg());
        goto done;
    }
    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        const int value = OGR_F_GetFieldAsInteger(ft, 0);
        OGRGeometryH g = OGR_F_GetGeometryRef(ft);
        OGREnvelope e;
        int touches, is_bg, is_mid;
        double area, min_hole;
        OGRGeometryH out;

        if ((value >= 0 && value < 2) || !g || OGR_G_IsEmpty(g)) {
            OGR_F_Destroy(ft);
            continue;
        }
        OGR_G_GetEnvelope(g, &e);
        touches = e.MinX <= 0 || e.MinY <= 0 || e.MaxX >= w || e.MaxY >= h;
        /* Pixel to map coordinates. */
        for (int ri = 0; ri < OGR_G_GetGeometryCount(g); ri++) {
            OGRGeometryH ring = OGR_G_GetGeometryRef(g, ri);

            for (int p = 0; p < OGR_G_GetPointCount(ring); p++) {
                const double px = OGR_G_GetX(ring, p), py = OGR_G_GetY(ring, p);

                OGR_G_SetPoint_2D(ring, p, j->gt[0] + px * j->gt[1],
                                  j->gt[3] + py * j->gt[5]);
            }
        }
        if (!OGR_G_IsValid(g)) {
            OGR_F_Destroy(ft);
            continue;
        }
        is_bg = value < 0;
        is_mid = is_bg && value > -j->middle;
        min_hole = !is_bg    ? j->amin[2]
                   : !is_mid ? o->minimum_background_field_hole_area_m2
                             : o->minimum_middleground_field_hole_area_m2;
        area = remove_holes(g, min_hole, ct, &out);
        OGR_F_Destroy(ft);
        if ((!is_bg && ((touches && area < j->amin[1]) ||
                        (!touches && area < j->amin[0]))) ||
            (is_bg && !is_mid && area < o->minimum_background_field_area_m2) ||
            (is_mid && area < o->minimum_middleground_field_area_m2)) {
            OGR_G_DestroyGeometry(out);
            continue;
        }
        if (grow((void **)&j->f, &j->cap, j->n + 1, sizeof(*j->f)) < 0) {
            OGR_G_DestroyGeometry(out);
            snprintf(j->err, sizeof(j->err), "out of memory");
            goto done;
        }
        {
            int id = touches ? -value : value;

            if (is_bg)
                id = -id;
            j->f[j->n].g = out;
            j->f[j->n].area = area;
            j->f[j->n].id = id;
            j->f[j->n].bg = is_bg;
            j->n++;
        }
    }
done:
    if (r)
        GDALClose(r);
    if (m)
        GDALClose(m);
    if (v)
        GDALClose(v);
    if (ct)
        OCTDestroyCoordinateTransformation(ct);
    free(buf);
    free(mk);
}

int region_polygonize(const region_raster *rr, const double gt[6],
                      const char *wkt, const delineatecl_options *o,
                      const double area_min[3], int middle_offset,
                      const int grid[2], pool *pl, const char *gpkg,
                      const char *layer, char *err, size_t errlen)
{
    const int ny = grid[0], nx = grid[1];
    const int di = rr->h / ny, dj = rr->w / nx;
    struct poly_job *jobs = calloc((size_t)ny * nx, sizeof(*jobs));
    GDALDatasetH ds = NULL;
    OGRLayerH l;
    int rc = -1;

    if (!jobs) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    for (int i = 0; i < ny; i++)
        for (int k = 0; k < nx; k++) {
            struct poly_job *j = &jobs[i * nx + k];

            j->rr = rr;
            j->y0 = di * i;
            j->y1 = i + 1 < ny ? j->y0 + di : rr->h;
            j->x0 = dj * k;
            j->x1 = k + 1 < nx ? j->x0 + dj : rr->w;
            j->gt[0] = gt[0] + gt[1] * (k * dj);
            j->gt[1] = gt[1];
            j->gt[3] = gt[3] + gt[5] * (i * di);
            j->gt[5] = gt[5];
            j->wkt = wkt;
            j->o = o;
            j->amin = area_min;
            j->middle = middle_offset;
            pool_submit(pl, poly_job_run, j);
        }
    pool_wait(pl);
    for (int i = 0; i < ny * nx; i++)
        if (jobs[i].err[0]) {
            set_err(err, errlen, "%s", jobs[i].err);
            goto done;
        }
    ds = GDALOpenEx(gpkg, GDAL_OF_VECTOR | GDAL_OF_UPDATE, NULL, NULL, NULL);
    l = ds ? GDALDatasetGetLayerByName(ds, layer) : NULL;
    if (!l) {
        set_err(err, errlen, "cannot open %s", gpkg);
        goto done;
    }
    if (OGR_L_StartTransaction(l) != OGRERR_NONE) {
        set_err(err, errlen, "cannot write to %s: %s", gpkg,
                CPLGetLastErrorMsg());
        goto done;
    }
    for (int i = 0; i < ny * nx; i++)
        for (int k = 0; k < jobs[i].n; k++) {
            OGRFeatureH ft = OGR_F_Create(OGR_L_GetLayerDefn(l));

            OGR_F_SetGeometry(ft, jobs[i].f[k].g);
            OGR_F_SetFieldInteger(ft, 0, jobs[i].f[k].id);
            OGR_F_SetFieldInteger(ft, 1, jobs[i].f[k].bg);
            OGR_F_SetFieldDouble(ft, 2, jobs[i].f[k].area);
            if (OGR_L_CreateFeature(l, ft) != OGRERR_NONE) {
                OGR_F_Destroy(ft);
                OGR_L_RollbackTransaction(l);
                set_err(err, errlen, "cannot write to %s: %s", gpkg,
                        CPLGetLastErrorMsg());
                goto done;
            }
            OGR_F_Destroy(ft);
        }
    if (OGR_L_CommitTransaction(l) != OGRERR_NONE) {
        set_err(err, errlen, "cannot write to %s: %s", gpkg,
                CPLGetLastErrorMsg());
        goto done;
    }
    rc = 0;
done:
    if (ds)
        GDALClose(ds);
    for (int i = 0; i < ny * nx; i++) {
        for (int k = 0; k < jobs[i].n; k++)
            OGR_G_DestroyGeometry(jobs[i].f[k].g);
        free(jobs[i].f);
    }
    free(jobs);
    return rc;
}

/* ------------------------------------------------------------------------
 * postdelineation_merge: fields with a non-positive id were cut by a block
 * or region edge; the parts of each (id, bg) are united, split into
 * polygons and filtered again. */

struct group {
    int id, bg;
    OGRGeometryH *g;
    int n, cap;
};

int postdelineation_merge(const char *gpkg, const char *layer, double min_area,
                          double min_hole, progress *pg, char *err,
                          size_t errlen)
{
    GDALDatasetH ds =
        GDALOpenEx(gpkg, GDAL_OF_VECTOR | GDAL_OF_UPDATE, NULL, NULL, NULL);
    OGRLayerH l = ds ? GDALDatasetGetLayerByName(ds, layer) : NULL;
    OGRFeatureH ft;
    OGRCoordinateTransformationH ct;
    struct group *gr = NULL;
    int ng = 0, gcap = 0, rc = -1;
    GIntBig *del = NULL, *keep = NULL, max_fid = 0;
    int ndel = 0, dcap = 0, nkeep = 0, kcap = 0, bad = 0;
    long long max_id;

    if (!l) {
        set_err(err, errlen, "cannot open %s", gpkg);
        if (ds)
            GDALClose(ds);
        return -1;
    }
    {
        char *wkt = NULL;
        OGRSpatialReferenceH s = OGR_L_GetSpatialRef(l);

        OSRExportToWkt(s, &wkt);
        ct = equal_area_ct(wkt);
        CPLFree(wkt);
    }
    if (!ct) {
        set_err(err, errlen, "no transformation to EPSG:6933");
        GDALClose(ds);
        return -1;
    }
    bad |= OGR_L_StartTransaction(l) != OGRERR_NONE;
    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        const GIntBig fid = OGR_F_GetFID(ft);
        const int id = OGR_F_GetFieldAsInteger(ft, 0);
        const int bg = OGR_F_GetFieldAsInteger(ft, 1);
        int k;

        max_fid = fid > max_fid ? fid : max_fid;
        if (id > 0) {
            if (grow((void **)&keep, &kcap, nkeep + 1, sizeof(GIntBig)) < 0)
                goto oom;
            keep[nkeep++] = fid;
            OGR_F_Destroy(ft);
            continue;
        }
        for (k = 0; k < ng; k++)
            if (gr[k].id == id && gr[k].bg == bg)
                break;
        if (k == ng) {
            if (grow((void **)&gr, &gcap, ng + 1, sizeof(*gr)) < 0)
                goto oom;
            memset(&gr[ng], 0, sizeof(*gr));
            gr[ng].id = id;
            gr[ng].bg = bg;
            ng++;
        }
        if (grow((void **)&gr[k].g, &gr[k].cap, gr[k].n + 1,
                 sizeof(OGRGeometryH)) < 0 ||
            grow((void **)&del, &dcap, ndel + 1, sizeof(GIntBig)) < 0)
            goto oom;
        gr[k].g[gr[k].n++] = OGR_G_Clone(OGR_F_GetGeometryRef(ft));
        del[ndel++] = fid;
        OGR_F_Destroy(ft);
    }
    /* id = fid for the complete fields. */
    for (int i = 0; i < nkeep; i++) {
        ft = OGR_L_GetFeature(l, keep[i]);
        OGR_F_SetFieldInteger64(ft, 0, keep[i]);
        bad |= OGR_L_SetFeature(l, ft) != OGRERR_NONE;
        OGR_F_Destroy(ft);
    }
    for (int i = 0; i < ndel; i++)
        bad |= OGR_L_DeleteFeature(l, del[i]) != OGRERR_NONE;
    /* New ids continue after every existing one. The reference starts
     * after the largest fid among the merged parts only, which can repeat
     * the id of a complete field. */
    max_id = max_fid;
    for (int k = 0; k < ng; k++) {
        OGRGeometryH merged = NULL;

        for (int i = 0; i < gr[k].n; i++) {
            OGRGeometryH c;

            if (!gr[k].g[i] || OGR_G_IsEmpty(gr[k].g[i]))
                continue;
            c = OGR_G_Buffer(gr[k].g[i], 0, 30);
            if (!merged)
                merged = c;
            else if (c) {
                OGRGeometryH u = OGR_G_Union(merged, c);

                OGR_G_DestroyGeometry(merged);
                OGR_G_DestroyGeometry(c);
                merged = u;
            }
        }
        if (merged && !OGR_G_IsEmpty(merged)) {
            const OGRwkbGeometryType t =
                wkbFlatten(OGR_G_GetGeometryType(merged));
            const int np = t == wkbPolygon ? 1 : OGR_G_GetGeometryCount(merged);

            if (t != wkbPolygon && t != wkbMultiPolygon) {
                set_err(err, errlen, "unexpected geometry type %s after union",
                        OGR_G_GetGeometryName(merged));
                OGR_G_DestroyGeometry(merged);
                OGR_L_RollbackTransaction(l);
                goto done;
            }
            for (int p = 0; p < np; p++) {
                OGRGeometryH part =
                    t == wkbPolygon ? merged : OGR_G_GetGeometryRef(merged, p);
                OGRGeometryH out;
                const double area = remove_holes(part, min_hole, ct, &out);

                if (area >= min_area) {
                    ft = OGR_F_Create(OGR_L_GetLayerDefn(l));
                    OGR_F_SetGeometry(ft, out);
                    OGR_F_SetFieldInteger64(ft, 0, ++max_id);
                    OGR_F_SetFieldInteger(ft, 1, gr[k].bg);
                    OGR_F_SetFieldDouble(ft, 2, area);
                    bad |= OGR_L_CreateFeature(l, ft) != OGRERR_NONE;
                    OGR_F_Destroy(ft);
                }
                OGR_G_DestroyGeometry(out);
            }
        }
        if (merged)
            OGR_G_DestroyGeometry(merged);
        progress_report(pg, "merging", (k + 1.0) / ng, NULL);
    }
    if (bad) {
        set_err(err, errlen, "cannot write to %s: %s", gpkg,
                CPLGetLastErrorMsg());
        OGR_L_RollbackTransaction(l);
        goto done;
    }
    if (OGR_L_CommitTransaction(l) != OGRERR_NONE) {
        set_err(err, errlen, "cannot write to %s: %s", gpkg,
                CPLGetLastErrorMsg());
        goto done;
    }
    GDALDatasetExecuteSQL(ds, "VACUUM", NULL, NULL);
    rc = 0;
    goto done;
oom:
    set_err(err, errlen, "out of memory");
    OGR_L_RollbackTransaction(l);
done:
    for (int k = 0; k < ng; k++) {
        for (int i = 0; i < gr[k].n; i++)
            if (gr[k].g[i])
                OGR_G_DestroyGeometry(gr[k].g[i]);
        free(gr[k].g);
    }
    free(gr);
    free(del);
    free(keep);
    OCTDestroyCoordinateTransformation(ct);
    GDALClose(ds);
    return rc;
}
