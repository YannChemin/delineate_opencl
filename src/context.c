/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Contexts that keep the OpenCL device and the loaded models
 *             across runs, the one-shot run, and delineation of an image
 *             held in memory (read in place through a virtual raster) with
 *             the fields returned as WKB.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cpl_conv.h>
#include <cpl_string.h>
#include <cpl_vsi.h>
#include <yolocl.h>

#include "internal.h"

struct delineatecl_ctx {
    net *nn;
    logger lg;
    delineatecl_run_info last;
};

struct delineatecl_result {
    long long n;
    size_t *off, *len;
    unsigned char *wkb;
    long long *id;
    int *bg;
    double *area;
    int simplified;
};

int delineatecl_list_devices(void *out)
{
    return yolocl_list_devices(out ? (FILE *)out : stdout);
}

char *delineatecl_list_devices_text(void)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    int rc;

    if (!f)
        return NULL;
    rc = yolocl_list_devices(f);
    fclose(f);
    if (rc < 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

delineatecl_ctx *delineatecl_ctx_create(const delineatecl_options *o, char *err,
                                        size_t errlen)
{
    delineatecl_ctx *ctx;
    delineatecl_options d;

    if (!o) {
        delineatecl_options_default(&d);
        o = &d;
    }
    ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    ctx->lg.verbose = o->verbose;
    ctx->lg.fn = o->log;
    ctx->lg.user = o->log_user;
    ctx->nn = net_open(o, &ctx->lg, err, errlen);
    if (!ctx->nn ||
        (o->nmodels > 0 && net_load_models(ctx->nn, o, err, errlen) < 0)) {
        delineatecl_ctx_destroy(ctx);
        return NULL;
    }
    return ctx;
}

void delineatecl_ctx_destroy(delineatecl_ctx *ctx)
{
    if (!ctx)
        return;
    net_free(ctx->nn);
    free(ctx);
}

const char *delineatecl_ctx_device_name(const delineatecl_ctx *ctx)
{
    return net_device(ctx->nn);
}

const char *delineatecl_ctx_platform_name(const delineatecl_ctx *ctx)
{
    return net_platform(ctx->nn);
}

const char *delineatecl_ctx_profile(const delineatecl_ctx *ctx)
{
    return net_profile(ctx->nn);
}

const char *delineatecl_ctx_profile_reason(const delineatecl_ctx *ctx)
{
    return net_profile_reason(ctx->nn);
}

int delineatecl_ctx_num_models(const delineatecl_ctx *ctx)
{
    return net_num_models(ctx->nn);
}

const char *delineatecl_ctx_model_path(const delineatecl_ctx *ctx, int i)
{
    return net_model_path(ctx->nn, i);
}

const delineatecl_run_info *delineatecl_ctx_last_run(const delineatecl_ctx *ctx)
{
    return &ctx->last;
}

int delineatecl_run_ctx(delineatecl_ctx *ctx, const delineatecl_options *o,
                        char *err, size_t errlen)
{
    if (!ctx || !o) {
        set_err(err, errlen, "no context or no options");
        return -1;
    }
    if (err && errlen)
        err[0] = 0;
    return run_pipeline(ctx->nn, &ctx->lg, o, &ctx->last, err, errlen);
}

int delineatecl_run(const delineatecl_options *o, char *err, size_t errlen)
{
    delineatecl_options dev;
    delineatecl_ctx *ctx;
    int rc;

    if (!o) {
        set_err(err, errlen, "no options");
        return -1;
    }
    if (run_check_options(o, err, errlen) < 0)
        return -1;
    /* The models are loaded by the run, after its own checks. */
    dev = *o;
    dev.nmodels = 0;
    ctx = delineatecl_ctx_create(&dev, err, errlen);
    if (!ctx)
        return -1;
    rc = delineatecl_run_ctx(ctx, o, err, errlen);
    delineatecl_ctx_destroy(ctx);
    return rc;
}

/* ------------------------------------------------------------------------
 * In-memory input and output. */

static const struct {
    const char *gdal;
    int size;
} dtypes[] = {
    {"Byte", 1},  {"UInt16", 2},  {"Int16", 2},   {"UInt32", 4},
    {"Int32", 4}, {"Float32", 4}, {"Float64", 8},
};

/* The CRS as WKT (malloc'ed), from WKT, a PROJ string or "EPSG:n". */
static char *crs_to_wkt(const char *crs)
{
    OGRSpatialReferenceH srs = OSRNewSpatialReference(NULL);
    char *wkt = NULL, *out = NULL;

    if (srs && OSRSetFromUserInput(srs, crs) == OGRERR_NONE &&
        OSRExportToWkt(srs, &wkt) == OGRERR_NONE && wkt)
        out = strdup(wkt);
    CPLFree(wkt);
    if (srs)
        OSRDestroySpatialReference(srs);
    return out;
}

/* A VRT over the caller's buffer: the buffer becomes a /vsimem/ file that
 * GDAL reads in place (VSIFileFromMemBuffer does not copy). */
static int make_vrt(const char *dir, const void *data, int bands, int rows,
                    int cols, delineatecl_dtype dt, const double gt[6],
                    const char *wkt, char *vrt, size_t vrtlen, char *err,
                    size_t errlen)
{
    const int sz = dtypes[dt].size;
    const size_t total = (size_t)bands * rows * cols * sz;
    const unsigned one = 1;
    const char *order = *(const unsigned char *)&one ? "LSB" : "MSB";
    char raw[512];
    char *esc = CPLEscapeString(wkt, -1, CPLES_XML);
    VSILFILE *f;
    int bad = 0;

    snprintf(raw, sizeof(raw), "%s/image.raw", dir);
    snprintf(vrt, vrtlen, "%s/image.vrt", dir);
    f = VSIFileFromMemBuffer(raw, (GByte *)data, (vsi_l_offset)total, FALSE);
    if (!f) {
        CPLFree(esc);
        set_err(err, errlen, "cannot map the image buffer");
        return -1;
    }
    VSIFCloseL(f);
    f = VSIFOpenL(vrt, "wb");
    if (!f) {
        CPLFree(esc);
        set_err(err, errlen, "cannot write %s", vrt);
        return -1;
    }
    bad |= VSIFPrintfL(f,
                       "<VRTDataset rasterXSize=\"%d\" rasterYSize=\"%d\">\n"
                       "  <SRS>%s</SRS>\n"
                       "  <GeoTransform>%.17g, %.17g, %.17g, %.17g, %.17g, "
                       "%.17g</GeoTransform>\n",
                       cols, rows, esc, gt[0], gt[1], gt[2], gt[3], gt[4],
                       gt[5]) < 0;
    for (int b = 0; b < bands; b++)
        bad |= VSIFPrintfL(f,
                           "  <VRTRasterBand dataType=\"%s\" band=\"%d\" "
                           "subClass=\"VRTRawRasterBand\">\n"
                           "    <SourceFilename relativeToVRT=\"1\">image.raw"
                           "</SourceFilename>\n"
                           "    <ImageOffset>%llu</ImageOffset>\n"
                           "    <PixelOffset>%d</PixelOffset>\n"
                           "    <LineOffset>%llu</LineOffset>\n"
                           "    <ByteOrder>%s</ByteOrder>\n"
                           "  </VRTRasterBand>\n",
                           dtypes[dt].gdal, b + 1,
                           (unsigned long long)b * rows * cols * sz, sz,
                           (unsigned long long)cols * sz, order) < 0;
    bad |= VSIFPrintfL(f, "</VRTDataset>\n") < 0;
    bad |= VSIFCloseL(f) != 0;
    CPLFree(esc);
    if (bad) {
        set_err(err, errlen, "cannot write %s", vrt);
        return -1;
    }
    return 0;
}

static int result_read(const char *gpkg, const char *layer,
                       delineatecl_result *r, char *err, size_t errlen)
{
    GDALDatasetH ds =
        GDALOpenEx(gpkg, GDAL_OF_VECTOR | GDAL_OF_READONLY, NULL, NULL, NULL);
    OGRLayerH l = ds ? GDALDatasetGetLayerByName(ds, layer) : NULL;
    OGRFeatureDefnH fd;
    OGRFeatureH ft;
    long long cap;
    size_t used = 0, wcap = 0;
    int idf, bgf, af, rc = -1;

    if (!l) {
        set_err(err, errlen, "cannot read the fields from %s", gpkg);
        goto done;
    }
    fd = OGR_L_GetLayerDefn(l);
    idf = OGR_FD_GetFieldIndex(fd, "id");
    bgf = OGR_FD_GetFieldIndex(fd, "bg");
    af = OGR_FD_GetFieldIndex(fd, "area");
    cap = OGR_L_GetFeatureCount(l, TRUE);
    cap = cap > 0 ? cap : 1;
    r->off = malloc(sizeof(size_t) * cap);
    r->len = malloc(sizeof(size_t) * cap);
    r->id = malloc(sizeof(long long) * cap);
    r->bg = malloc(sizeof(int) * cap);
    r->area = malloc(sizeof(double) * cap);
    if (!r->off || !r->len || !r->id || !r->bg || !r->area)
        goto oom;
    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        OGRGeometryH g = OGR_F_GetGeometryRef(ft);
        const size_t n = g ? (size_t)OGR_G_WkbSize(g) : 0;

        if (r->n == cap) {
            OGR_F_Destroy(ft);
            set_err(err, errlen, "the field count of %s changed", gpkg);
            goto done;
        }
        if (used + n > wcap) {
            size_t c = wcap ? wcap : 65536;
            unsigned char *t;

            while (c < used + n)
                c *= 2;
            t = realloc(r->wkb, c);
            if (!t) {
                OGR_F_Destroy(ft);
                goto oom;
            }
            r->wkb = t;
            wcap = c;
        }
        if (g)
            OGR_G_ExportToIsoWkb(g, wkbNDR, r->wkb + used);
        r->off[r->n] = used;
        r->len[r->n] = n;
        r->id[r->n] = idf >= 0 ? OGR_F_GetFieldAsInteger64(ft, idf) : 0;
        r->bg[r->n] = bgf >= 0 ? OGR_F_GetFieldAsInteger(ft, bgf) : 0;
        r->area[r->n] = af >= 0 ? OGR_F_GetFieldAsDouble(ft, af) : 0;
        r->n++;
        used += n;
        OGR_F_Destroy(ft);
    }
    rc = 0;
    goto done;
oom:
    set_err(err, errlen, "out of memory for the fields");
done:
    if (ds)
        GDALClose(ds);
    return rc;
}

static void remove_tree(const char *dir)
{
    char **files = VSIReadDir(dir);

    for (int i = 0; files && files[i]; i++) {
        char p[PATH_MAX];

        if (!strcmp(files[i], ".") || !strcmp(files[i], ".."))
            continue;
        snprintf(p, sizeof(p), "%s/%s", dir, files[i]);
        VSIUnlink(p);
    }
    CSLDestroy(files);
    VSIRmdir(dir);
}

int delineatecl_fields_from_array(
    delineatecl_ctx *ctx, const void *data, int bands, int rows, int cols,
    delineatecl_dtype dtype, const double geotransform[6], const char *crs_wkt,
    const delineatecl_options *opt, delineatecl_result **result, char *err,
    size_t errlen)
{
    static atomic_long serial;
    delineatecl_options o;
    delineatecl_result *r = NULL;
    char tmp[PATH_MAX], mem[128], vrt[256], gpkg[PATH_MAX + 32];
    char simp[PATH_MAX + 32];
    const char *in[1];
    const char *base;
    char *wkt = NULL;
    int rc = -1, have_tmp = 0, have_mem = 0;

    if (result)
        *result = NULL;
    if (err && errlen)
        err[0] = 0;
    if (!ctx || !data || !geotransform || !crs_wkt || !opt || !result) {
        set_err(err, errlen, "missing argument");
        return -1;
    }
    if (bands < 1 || rows < 1 || cols < 1) {
        set_err(err, errlen, "bad image shape %d x %d x %d", bands, rows, cols);
        return -1;
    }
    if ((int)dtype < 0 || (size_t)dtype >= sizeof(dtypes) / sizeof(dtypes[0])) {
        set_err(err, errlen, "unknown data type %d", (int)dtype);
        return -1;
    }
    if (geotransform[1] == 0 || geotransform[5] == 0) {
        set_err(err, errlen, "the geotransform has a zero pixel size");
        return -1;
    }
    wkt = crs_to_wkt(crs_wkt);
    if (!wkt) {
        set_err(err, errlen, "unknown CRS '%.200s'", crs_wkt);
        return -1;
    }
    GDALAllRegister();
    base = opt->temp_dir ? opt->temp_dir : getenv("TMPDIR");
    snprintf(tmp, sizeof(tmp), "%s/delineatecl-XXXXXX",
             base && *base ? base : "/tmp");
    if (!mkdtemp(tmp)) {
        set_err(err, errlen, "cannot create a temporary folder in %s: %s",
                base && *base ? base : "/tmp", strerror(errno));
        goto done;
    }
    have_tmp = 1;
    snprintf(mem, sizeof(mem), "/vsimem/delineatecl-%ld-%ld", (long)getpid(),
             (long)atomic_fetch_add(&serial, 1));
    VSIMkdir(mem, 0755);
    have_mem = 1;
    if (make_vrt(mem, data, bands, rows, cols, dtype, geotransform, wkt, vrt,
                 sizeof(vrt), err, errlen) < 0)
        goto done;
    snprintf(gpkg, sizeof(gpkg), "%s/fields.gpkg", tmp);
    snprintf(simp, sizeof(simp), "%s/fields.simp.gpkg", tmp);
    o = *opt;
    in[0] = vrt;
    o.inputs = in;
    o.ninputs = 1;
    o.treat_as_vrt = 0;
    o.output = gpkg;
    o.overwrite = 1;
    o.temp_dir = tmp;
    o.keep_temp = 0;
    if (run_pipeline(ctx->nn, &ctx->lg, &o, &ctx->last, err, errlen) < 0)
        goto done;
    ctx->last.output[0] = 0;
    ctx->last.simplified[0] = 0;
    r = calloc(1, sizeof(*r));
    if (!r) {
        set_err(err, errlen, "out of memory");
        goto done;
    }
    r->simplified = o.simplify != 0;
    if (result_read(o.simplify ? simp : gpkg,
                    o.layer_name ? o.layer_name : "fields", r, err,
                    errlen) < 0) {
        delineatecl_result_free(r);
        r = NULL;
        goto done;
    }
    *result = r;
    rc = 0;
done:
    if (have_mem)
        remove_tree(mem);
    if (have_tmp)
        remove_tree(tmp);
    free(wkt);
    return rc;
}

long long delineatecl_result_count(const delineatecl_result *r)
{
    return r ? r->n : 0;
}

const unsigned char *delineatecl_result_polygon_wkb(const delineatecl_result *r,
                                                    long long i, size_t *len)
{
    if (!r || i < 0 || i >= r->n) {
        if (len)
            *len = 0;
        return NULL;
    }
    if (len)
        *len = r->len[i];
    return r->wkb + r->off[i];
}

long long delineatecl_result_id(const delineatecl_result *r, long long i)
{
    return r && i >= 0 && i < r->n ? r->id[i] : 0;
}

int delineatecl_result_bg(const delineatecl_result *r, long long i)
{
    return r && i >= 0 && i < r->n ? r->bg[i] : 0;
}

double delineatecl_result_area(const delineatecl_result *r, long long i)
{
    return r && i >= 0 && i < r->n ? r->area[i] : 0;
}

int delineatecl_result_simplified(const delineatecl_result *r)
{
    return r ? r->simplified : 0;
}

void delineatecl_result_free(delineatecl_result *r)
{
    if (!r)
        return;
    free(r->off);
    free(r->len);
    free(r->wkb);
    free(r->id);
    free(r->bg);
    free(r->area);
    free(r);
}
