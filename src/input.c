/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Input rasters: compatibility checks, mosaic bounds and scale,
 *             normalisation bounds (DataAnalyser), the tile plan of a region
 *             (ExecutionPlanner) and the image cache that tiles are cut from
 *             (DataLoaderCached).
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cpl_conv.h>

#include "cvport.h"
#include "internal.h"

/* Python's floor division. */
static int floordiv(int a, int b)
{
    int q = a / b;

    if ((a % b != 0) && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static char *dupstr(const char *s)
{
    return s ? strdup(s) : NULL;
}

void input_free(input_set *in)
{
    for (int i = 0; i < in->n; i++)
        free(in->paths[i]);
    free(in->paths);
    free(in->xsize);
    free(in->ysize);
    free(in->offx);
    free(in->offy);
    free(in->wkt);
    memset(in, 0, sizeof(*in));
}

/* DataAnalyser.evaluate_pixel_size: pixel width and height in metres. */
static void pixel_size_m(GDALDatasetH ds, double *wm, double *hm)
{
    double gt[6];
    OGRSpatialReferenceH srs = srs_from_wkt(GDALGetProjectionRef(ds));
    const double wu = fabs((GDALGetGeoTransform(ds, gt), gt[1]));
    const double hu = fabs(gt[5]);

    if (srs && OSRIsProjected(srs)) {
        const double s = OSRGetLinearUnits(srs, NULL);

        *wm = wu * s;
        *hm = hu * s;
    }
    else {
        const double s = srs ? OSRGetAngularUnits(srs, NULL) : M_PI / 180;
        const double cy = gt[3] + GDALGetRasterXSize(ds) / 2.0 * gt[4] +
                          GDALGetRasterYSize(ds) / 2.0 * gt[5];
        const double lat_m = 6371000.0 * s;

        *wm = wu * lat_m * cos(cy * s);
        *hm = hu * lat_m;
    }
    if (srs)
        OSRDestroySpatialReference(srs);
}

int input_open(input_set *in, const delineatecl_options *o, char *err,
               size_t errlen)
{
    double gt0[6];

    memset(in, 0, sizeof(*in));
    in->n = o->ninputs;
    in->paths = calloc((size_t)in->n, sizeof(char *));
    in->xsize = calloc((size_t)in->n, sizeof(int));
    in->ysize = calloc((size_t)in->n, sizeof(int));
    in->offx = calloc((size_t)in->n, sizeof(int));
    in->offy = calloc((size_t)in->n, sizeof(int));
    if (!in->paths || !in->xsize || !in->ysize || !in->offx || !in->offy) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    in->bounds[0] = in->bounds[1] = INFINITY;
    in->bounds[2] = in->bounds[3] = -INFINITY;
    for (int i = 0; i < in->n; i++) {
        GDALDatasetH ds = GDALOpen(o->inputs[i], GA_ReadOnly);
        double gt[6];
        const char *wkt;

        in->paths[i] = dupstr(o->inputs[i]);
        if (!ds) {
            set_err(err, errlen, "cannot open %s: %s", o->inputs[i],
                    CPLGetLastErrorMsg());
            return -1;
        }
        if (GDALGetGeoTransform(ds, gt) != CE_None || gt[2] != 0 ||
            gt[4] != 0) {
            GDALClose(ds);
            set_err(err, errlen,
                    "%s: no north-up geotransform; the delineation needs "
                    "georeferenced rasters",
                    o->inputs[i]);
            return -1;
        }
        for (int b = 0; b < 3; b++)
            if (o->bands[b] < 1 || o->bands[b] > GDALGetRasterCount(ds)) {
                set_err(err, errlen, "%s has %d bands; band %d requested",
                        o->inputs[i], GDALGetRasterCount(ds), o->bands[b]);
                GDALClose(ds);
                return -1;
            }
        if (o->nodata_band > GDALGetRasterCount(ds)) {
            set_err(err, errlen, "%s has no band %d (nodata_band)",
                    o->inputs[i], o->nodata_band);
            GDALClose(ds);
            return -1;
        }
        wkt = GDALGetProjectionRef(ds);
        if (i == 0) {
            in->wkt = dupstr(wkt);
            in->px = gt[1];
            in->py = gt[5];
            in->type = GDALGetRasterDataType(GDALGetRasterBand(ds, 1));
            memcpy(gt0, gt, sizeof(gt0));
            if (!wkt || !wkt[0]) {
                set_err(err, errlen, "%s has no coordinate reference system",
                        o->inputs[i]);
                GDALClose(ds);
                return -1;
            }
        }
        else if (strcmp(wkt, in->wkt) || gt[1] != in->px || gt[5] != in->py ||
                 GDALGetRasterDataType(GDALGetRasterBand(ds, 1)) != in->type) {
            set_err(err, errlen,
                    "incompatible inputs: %s and %s differ in CRS, pixel size "
                    "or data type",
                    o->inputs[0], o->inputs[i]);
            GDALClose(ds);
            return -1;
        }
        in->xsize[i] = GDALGetRasterXSize(ds);
        in->ysize[i] = GDALGetRasterYSize(ds);
        {
            const double minx = gt[0], maxx = gt[0] + in->xsize[i] * gt[1];
            const double miny = gt[3] + in->ysize[i] * gt[5], maxy = gt[3];

            in->bounds[0] = fmin(in->bounds[0], minx);
            in->bounds[1] = fmin(in->bounds[1], miny);
            in->bounds[2] = fmax(in->bounds[2], maxx);
            in->bounds[3] = fmax(in->bounds[3], maxy);
        }
        if (i == 0) {
            double wm, hm;

            pixel_size_m(ds, &wm, &hm);
            in->area_coeff = wm * hm / 100;
            if (o->super_resolution > 0)
                in->tile_size = TILE_PX / o->super_resolution;
            else
                in->tile_size = 0.5 * (wm + hm) < 4 ? 512 : 256;
            if (o->tile_size > 0)
                in->tile_size = o->tile_size;
            if (in->tile_size <= 0 || TILE_PX % in->tile_size) {
                set_err(err, errlen,
                        "tile size %d does not divide the model input %d; "
                        "use a power of two",
                        in->tile_size, TILE_PX);
                GDALClose(ds);
                return -1;
            }
            in->scale = TILE_PX / in->tile_size;
        }
        GDALClose(ds);
    }
    for (int i = 0; i < in->n; i++) {
        GDALDatasetH ds = GDALOpen(in->paths[i], GA_ReadOnly);
        double gt[6];

        GDALGetGeoTransform(ds, gt);
        in->offx[i] = (int)nearbyint((gt[0] - in->bounds[0]) / in->px);
        in->offy[i] = (int)nearbyint((in->bounds[3] - gt[3]) / fabs(in->py));
        GDALClose(ds);
    }
    in->full_w =
        in->scale * (int)ceil((in->bounds[2] - in->bounds[0]) / in->px);
    in->full_h =
        in->scale * (int)ceil((in->bounds[3] - in->bounds[1]) / fabs(in->py));
    (void)gt0;
    return 0;
}

/* ------------------------------------------------------------------------
 * Normalisation bounds: 1st and 99th percentiles of the positive values,
 * per band and file, averaged over the files (np.percentile, linear). */

static double percentile_sorted(const double *a, long n, double p)
{
    const double r = p / 100.0 * (n - 1);
    const long lo = (long)floor(r), hi = lo + 1 < n ? lo + 1 : lo;

    return a[lo] + (a[hi] - a[lo]) * (r - lo);
}

/* k-th smallest value of a histogram over 0..65535 (counts in h). */
static double hist_kth(const long long *h, long long k)
{
    long long c = 0;

    for (int v = 0; v < 65536; v++) {
        c += h[v];
        if (c > k)
            return v;
    }
    return 65535;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static int band_percentiles(GDALRasterBandH b, double *p1, double *p99,
                            char *err, size_t errlen)
{
    const int w = GDALGetRasterBandXSize(b), h = GDALGetRasterBandYSize(b);
    const GDALDataType t = GDALGetRasterDataType(b);
    const int integer16 = t == GDT_UInt16 || t == GDT_Int16;

    if (integer16) {
        long long *hist = calloc(65536, sizeof(long long)), n = 0;
        int32_t *row = malloc(sizeof(int32_t) * w);

        if (!hist || !row) {
            free(hist);
            free(row);
            set_err(err, errlen, "out of memory");
            return -1;
        }
        for (int y = 0; y < h; y++) {
            if (GDALRasterIO(b, GF_Read, 0, y, w, 1, row, w, 1, GDT_Int32, 0,
                             0) != CE_None) {
                free(hist);
                free(row);
                set_err(err, errlen, "read error: %s", CPLGetLastErrorMsg());
                return -1;
            }
            for (int x = 0; x < w; x++)
                if (row[x] > 0) {
                    hist[row[x]]++;
                    n++;
                }
        }
        free(row);
        if (n == 0) {
            free(hist);
            set_err(err, errlen,
                    "a band has no positive value; give min and "
                    "max explicitly");
            return -1;
        }
        for (int q = 0; q < 2; q++) {
            const double r = (q ? 99.0 : 1.0) / 100.0 * (n - 1);
            const long long lo = (long long)floor(r);
            const double a = hist_kth(hist, lo);
            const double c = hist_kth(hist, lo + 1 < n ? lo + 1 : lo);

            *(q ? p99 : p1) = a + (c - a) * (r - lo);
        }
        free(hist);
        return 0;
    }
    {
        double *v = malloc(sizeof(double) * (size_t)w * h);
        long n = 0;

        if (!v) {
            set_err(err, errlen, "out of memory reading a %dx%d band", w, h);
            return -1;
        }
        if (GDALRasterIO(b, GF_Read, 0, 0, w, h, v, w, h, GDT_Float64, 0, 0) !=
            CE_None) {
            free(v);
            set_err(err, errlen, "read error: %s", CPLGetLastErrorMsg());
            return -1;
        }
        for (long i = 0; i < (long)w * h; i++)
            if (v[i] > 0 && !isnan(v[i]))
                v[n++] = v[i];
        if (n == 0) {
            free(v);
            set_err(err, errlen,
                    "a band has no positive value; give min and "
                    "max explicitly");
            return -1;
        }
        qsort(v, (size_t)n, sizeof(double), cmp_double);
        *p1 = percentile_sorted(v, n, 1);
        *p99 = percentile_sorted(v, n, 99);
        free(v);
        return 0;
    }
}

int input_norm_bounds(input_set *in, const delineatecl_options *o, progress *pg,
                      char *err, size_t errlen)
{
    if (o->has_minmax) {
        memcpy(in->min, o->min, sizeof(in->min));
        memcpy(in->max, o->max, sizeof(in->max));
        return 0;
    }
    if (in->type == GDT_Byte) {
        for (int b = 0; b < 3; b++)
            in->min[b] = 0, in->max[b] = 255;
        return 0;
    }
    for (int b = 0; b < 3; b++)
        in->min[b] = in->max[b] = 0;
    for (int i = 0; i < in->n; i++) {
        GDALDatasetH ds = GDALOpen(in->paths[i], GA_ReadOnly);

        for (int b = 0; b < 3; b++) {
            double p1, p99;

            if (band_percentiles(GDALGetRasterBand(ds, o->bands[b]), &p1, &p99,
                                 err, errlen) < 0) {
                GDALClose(ds);
                return -1;
            }
            in->min[b] += p1 / in->n;
            in->max[b] += p99 / in->n;
        }
        GDALClose(ds);
        progress_report(pg, "normalisation", (i + 1.0) / in->n, in->paths[i]);
    }
    for (int b = 0; b < 3; b++)
        if (!(in->max[b] > in->min[b])) {
            set_err(err, errlen,
                    "band %d: normalisation bounds %g..%g are empty; give min "
                    "and max explicitly",
                    o->bands[b], in->min[b], in->max[b]);
            return -1;
        }
    return 0;
}

/* ------------------------------------------------------------------------
 * ExecutionPlanner.get_plan. */

int plan_region(const input_set *in, const delineatecl_options *o, int rx,
                int ry, int rw, int rh, int tile, double tile_step,
                plan_entry **out)
{
    const int step = (int)(tile * tile_step);
    int steps, n = 0, cap = 0;
    plan_entry *p = NULL;

    *out = NULL;
    if (step <= 0)
        return -1;
    steps = tile / step + (tile % step != 0);
    for (int f = 0; f < in->n; f++) {
        const int left = in->offx[f], right = left + in->xsize[f];
        const int top = in->offy[f], bottom = top + in->ysize[f];
        const int rl = floordiv(rx, in->scale),
                  rr = floordiv(rx + rw, in->scale);
        const int rt = floordiv(ry, in->scale),
                  rb = floordiv(ry + rh, in->scale);
        int bx, by, ex, ey;

        if (!(left < rr && right > rl && top < rb && bottom > rt))
            continue;
        bx = floordiv((left > rl ? left : rl) - (tile - step), step) * step -
             left;
        by = floordiv((top > rt ? top : rt) - (tile - step), step) * step - top;
        ex = (right < rr ? right : rr) - left;
        ey = (bottom < rb ? bottom : rb) - top;
        for (int i = 0; i < steps; i++)
            for (int j = 0; j < steps; j++) {
                plan_entry e;

                e.file = f;
                e.begin[0] = bx + i * step + o->pixel_offset[0];
                e.begin[1] = by + j * step + o->pixel_offset[1];
                e.end[0] = ex + o->pixel_offset[0];
                e.end[1] = ey + o->pixel_offset[1];
                if (e.begin[0] >= e.end[0] || e.begin[1] >= e.end[1])
                    continue;
                e.size = tile;
                e.step = steps * step;
                e.inregion_begin[0] = in->scale * (bx + i * step + left - rl);
                e.inregion_begin[1] = in->scale * (by + j * step + top - rt);
                e.global_begin[0] = in->scale * (bx + i * step + left);
                e.global_begin[1] = in->scale * (by + j * step + top);
                e.global_end[0] = in->scale * (ex + left);
                e.global_end[1] = in->scale * (ey + top);
                if (grow((void **)&p, &cap, n + 1, sizeof(*p)) < 0) {
                    free(p);
                    return -1;
                }
                p[n++] = e;
            }
    }
    *out = p;
    return n;
}

/* ------------------------------------------------------------------------
 * DataLoaderCached. */

void cache_free(image_cache *c)
{
    free(c->img);
    free(c->valid);
    free(c->keep);
    memset(c, 0, sizeof(*c));
    c->file = -1;
}

int cache_compatible(const image_cache *c, const plan_entry *e)
{
    return c->img && c->file == e->file && c->bx <= e->begin[0] &&
           c->by <= e->begin[1] && c->end[0] == e->end[0] &&
           c->end[1] == e->end[1];
}

static int read_window(GDALRasterBandH b, int x, int y, int w, int h,
                       double *buf, char *err, size_t errlen)
{
    if (GDALRasterIO(b, GF_Read, x, y, w, h, buf, w, h, GDT_Float64, 0, 0) !=
        CE_None) {
        set_err(err, errlen, "read error: %s", CPLGetLastErrorMsg());
        return -1;
    }
    return 0;
}

static int load_lclu(image_cache *c, const input_set *in,
                     const delineatecl_options *o, const plan_entry *e,
                     const char *path, char *err, size_t errlen)
{
    const int s = in->scale;
    const int b0 = floordiv(e->global_begin[0], s),
              b1 = floordiv(e->global_begin[1], s);
    const int sw = floordiv(e->global_end[0] + TILE_PX, s) - b0;
    const int sh = floordiv(e->global_end[1] + TILE_PX, s) - b1;
    GDALDatasetH ds = GDALOpen(path, GA_ReadOnly);
    int xb, xe, yb, ye, w, h, rc = -1;
    int32_t *v = NULL;
    uint8_t clip_map[DELINEATECL_MAX_CLASSES * 4],
        filter_map[DELINEATECL_MAX_CLASSES * 4];

    if (!ds) {
        set_err(err, errlen, "cannot open %s", path);
        return -1;
    }
    xb = -b0 > 0 ? -b0 : 0;
    xe = sw < GDALGetRasterXSize(ds) - b0 ? sw : GDALGetRasterXSize(ds) - b0;
    yb = -b1 > 0 ? -b1 : 0;
    ye = sh < GDALGetRasterYSize(ds) - b1 ? sh : GDALGetRasterYSize(ds) - b1;
    w = xe - xb;
    h = ye - yb;
    if (w <= 0 || h <= 0) {
        GDALClose(ds);
        return 0;
    }
    v = malloc(sizeof(int32_t) * (size_t)w * h);
    if (!v) {
        set_err(err, errlen, "out of memory");
        goto done;
    }
    if (GDALRasterIO(GDALGetRasterBand(ds, 1), GF_Read, b0 > 0 ? b0 : 0,
                     b1 > 0 ? b1 : 0, w, h, v, w, h, GDT_Int32, 0,
                     0) != CE_None) {
        set_err(err, errlen, "read error in %s: %s", path,
                CPLGetLastErrorMsg());
        goto done;
    }
    if (o->mask_range > 0) {
        if (o->mask_range > (int)sizeof(clip_map)) {
            set_err(err, errlen, "mask range %d is too large", o->mask_range);
            goto done;
        }
        memset(clip_map, 1, sizeof(clip_map));
        memset(filter_map, 1, sizeof(filter_map));
        for (int i = 0; i < o->nclip_classes; i++)
            if (o->clip_classes[i] >= 0 && o->clip_classes[i] < o->mask_range)
                clip_map[o->clip_classes[i]] = 0;
        for (int i = 0; i < o->nfilter_classes; i++)
            if (o->filter_classes[i] >= 0 &&
                o->filter_classes[i] < o->mask_range)
                filter_map[o->filter_classes[i]] = 0;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int32_t l = v[(size_t)y * w + x];
            const size_t ci = (size_t)(y + yb) * c->w + x + xb;
            int cl = 1, fl = 1;

            if (ci >= (size_t)c->w * c->h || x + xb >= c->w)
                continue;
            if (o->mask_range > 0) {
                if (l < 0 || l >= o->mask_range) {
                    set_err(err, errlen,
                            "mask value %d outside its range 0..%d; set the "
                            "range option",
                            l, o->mask_range - 1);
                    goto done;
                }
                cl = clip_map[l];
                fl = filter_map[l];
            }
            else {
                for (int i = 0; i < o->nclip_classes; i++)
                    cl &= l != o->clip_classes[i];
                for (int i = 0; i < o->nfilter_classes; i++)
                    fl &= l != o->filter_classes[i];
            }
            c->valid[ci] &= cl;
            c->keep[ci] &= fl;
        }
    rc = 0;
done:
    free(v);
    GDALClose(ds);
    return rc;
}

int cache_load(image_cache *c, const input_set *in,
               const delineatecl_options *o, const plan_entry *e,
               const char *lclu_path, char *err, size_t errlen)
{
    GDALDatasetH ds = GDALOpen(in->paths[e->file], GA_ReadOnly);
    const int bx = e->begin[0], by = e->begin[1];
    int xb, xe, yb, ye, w, h, rc = -1;
    double *v = NULL;
    uint8_t *flag = NULL;

    cache_free(c);
    if (!ds) {
        set_err(err, errlen, "cannot open %s", in->paths[e->file]);
        return -1;
    }
    c->file = e->file;
    c->bx = bx;
    c->by = by;
    c->end[0] = e->end[0];
    c->end[1] = e->end[1];
    c->w = e->end[0] + TILE_PX - bx;
    c->h = e->end[1] + TILE_PX - by;
    c->img = calloc((size_t)c->w * c->h, 3);
    c->valid = malloc((size_t)c->w * c->h);
    c->keep = malloc((size_t)c->w * c->h);
    flag = malloc((size_t)c->w * c->h);
    if (!c->img || !c->valid || !c->keep || !flag) {
        set_err(err, errlen, "out of memory for a %dx%d image cache", c->w,
                c->h);
        goto done;
    }
    /* flag: 1 = nodata (everything outside the file is). */
    memset(flag, 1, (size_t)c->w * c->h);
    xb = -bx > 0 ? -bx : 0;
    xe =
        c->w < GDALGetRasterXSize(ds) - bx ? c->w : GDALGetRasterXSize(ds) - bx;
    yb = -by > 0 ? -by : 0;
    ye =
        c->h < GDALGetRasterYSize(ds) - by ? c->h : GDALGetRasterYSize(ds) - by;
    w = xe - xb;
    h = ye - yb;
    if (w > 0 && h > 0) {
        v = malloc(sizeof(double) * (size_t)w * h);
        if (!v) {
            set_err(err, errlen, "out of memory");
            goto done;
        }
        for (int b = 0; b < 3; b++) {
            const double mn = in->min[b], rg = in->max[b] - in->min[b];

            if (read_window(GDALGetRasterBand(ds, o->bands[b]), bx > 0 ? bx : 0,
                            by > 0 ? by : 0, w, h, v, err, errlen) < 0)
                goto done;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const double val = v[(size_t)y * w + x];
                    const size_t ci = (size_t)(y + yb) * c->w + x + xb;
                    double q = 255 * ((val - mn) / rg);

                    q = q < 0 ? 0 : q > 255 ? 255 : q;
                    c->img[ci * 3 + b] = isnan(q) ? 0 : (uint8_t)q;
                    if (!o->nodata_band)
                        flag[ci] &= o->has_nodata && val == o->nodata_value[b];
                }
        }
        if (o->nodata_band) {
            if (read_window(GDALGetRasterBand(ds, o->nodata_band),
                            bx > 0 ? bx : 0, by > 0 ? by : 0, w, h, v, err,
                            errlen) < 0)
                goto done;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                    flag[(size_t)(y + yb) * c->w + x + xb] =
                        v[(size_t)y * w + x] == o->nodata_value[0];
        }
    }
    for (size_t i = 0; i < (size_t)c->w * c->h; i++)
        c->valid[i] = c->keep[i] = 1 - flag[i];
    if (cv_erode_rect_u8(c->keep, c->w, c->h, 5) < 0) {
        set_err(err, errlen, "out of memory");
        goto done;
    }
    if (lclu_path && load_lclu(c, in, o, e, lclu_path, err, errlen) < 0)
        goto done;
    rc = 0;
done:
    free(v);
    free(flag);
    GDALClose(ds);
    if (rc < 0)
        cache_free(c);
    return rc;
}

int cache_tile(const image_cache *c, int x, int y, int size, uint8_t *rgb,
               uint8_t *clip, uint8_t *filter)
{
    const int cx = x - c->bx, cy = y - c->by;
    int any = 0;

    for (int j = 0; j < size && !any; j++) {
        const uint8_t *r = c->valid + (size_t)(cy + j) * c->w + cx;

        for (int i = 0; i < size; i++)
            if (r[i]) {
                any = 1;
                break;
            }
    }
    if (!any)
        return 0;
    cv_resize_cubic_u8(c->img + ((size_t)cy * c->w + cx) * 3, size, size,
                       c->w * 3, rgb, TILE_PX, TILE_PX, TILE_PX * 3, 3);
    cv_resize_nearest_exact_u8(c->valid + (size_t)cy * c->w + cx, size, size,
                               c->w, clip, TILE_PX, TILE_PX, TILE_PX);
    cv_resize_nearest_exact_u8(c->keep + (size_t)cy * c->w + cx, size, size,
                               c->w, filter, TILE_PX, TILE_PX, TILE_PX);
    return 1;
}
