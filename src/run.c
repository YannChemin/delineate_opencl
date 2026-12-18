/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    The delineation run (the reference's inference.execute):
 *             inputs and normalisation, automatic sizes, LCLU warping, then
 *             region by region the tiles through the network on the OpenCL
 *             device while worker threads compose and merge the fields of
 *             earlier tiles, id mapping, opening, background,
 *             polygonisation; finally the merge of cut fields and the
 *             simplification.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cpl_conv.h>
#include <cpl_string.h>
#include <gdal_utils.h>

#include "internal.h"

/* (file, x, y) -> first id of the tile, so a tile seen again in the next
 * region gets the same ids (counter_history of the reference). */
typedef struct {
    uint64_t *key;
    int32_t *val;
    size_t cap, n;
} tile_ids;

static uint64_t tile_key(int f, int x, int y)
{
    return ((uint64_t)(uint32_t)f << 48) ^
           ((uint64_t)(uint32_t)(x + (1 << 23)) << 24) ^
           (uint64_t)(uint32_t)(y + (1 << 23));
}

static size_t th_slot(const tile_ids *t, uint64_t k)
{
    size_t i = (size_t)((k * 0x9e3779b97f4a7c15ULL) >> 20) & (t->cap - 1);

    while (t->key[i] && t->key[i] != k)
        i = (i + 1) & (t->cap - 1);
    return i;
}

static int th_put(tile_ids *t, uint64_t k, int32_t v)
{
    k |= 1ULL << 63; /* Never 0. */
    if (2 * (t->n + 1) > t->cap) {
        tile_ids nt = {calloc(t->cap ? 2 * t->cap : 1024, sizeof(uint64_t)),
                       calloc(t->cap ? 2 * t->cap : 1024, sizeof(int32_t)),
                       t->cap ? 2 * t->cap : 1024, 0};

        if (!nt.key || !nt.val) {
            free(nt.key);
            free(nt.val);
            return -1;
        }
        for (size_t i = 0; i < t->cap; i++)
            if (t->key[i]) {
                const size_t s = th_slot(&nt, t->key[i]);

                nt.key[s] = t->key[i];
                nt.val[s] = t->val[i];
                nt.n++;
            }
        free(t->key);
        free(t->val);
        *t = nt;
    }
    {
        const size_t s = th_slot(t, k);

        if (!t->key[s])
            t->n++;
        t->key[s] = k;
        t->val[s] = v;
    }
    return 0;
}

static int th_get(const tile_ids *t, uint64_t k, int32_t *v)
{
    size_t s;

    if (!t->cap)
        return 0;
    k |= 1ULL << 63;
    s = th_slot(t, k);
    if (!t->key[s])
        return 0;
    *v = t->val[s];
    return 1;
}

/* ------------------------------------------------------------------------
 * Helpers. */

static void path_stem(const char *path, char *out, size_t n)
{
    const char *b = strrchr(path, '/');
    char *e;

    snprintf(out, n, "%s", b ? b + 1 : path);
    e = strrchr(out, '.');
    if (e && e != out)
        *e = 0;
}

static int mkdirs(const char *dir)
{
    char tmp[PATH_MAX];

    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    return mkdir(tmp, 0777) != 0 && errno != EEXIST ? -1 : 0;
}

/* Region size from the available memory, as the reference: 24 bytes per
 * processing pixel, a multiple of 512 above the mosaic size, at most
 * 24576. */
static void auto_region(const input_set *in, int *w, int *h)
{
    const long long avail = mem_available();
    const long long rp = avail / 24, pad = 512;

    if ((long long)in->full_w * in->full_h > rp) {
        long long s = ((long long)sqrt((double)rp) / pad + 1) * pad;

        s = s < 24576 ? s : 24576;
        *w = *h = (int)s;
    }
    else {
        *w = (int)((in->full_w / pad + 1) * pad);
        *h = (int)((in->full_h / pad + 1) * pad);
    }
}

/* Polygonisation block grid {ny, nx}: half the CPUs, shaped like the
 * region (the reference's num_workers = -1). */
static void auto_grid(int rw, int rh, int grid[2])
{
    const int tasks = num_cpus() / 2 > 1 ? num_cpus() / 2 : 1;
    const double aspect = (double)rw / rh;
    int nx = (int)nearbyint(sqrt(tasks * aspect)), ny;

    nx = nx > 1 ? nx : 1;
    ny = tasks / nx > 1 ? tasks / nx : 1;
    if (nx <= ny && (nx + 1) * ny < tasks)
        nx++;
    if (ny <= nx && nx * (ny + 1) < tasks)
        ny++;
    grid[0] = ny;
    grid[1] = nx;
}

static int warp_lclu(const char *src, const char *dst, const input_set *in,
                     char *err, size_t errlen)
{
    GDALDatasetH s = GDALOpen(src, GA_ReadOnly);
    const int cols = (int)ceil((in->bounds[2] - in->bounds[0]) / in->px);
    const int rows = (int)ceil((in->bounds[3] - in->bounds[1]) / fabs(in->py));
    char **argv = NULL;
    char buf[64];
    GDALWarpAppOptions *wo;
    GDALDatasetH d;
    int usage = 0;

    if (!s) {
        set_err(err, errlen, "cannot open the mask %s", src);
        return -1;
    }
    argv = CSLAddString(argv, "-of");
    argv = CSLAddString(argv, "GTiff");
    argv = CSLAddString(argv, "-t_srs");
    argv = CSLAddString(argv, in->wkt);
    argv = CSLAddString(argv, "-te");
    for (int i = 0; i < 4; i++) {
        snprintf(buf, sizeof(buf), "%.17g", in->bounds[i]);
        argv = CSLAddString(argv, buf);
    }
    argv = CSLAddString(argv, "-ts");
    snprintf(buf, sizeof(buf), "%d", cols);
    argv = CSLAddString(argv, buf);
    snprintf(buf, sizeof(buf), "%d", rows);
    argv = CSLAddString(argv, buf);
    argv = CSLAddString(argv, "-r");
    argv = CSLAddString(argv, "near");
    argv = CSLAddString(argv, "-overwrite");
    {
        static const char *co[] = {"BIGTIFF=YES", "COMPRESS=ZSTD",
                                   "ZSTD_LEVEL=2", "TILED=YES",
                                   "NUM_THREADS=ALL_CPUS"};

        for (size_t i = 0; i < sizeof(co) / sizeof(co[0]); i++) {
            argv = CSLAddString(argv, "-co");
            argv = CSLAddString(argv, co[i]);
        }
    }
    wo = GDALWarpAppOptionsNew(argv, NULL);
    CSLDestroy(argv);
    d = GDALWarp(dst, NULL, 1, &s, wo, &usage);
    GDALWarpAppOptionsFree(wo);
    GDALClose(s);
    if (!d) {
        set_err(err, errlen, "cannot warp the mask %s: %s", src,
                CPLGetLastErrorMsg());
        return -1;
    }
    GDALClose(d);
    return 0;
}

static void apply_groups(id_store *ids, tile_job *j, int *fail)
{
    for (int p = 0; p < j->ngroups_len;) {
        const int n = j->groups[p];

        if (ids_union(ids, j->groups + p + 1, n) < 0)
            *fail = 1;
        p += n + 1;
    }
}

/* ------------------------------------------------------------------------
 * The run. */

/* Features and total of the area field of a layer. */
static void layer_stats(const char *gpkg, const char *layer, long long *n,
                        double *area)
{
    GDALDatasetH ds =
        GDALOpenEx(gpkg, GDAL_OF_VECTOR | GDAL_OF_READONLY, NULL, NULL, NULL);
    OGRLayerH l = ds ? GDALDatasetGetLayerByName(ds, layer) : NULL;
    OGRFeatureH ft;
    int af;

    *n = 0;
    if (area)
        *area = 0;
    if (!l) {
        if (ds)
            GDALClose(ds);
        return;
    }
    af = OGR_FD_GetFieldIndex(OGR_L_GetLayerDefn(l), "area");
    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        (*n)++;
        if (area && af >= 0)
            *area += OGR_F_GetFieldAsDouble(ft, af);
        OGR_F_Destroy(ft);
    }
    GDALClose(ds);
}

int run_check_options(const delineatecl_options *o, char *err, size_t errlen)
{
    if (o->ninputs < 1 || !o->inputs) {
        set_err(err, errlen, "no input raster");
        return -1;
    }
    if (!o->output) {
        set_err(err, errlen, "no output GeoPackage");
        return -1;
    }
    if (o->nmodels < 1 || o->nmodels > DELINEATECL_MAX_MODELS || !o->models) {
        set_err(err, errlen, "give between 1 and %d models",
                DELINEATECL_MAX_MODELS);
        return -1;
    }
    return 0;
}

/* GDAL settings of the run, for the calling thread only, restored at the
 * end so that a host program's own GDAL use is not changed. */
static const char *const gdal_keys[2] = {"GTIFF_SRS_SOURCE",
                                         "GDAL_PAM_ENABLED"};
static const char *const gdal_vals[2] = {"EPSG", "NO"};

int run_pipeline(net *nn, const logger *lg, const delineatecl_options *opt,
                 delineatecl_run_info *info, char *err, size_t errlen)
{
    delineatecl_options o = *opt;
    input_set in;
    pool *pl = NULL;
    id_store ids;
    tile_ids hist = {0};
    region_raster rr = {0};
    image_cache cache = {0};
    progress pg;
    char temp[PATH_MAX], stem[256], lclu[PATH_MAX + 300] = "",
                                                    vrt[PATH_MAX + 300] = "";
    const char **vin = NULL;
    double area_min[3], t_start = now_s();
    double t_tiles = 0, t_wait = 0, t_region = 0, t_poly = 0;
    int threads, grid[2], rc = -1, profile;
    long long counter = 2, tiles_done = 0;
    char *saved[2];

    memset(&ids, 0, sizeof(ids));
    memset(&in, 0, sizeof(in));
    memset(info, 0, sizeof(*info));
    cache.file = -1;
    profile = lg->verbose >= 2 || getenv("DELINEATECL_PROFILE");
    GDALAllRegister();
    for (int i = 0; i < 2; i++) {
        const char *v = CPLGetThreadLocalConfigOption(gdal_keys[i], NULL);

        saved[i] = v ? CPLStrdup(v) : NULL;
        CPLSetThreadLocalConfigOption(gdal_keys[i], gdal_vals[i]);
    }
    progress_init(&pg, &o, lg, "delineate");
    net_reset_profile(nn);

    if (run_check_options(&o, err, errlen) < 0)
        goto done;
    if (net_load_models(nn, &o, err, errlen) < 0)
        goto done;
    if (!(o.tile_step > 0 && o.tile_step <= 1)) {
        set_err(err, errlen, "tile_step must be in (0, 1]");
        goto done;
    }
    if (!o.overwrite && access(o.output, F_OK) == 0) {
        set_err(err, errlen, "%s already exists (use --overwrite)", o.output);
        goto done;
    }
    path_stem(o.output, stem, sizeof(stem));
    if (o.temp_dir)
        snprintf(temp, sizeof(temp), "%s", o.temp_dir);
    else {
        char tmp[PATH_MAX];

        snprintf(tmp, sizeof(tmp), "%s", o.output);
        snprintf(temp, sizeof(temp), "%s", dirname(tmp));
    }
    if (mkdirs(temp) < 0) {
        set_err(err, errlen, "cannot create %s", temp);
        goto done;
    }
    {
        char dir[PATH_MAX];

        snprintf(dir, sizeof(dir), "%s", o.output);
        if (mkdirs(dirname(dir)) < 0) {
            set_err(err, errlen, "cannot create the directory of %s", o.output);
            goto done;
        }
    }
    threads = o.threads > 0 ? o.threads : num_cpus();

    if (o.treat_as_vrt && o.ninputs > 1) {
        GDALBuildVRTOptions *vo = GDALBuildVRTOptionsNew(NULL, NULL);
        GDALDatasetH v;
        int usage = 0;

        snprintf(vrt, sizeof(vrt), "%s/%s.vrt", temp, stem);
        v = GDALBuildVRT(vrt, o.ninputs, NULL, o.inputs, vo, &usage);
        GDALBuildVRTOptionsFree(vo);
        if (!v) {
            set_err(err, errlen, "cannot build %s: %s", vrt,
                    CPLGetLastErrorMsg());
            goto done;
        }
        GDALClose(v);
        vin = malloc(sizeof(char *));
        vin[0] = vrt;
        o.inputs = vin;
        o.ninputs = 1;
    }

    if (input_open(&in, &o, err, errlen) < 0)
        goto done;
    info->scale = in.scale;
    msg(lg, 1, "%d input raster%s, mosaic %dx%d at scale %d (tile %d pixels)",
        in.n, in.n > 1 ? "s" : "", in.full_w / in.scale, in.full_h / in.scale,
        in.scale, in.tile_size);
    progress_stage(&pg, 0, 0.02);
    {
        const double t0 = now_s();

        if (input_norm_bounds(&in, &o, &pg, err, errlen) < 0)
            goto done;
        info->t_normalisation = now_s() - t0;
    }
    msg(lg, 1, "normalisation: min %g %g %g, max %g %g %g", in.min[0],
        in.min[1], in.min[2], in.max[0], in.max[1], in.max[2]);
    area_min[0] = o.minimum_area_m2;
    area_min[1] = o.minimum_part_area_m2;
    area_min[2] = o.minimum_hole_area_m2;
    if (o.automatic_area_scale)
        for (int i = 0; i < 3; i++)
            area_min[i] *= in.area_coeff;
    msg(lg, 1, "area scale %g", in.area_coeff);
    if (o.region_width <= 0 || o.region_height <= 0)
        auto_region(&in, &o.region_width, &o.region_height);
    if (o.workers_grid[0] <= 0 || o.workers_grid[1] <= 0)
        auto_grid(o.region_width, o.region_height, grid);
    else
        grid[0] = o.workers_grid[0], grid[1] = o.workers_grid[1];
    if (o.simplify_resolution[0] <= 0 || o.simplify_resolution[1] <= 0) {
        o.simplify_resolution[0] =
            o.region_height < 16384 ? o.region_height : 16384;
        o.simplify_resolution[1] =
            o.region_width < 16384 ? o.region_width : 16384;
    }
    msg(lg, 1, "region %dx%d, polygonisation grid %dx%d, %d threads",
        o.region_width, o.region_height, grid[0], grid[1], threads);

    pl = pool_create(threads);
    if (!pl) {
        set_err(err, errlen, "cannot start worker threads");
        goto done;
    }

    if (o.mask) {
        snprintf(lclu, sizeof(lclu), "%s/%s.lclu.tif", temp, stem);
        if (!(o.keep_temp && access(lclu, R_OK) == 0)) {
            msg(lg, 1, "warping the mask %s", o.mask);
            if (warp_lclu(o.mask, lclu, &in, err, errlen) < 0)
                goto done;
        }
    }
    if (gpkg_create(o.output, o.layer_name, in.wkt, in.px / in.scale,
                    in.py / in.scale, o.overwrite, err, errlen) < 0)
        goto done;

    rr.w = o.region_width;
    rr.h = o.region_height;
    rr.inst = calloc((size_t)rr.w * rr.h, sizeof(int32_t));
    rr.weight = calloc((size_t)rr.w * rr.h, sizeof(float));
    if (!rr.inst || !rr.weight) {
        set_err(err, errlen, "out of memory for a %dx%d region", rr.w, rr.h);
        goto done;
    }

    {
        const int nrx = (in.full_w + rr.w - 1) / rr.w;
        const int nry = (in.full_h + rr.h - 1) / rr.h;
        const int nreg = nrx * nry;
        uint8_t *rgb = malloc((size_t)TILE_PX * TILE_PX * 3);
        int ri = 0;

        if (!rgb) {
            set_err(err, errlen, "out of memory");
            goto done;
        }
        info->regions = nreg;
        progress_stage(&pg, 0.02, 0.83);
        for (int ry = 0; ry < in.full_h; ry += rr.h)
            for (int rx = 0; rx < in.full_w; rx += rr.w, ri++) {
                plan_entry *plan = NULL;
                const int np = plan_region(&in, &o, rx, ry, rr.w, rr.h,
                                           in.tile_size, o.tile_step, &plan);
                const double pw = in.px / in.scale, ph = in.py / in.scale;
                const double gt[6] = {in.bounds[0] + rx * pw, pw, 0,
                                      in.bounds[3] + ry * ph, 0,  ph};
                int middle = 1, fail = 0;
                double t0 = now_s();

                if (np < 0) {
                    set_err(err, errlen, "out of memory");
                    free(rgb);
                    goto done;
                }
                for (int pi = 0; pi < np && !fail; pi++) {
                    const plan_entry *e = &plan[pi];
                    tile_job **jobs = NULL;
                    int nj = 0, jcap = 0;
                    const int ntx =
                        (e->end[0] - e->begin[0] + e->step - 1) / e->step;
                    const int nty =
                        (e->end[1] - e->begin[1] + e->step - 1) / e->step;
                    long ti = 0;

                    if (!cache_compatible(&cache, e)) {
                        if (cache_load(&cache, &in, &o, e,
                                       lclu[0] ? lclu : NULL, err,
                                       errlen) < 0) {
                            free(plan);
                            free(rgb);
                            goto done;
                        }
                    }
                    for (int y = e->begin[1]; y < e->end[1] && !fail;
                         y += e->step)
                        for (int x = e->begin[0]; x < e->end[0] && !fail;
                             x += e->step, ti++) {
                            tile_job *j;
                            int32_t base;
                            const uint64_t key = tile_key(e->file, x, y);
                            double t1 = now_s();

                            j = calloc(1, sizeof(*j));
                            if (j) {
                                j->clip = malloc((size_t)TILE_PX * TILE_PX);
                                j->filter = malloc((size_t)TILE_PX * TILE_PX);
                            }
                            if (!j || !j->clip || !j->filter ||
                                grow((void **)&jobs, &jcap, nj + 1,
                                     sizeof(*jobs)) < 0) {
                                tile_job_free(j);
                                set_err(err, errlen, "out of memory");
                                fail = 1;
                                break;
                            }
                            if (!cache_tile(&cache, x, y, e->size, rgb, j->clip,
                                            j->filter)) {
                                tile_job_free(j);
                                continue;
                            }
                            if (net_detect(nn, rgb, &j->dets, err, errlen) <
                                0) {
                                tile_job_free(j);
                                fail = 1;
                                break;
                            }
                            if (!th_get(&hist, key, &base)) {
                                if (counter + 2LL * j->dets.n + 2 > INT32_MAX) {
                                    tile_job_free(j);
                                    set_err(err, errlen, "too many fields");
                                    fail = 1;
                                    break;
                                }
                                base = (int32_t)counter;
                                counter += 2LL * j->dets.n;
                                if (th_put(&hist, key, base) < 0)
                                    fail = 1;
                            }
                            if (ids_reserve(&ids, base + 2LL * j->dets.n + 1) <
                                0) {
                                tile_job_free(j);
                                set_err(err, errlen, "out of memory for ids");
                                fail = 1;
                                break;
                            }
                            j->id_base = base;
                            j->inregion[0] = e->inregion_begin[0] +
                                             in.scale * (x - e->begin[0]);
                            j->inregion[1] = e->inregion_begin[1] +
                                             in.scale * (y - e->begin[1]);
                            j->o = &o;
                            j->ids = &ids;
                            j->rr = &rr;
                            j->index = ti;
                            jobs[nj++] = j;
                            t_tiles += now_s() - t1;
                            tiles_done++;
                            {
                                const double tw = now_s();

                                while (pool_pending(pl) >=
                                       (o.max_tiles_inflight > 0
                                            ? o.max_tiles_inflight
                                            : 8)) {
                                    struct timespec ts = {0, 200000};

                                    nanosleep(&ts, NULL);
                                }
                                t_wait += now_s() - tw;
                            }
                            pool_submit(pl, tile_job_run, j);
                            {
                                char d[128];

                                snprintf(d, sizeof(d),
                                         "region %d/%d, pass %d/%d, %lld tiles",
                                         ri + 1, nreg, pi + 1, np, tiles_done);
                                progress_report(
                                    &pg, "delineation",
                                    (ri +
                                     (pi + (double)ti / (ntx * nty)) / np) /
                                        nreg,
                                    d);
                            }
                        }
                    {
                        const double tw = now_s();

                        pool_wait(pl);
                        t_wait += now_s() - tw;
                    }
                    /* The unions in tile order: the roots are the same in
                     * any order. */
                    for (int k = 0; k < nj; k++) {
                        if (jobs[k]->failed) {
                            set_err(err, errlen, "out of memory in a worker");
                            fail = 1;
                        }
                        apply_groups(&ids, jobs[k], &fail);
                        tile_job_free(jobs[k]);
                    }
                    free(jobs);
                    if (fail && !err[0])
                        set_err(err, errlen, "out of memory");
                }
                free(plan);
                if (fail) {
                    free(rgb);
                    goto done;
                }
                t0 = now_s();
                if (region_map(&rr, &ids) < 0 || region_opening(&rr) < 0) {
                    set_err(err, errlen, "out of memory");
                    free(rgb);
                    goto done;
                }
                if (region_background(&rr, &o, lclu[0] ? lclu : NULL, gt,
                                      in.wkt, &middle, err, errlen) < 0) {
                    free(rgb);
                    goto done;
                }
                t_region += now_s() - t0;
                if (getenv("DELINEATECL_DUMP_REGION")) {
                    /* Debugging: the region raster as polygonised. */
                    char p[PATH_MAX + 64];
                    GDALDatasetH dd;

                    snprintf(p, sizeof(p), "%s.region%d.tif",
                             getenv("DELINEATECL_DUMP_REGION"), ri);
                    dd = GDALCreate(GDALGetDriverByName("GTiff"), p, rr.w, rr.h,
                                    1, GDT_Int32, NULL);
                    if (dd) {
                        GDALSetGeoTransform(dd, (double *)gt);
                        GDALSetProjection(dd, in.wkt);
                        if (GDALRasterIO(GDALGetRasterBand(dd, 1), GF_Write, 0,
                                         0, rr.w, rr.h, rr.inst, rr.w, rr.h,
                                         GDT_Int32, 0, 0) != CE_None)
                            msg(lg, 0, "cannot write %s", p);
                        GDALClose(dd);
                    }
                }
                t0 = now_s();
                if (region_polygonize(&rr, gt, in.wkt, &o, area_min, middle,
                                      grid, pl, o.output, o.layer_name, err,
                                      errlen) < 0) {
                    free(rgb);
                    goto done;
                }
                t_poly += now_s() - t0;
                memset(rr.inst, 0, sizeof(int32_t) * rr.w * rr.h);
                memset(rr.weight, 0, sizeof(float) * rr.w * rr.h);
                msg(lg, 1, "region %d/%d done", ri + 1, nreg);
            }
        free(rgb);
    }
    cache_free(&cache);
    msg(lg, 1, "%lld tiles delineated in %.1f s", tiles_done,
        now_s() - t_start);
    info->tiles = tiles_done;
    info->t_tiles = t_tiles;
    info->t_network = net_network_seconds(nn);
    info->t_wait_workers = t_wait;
    info->t_region = t_region;
    info->t_polygonisation = t_poly;
    if (profile) {
        prof(lg,
             "tiles (read, network, decode) %.2f s, waiting for workers "
             "%.2f s, id mapping and opening %.2f s, polygonisation %.2f s",
             t_tiles, t_wait, t_region, t_poly);
        net_print_profile(nn);
    }

    progress_stage(&pg, 0.85, 0.05);
    {
        const double t0 = now_s();

        if (postdelineation_merge(o.output, o.layer_name, area_min[0],
                                  area_min[2], &pg, err, errlen) < 0)
            goto done;
        info->t_merge = now_s() - t0;
        if (profile)
            prof(lg, "merge of cut fields %.2f s", info->t_merge);
    }
    if (!o.keep_temp) {
        if (lclu[0])
            unlink(lclu);
        if (vrt[0])
            unlink(vrt);
        if (!o.temp_dir)
            ; /* The output directory itself. */
        else
            rmdir(temp); /* Only if empty. */
    }
    if (o.simplify) {
        char dst[PATH_MAX + 16];
        const size_t l = strlen(o.output);
        const double t0 = now_s();

        if (l > 5 && !strcmp(o.output + l - 5, ".gpkg"))
            snprintf(dst, sizeof(dst), "%.*s.simp.gpkg", (int)(l - 5),
                     o.output);
        else
            snprintf(dst, sizeof(dst), "%s.simp.gpkg", o.output);
        progress_stage(&pg, 0.9, 0.1);
        if (simplify_run(o.output, dst, o.layer_name, in.scale, o.epsilon_scale,
                         o.simplify_resolution, threads, &pg, err, errlen) < 0)
            goto done;
        info->t_simplification = now_s() - t0;
        if (profile)
            prof(lg, "simplification %.2f s", info->t_simplification);
        snprintf(info->simplified, sizeof(info->simplified), "%.4095s", dst);
        layer_stats(dst, o.layer_name, &info->simplified_fields, NULL);
    }
    snprintf(info->output, sizeof(info->output), "%.4095s", o.output);
    layer_stats(o.output, o.layer_name, &info->fields, &info->area_m2);
    info->mean_area_m2 = info->fields ? info->area_m2 / info->fields : 0;
    info->t_total = now_s() - t_start;
    msg(lg, 1, "%lld fields, finished in %.1f s", info->fields, info->t_total);
    rc = 0;
done:
    progress_end(&pg, rc == 0, rc == 0 ? "done" : err);
    for (int i = 0; i < 2; i++) {
        CPLSetThreadLocalConfigOption(gdal_keys[i], saved[i]);
        CPLFree(saved[i]);
    }
    cache_free(&cache);
    pool_destroy(pl);
    ids_free(&ids);
    free(hist.key);
    free(hist.val);
    free(rr.inst);
    free(rr.weight);
    free(vin);
    input_free(&in);
    return rc;
}
