/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Internal declarations shared by the stages of the
 *             delineation pipeline.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#ifndef DELINEATECL_INTERNAL_H
#define DELINEATECL_INTERNAL_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include <gdal.h>
#include <ogr_api.h>
#include <ogr_srs_api.h>

#include "delineatecl.h"

/* Model input size of every Delineate-Anything model. */
#define TILE_PX 512

/* ------------------------------------------------------------------------
 * util.c */

/* Internal symbols are hidden (CMake builds with hidden visibility); the
 * test helpers link a static copy of the library instead. */

void set_err(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Where messages go: a context's verbosity and log function. */
typedef struct {
    int verbose;
    delineatecl_log_fn fn;
    void *user;
} logger;

/* A message of the given level, when the verbosity reaches it. */
void msg(const logger *lg, int level, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
/* Profiling output, asked for with -vv or $DELINEATECL_PROFILE whatever the
 * verbosity: on stderr, or to the log function as level 2. */
void prof(const logger *lg, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
/* A FILE * for functions that print (libyolocl's profile): stderr, or a
 * memory stream whose lines log_stream_end() sends to the log function. */
typedef struct {
    FILE *f;
    char *buf;
    size_t len;
} log_stream;
FILE *log_stream_begin(const logger *lg, log_stream *ls);
void log_stream_end(const logger *lg, log_stream *ls, int level);
double now_s(void);
int num_cpus(void);
long long mem_available(void);
/* Growable arrays. */
int grow(void **p, int *cap, int need, size_t elem);

/* Fixed worker pool running jobs (fn(arg)) in submission order. */
typedef struct pool pool;
pool *pool_create(int n);
void pool_submit(pool *p, void (*fn)(void *), void *arg);
void pool_wait(pool *p); /* Until every submitted job is done. */
int pool_pending(pool *p);
void pool_destroy(pool *p);

/* Progress over the whole run: report() maps a stage fraction into the
 * run fraction, to the callback and to MetaMonitor
 * (https://github.com/YannChemin/MetaMonitor). */
typedef struct {
    const delineatecl_options *o;
    const logger *lg;
    double base, span; /* Run fraction covered by the current stage. */
    double last;       /* Wall time of the last MetaMonitor write. */
    char slot[4200];
} progress;
void progress_init(progress *pg, const delineatecl_options *o, const logger *lg,
                   const char *name);
void progress_stage(progress *pg, double base, double span);
void progress_report(progress *pg, const char *stage, double frac,
                     const char *detail);
void progress_end(progress *pg, int ok, const char *detail);

/* ------------------------------------------------------------------------
 * options.c */

/* The error message for a model that delineatecl_find_model() did not find,
 * naming the folders, or the .pt checkpoint left unconverted; returns -1. */
int model_not_found(const char *name, char *err, size_t errlen);

/* ------------------------------------------------------------------------
 * input.c: DataAnalyser, ExecutionPlanner, DataLoaderCached. */

typedef struct {
    int n;
    char **paths;
    int *xsize, *ysize, *offx, *offy; /* Size and offset in the mosaic. */
    char *wkt;
    double px, py; /* gt[1], gt[5]. */
    GDALDataType type;
    double bounds[4]; /* minx miny maxx maxy. */
    int tile_size, scale;
    double area_coeff;
    double min[3], max[3];
    int full_w, full_h; /* Mosaic size at the processing scale. */
} input_set;

int input_open(input_set *in, const delineatecl_options *o, char *err,
               size_t errlen);
int input_norm_bounds(input_set *in, const delineatecl_options *o, progress *pg,
                      char *err, size_t errlen);
void input_free(input_set *in);

typedef struct {
    int file;
    int begin[2], end[2]; /* In-file start of the first tile, and end. */
    int size, step;       /* Tile size and step between tiles (in file). */
    int inregion_begin[2];
    int global_begin[2], global_end[2];
} plan_entry;

/* Plan of the region at (rx, ry) (processing pixels). */
int plan_region(const input_set *in, const delineatecl_options *o, int rx,
                int ry, int rw, int rh, int tile, double tile_step,
                plan_entry **out);

/* Image cache of one file over a plan entry (and the entries of the same
 * file after it): normalised 8-bit bands, valid (clip) and filter masks. */
typedef struct {
    int file, bx, by, w, h;
    int end[2];
    uint8_t *img;   /* w * h * 3. */
    uint8_t *valid; /* 1 = data and not a clip class. */
    uint8_t *keep;  /* Eroded valid, and not a filter class. */
} image_cache;

int cache_compatible(const image_cache *c, const plan_entry *e);
int cache_load(image_cache *c, const input_set *in,
               const delineatecl_options *o, const plan_entry *e,
               const char *lclu_path, char *err, size_t errlen);
void cache_free(image_cache *c);
/* Tile at in-file (x, y): returns 0 if it has no valid pixel, else 1 and
 * fills rgb (512 x 512 x 3) and the two masks (512 x 512). */
int cache_tile(const image_cache *c, int x, int y, int size, uint8_t *rgb,
               uint8_t *clip, uint8_t *filter);

/* ------------------------------------------------------------------------
 * detect.c: network on the device, decoding on the host. */

typedef struct net net;
/* Open the device of o (device, profile) with no model. */
net *net_open(const delineatecl_options *o, const logger *lg, char *err,
              size_t errlen);
/* Load o->models unless they are the ones loaded, and take the detection
 * settings (conf, iou, max_det) of o. */
int net_load_models(net *n, const delineatecl_options *o, char *err,
                    size_t errlen);
/* net_open then net_load_models. */
net *net_load(const delineatecl_options *o, const logger *lg, char *err,
              size_t errlen);
void net_free(net *n);
const char *net_device(const net *n);
const char *net_platform(const net *n);
const char *net_profile(const net *n);
const char *net_profile_reason(const net *n);
int net_num_models(const net *n);
const char *net_model_path(const net *n, int i);
/* Per-tile times since the last reset (seconds). */
double net_network_seconds(const net *n);
long net_tiles(const net *n);
void net_reset_profile(net *n);
void net_print_profile(net *n);

/* Detections of one tile, after NMS, before mask assembly. */
typedef struct {
    int n, nm, ph, pw;
    float *box;   /* n * 4, xyxy clipped to the tile. */
    float *score; /* n. */
    float *coef;  /* n * nm. */
    int *model;   /* n: model of each detection. */
    float *proto; /* nmodels * nm * ph * pw (NULL when n == 0). */
    int cap_box, cap_score, cap_coef, cap_model;
} tile_dets;

/* Run every model on a 512 x 512 RGB tile and append their detections
 * (model order) to d. */
int net_detect(net *n, const uint8_t *rgb, tile_dets *d, char *err,
               size_t errlen);
void tile_dets_free(tile_dets *d);

/* Binary mask of detection i over the window [x0, x1) x [y0, y1) (the box
 * widened by 4 pixels), with morph after the reference's 3 x 3 opening and
 * closing. */
void det_mask(const tile_dets *d, int i, int x0, int y0, int x1, int y1,
              int morph, uint8_t *out);

/* ------------------------------------------------------------------------
 * region.c: region rasters, id union-find, field composition, merging. */

/* Ids and areas shared by all tiles: areas live in fixed pages so that
 * workers can read them while the main thread adds pages. */
#define AREA_PAGE_BITS 20
#define AREA_PAGES 4096
typedef struct {
    int32_t *page[AREA_PAGES];
    int32_t *parent;
    int cap;
    int32_t *dirty;
    int ndirty, dirty_cap;
    uint8_t *is_dirty;
} id_store;

int ids_reserve(id_store *s, long long max_id);
int32_t ids_area(const id_store *s, int32_t id);
void ids_set_area(id_store *s, int32_t id, int32_t area);
int ids_union(id_store *s, const int32_t *ids, int n);
void ids_finalize(id_store *s);
void ids_free(id_store *s);

typedef struct {
    int w, h;
    int32_t *inst;
    float *weight;
} region_raster;

/* One tile through PostprocWorker: composition and merge into the region
 * raster. Writes the union groups (flattened: count, ids...) to groups. */
typedef struct {
    tile_dets dets;
    int32_t id_base;
    int inregion[2], size;  /* Tile placement in the region raster. */
    uint8_t *clip, *filter; /* 512 x 512. */
    const delineatecl_options *o;
    id_store *ids;
    region_raster *rr;
    int32_t *groups;
    int ngroups_len, groups_cap;
    int failed;
    long index; /* Order of the tile, for its unions. */
} tile_job;

void tile_job_run(void *arg);
void tile_job_free(tile_job *j);

int region_map(region_raster *rr, id_store *ids);
int region_opening(region_raster *rr);
int region_background(region_raster *rr, const delineatecl_options *o,
                      const char *lclu_path, const double gt[6],
                      const char *wkt, int *middle_offset, char *err,
                      size_t errlen);

/* ------------------------------------------------------------------------
 * run.c: the pipeline on an open device. */

/* The checks that need no device: inputs, output, models. */
int run_check_options(const delineatecl_options *o, char *err, size_t errlen);
int run_pipeline(net *nn, const logger *lg, const delineatecl_options *o,
                 delineatecl_run_info *info, char *err, size_t errlen);

/* ------------------------------------------------------------------------
 * vector.c: polygonisation, GeoPackage, post-delineation merge. */

OGRSpatialReferenceH srs_from_wkt(const char *wkt);
int gpkg_create(const char *path, const char *layer, const char *wkt, double vx,
                double vy, int overwrite, char *err, size_t errlen);
int region_polygonize(const region_raster *rr, const double gt[6],
                      const char *wkt, const delineatecl_options *o,
                      const double area_min[3], int middle_offset,
                      const int grid[2], pool *pl, const char *gpkg,
                      const char *layer, char *err, size_t errlen);
/* Area in m2 (EPSG:6933) of a polygon with the holes under min_hole
 * dropped; *out gets the new polygon. */
double remove_holes(OGRGeometryH poly, double min_hole,
                    OGRCoordinateTransformationH ct, OGRGeometryH *out);
int postdelineation_merge(const char *gpkg, const char *layer, double min_area,
                          double min_hole, progress *pg, char *err,
                          size_t errlen);

/* ------------------------------------------------------------------------
 * simplify.c */

int simplify_run(const char *src, const char *dst, const char *layer,
                 int superres_scale, double epsilon_scale,
                 const int resolution[2], int threads, progress *pg, char *err,
                 size_t errlen);

#endif
