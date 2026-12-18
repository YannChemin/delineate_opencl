/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Public C API of libdelineatecl: agricultural field boundary
 *             delineation with the Delineate-Anything models (Lavreniuk et
 *             al. 2025) on any OpenCL device, through libyolocl. The tiling,
 *             field composition, merging across tiles, polygonisation,
 *             filtering and simplification of the reference implementation
 *             are ported to C.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 *
 * Typical use, one run:
 *
 *     delineatecl_options o;
 *     delineatecl_options_default(&o);
 *     const char *in[] = {"scene.tif"};
 *     const char *models[] = {"large_v2"};
 *     o.inputs = in, o.ninputs = 1;
 *     o.models = models, o.nmodels = 1;
 *     o.output = "fields.gpkg";
 *     if (delineatecl_run(&o, err, sizeof(err)) < 0) ...
 *
 * Several runs on one device, the models loaded once:
 *
 *     delineatecl_ctx *ctx = delineatecl_ctx_create(&o, err, sizeof(err));
 *     delineatecl_run_ctx(ctx, &o, err, sizeof(err));
 *     o.inputs = other, o.output = "other.gpkg";
 *     delineatecl_run_ctx(ctx, &o, err, sizeof(err));
 *     delineatecl_ctx_destroy(ctx);
 *
 * Every function that can fail takes an error buffer and returns NULL or a
 * negative value on failure; the library never exits the process.
 *
 * Threads: the library keeps no global state. Contexts are independent and
 * may run at the same time in different threads; one context runs one call
 * at a time. A run uses its own worker threads (o.threads). It sets two GDAL
 * configuration options (GTIFF_SRS_SOURCE, GDAL_PAM_ENABLED) for its own
 * thread only.
 *
 * See libdelineatecl(3).
 */

#ifndef DELINEATECL_H
#define DELINEATECL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The library is built with hidden visibility; this exports the API. */
#if defined(DELINEATECL_BUILDING) && defined(__GNUC__)
#pragma GCC visibility push(default)
#endif

#define DELINEATECL_VERSION_MAJOR 0
#define DELINEATECL_VERSION_MINOR 2
#define DELINEATECL_VERSION_PATCH 0
#define DELINEATECL_VERSION "0.2.0"

/* Binary interface: bumped together with the library's SOVERSION on every
 * incompatible change (a changed structure layout or signature). Compare
 * it with delineatecl_abi_version() when loading the library at run time
 * (the Python module does). */
#define DELINEATECL_ABI_VERSION 0

const char *delineatecl_version(void);
int delineatecl_abi_version(void);
/* sizeof(delineatecl_options) in the library, for bindings that mirror
 * the structure. */
size_t delineatecl_options_size(void);

/* Progress of a run: stage name ("normalisation", "delineation",
 * "merging", "simplification", ...), fraction of the whole run in [0, 1],
 * and a short detail line. */
typedef void (*delineatecl_progress_fn)(void *user, const char *stage,
                                        double fraction, const char *detail);

/* Messages: level 0 warning, 1 message, 2 timing and detail. Without a log
 * function they go to stderr, prefixed "delineatecl: ", up to the
 * verbosity. With one, every message up to the verbosity goes to it and
 * nothing is printed. */
typedef void (*delineatecl_log_fn)(void *user, int level, const char *msg);

#define DELINEATECL_MAX_MODELS 8
#define DELINEATECL_MAX_CLASSES 256

typedef struct {
    /* Inputs: rasters with the same CRS, pixel size and data type. */
    const char *const *inputs;
    int ninputs;
    int treat_as_vrt; /* Mosaic the inputs into one VRT first. */
    const char *mask; /* Land cover raster (LCLU), or NULL. */

    /* Output GeoPackage; the simplified copy goes to <name>.simp.gpkg. */
    const char *output;
    const char *layer_name; /* Default "fields". */
    int overwrite;          /* Replace an existing output. */
    const char *temp_dir;   /* Default: next to the output. */
    int keep_temp;

    /* Models: names ("small", "large", "large_v2") looked up in the model
     * path, or .yolocl files. */
    const char *const *models;
    int nmodels;
    float conf;  /* minimal_confidence, default 0.15. */
    float iou;   /* NMS IoU, default 0.7 (Ultralytics 8.3 predict). */
    int max_det; /* Default 300 (Ultralytics 8.3 predict). */

    /* OpenCL device: name substring or "P:D"; NULL = first GPU. Profile:
     * "auto", "cpu", "igpu", "dgpu", "egpu" (libyolocl profiles). */
    const char *device;
    const char *profile;
    int verbose; /* 0 quiet, 1 messages, 2 per-stage and per-kernel time. */

    /* data_loader. */
    int super_resolution; /* 0 = auto (1 under 4 m pixels, else 2). */
    int bands[3];         /* 1-based, default {3, 2, 1}. */
    int nodata_band;      /* 0 = none. */
    int has_nodata;       /* nodata_value given (default yes, 0 0 0). */
    double nodata_value[3];
    int has_minmax; /* Normalisation bounds given; else 1-99 % estimate. */
    double min[3], max[3];

    /* execution_planner. */
    int region_width, region_height; /* 0 = auto from available memory. */
    int pixel_offset[2];

    /* postprocess_limits: polygonisation block grid {ny, nx} (0 = auto
     * from the CPU count, as the reference) and worker threads (0 = all
     * CPUs). */
    int workers_grid[2];
    int threads;
    int max_tiles_inflight; /* Default 8. */

    /* passes[0]. */
    int tile_size;    /* 0 = auto (512 / super_resolution). */
    double tile_step; /* Tile overlap ratio, default 0.5. */

    /* passes[0].delineation_config. */
    int pixel_area_threshold;
    double remaining_area_threshold;
    double compose_merge_iou;
    double merge_iou;
    double merge_relative_area_threshold;
    int merge_asymetric_pixel_area_threshold;
    double merge_asymetric_relative_area_threshold;
    int merging_edge_width;
    double merge_edge_iou;
    int merge_edge_pixels;

    /* mask_info. */
    int mask_range; /* Number of classes, or 0 when values may be negative. */
    int filter_classes[DELINEATECL_MAX_CLASSES], nfilter_classes;
    int clip_classes[DELINEATECL_MAX_CLASSES], nclip_classes;

    /* background_info. */
    int background_classes[DELINEATECL_MAX_CLASSES], nbackground_classes;
    const char *additional_source; /* Vector of earlier fields, or NULL. */
    const char *additional_layer;  /* Its layer (NULL: the first). */

    /* filtering_args. */
    int automatic_area_scale;
    double minimum_area_m2;
    double minimum_part_area_m2;
    double minimum_hole_area_m2;
    double minimum_background_field_area_m2;
    double minimum_background_field_hole_area_m2;
    double minimum_middleground_field_area_m2;
    double minimum_middleground_field_hole_area_m2;

    /* simplification_args. */
    int simplify;
    double epsilon_scale;       /* Default 2. */
    int simplify_resolution[2]; /* 0 = min(region size, 16384). */

    delineatecl_progress_fn progress;
    void *progress_user;

    /* Messages (see delineatecl_log_fn); NULL = stderr. */
    delineatecl_log_fn log;
    void *log_user;
    /* Report progress to a MetaMonitor slot (default 1;
     * https://github.com/YannChemin/MetaMonitor). Also off when
     * $DELINEATECL_NO_METAMONITOR is set. */
    int metamonitor;
} delineatecl_options;

void delineatecl_options_default(delineatecl_options *o);

/* Set one option from text, by the reference's configuration key
 * ("minimal_confidence", "merge_iou", "filter_classes", "bands", ...).
 * Returns 0, or -1 with a message for an unknown key or a bad value. */
int delineatecl_options_set(delineatecl_options *o, const char *key,
                            const char *value, char *err, size_t errlen);
/* Print every key accepted by delineatecl_options_set with its value. */
void delineatecl_options_print(const delineatecl_options *o, void *file);

/* Find a model by name or path; returns a malloc'ed path or NULL. Names
 * are looked up as <name>.yolocl and as the Delineate-Anything file names
 * ("large_v2" -> DelineateAnythingv2.yolocl) in the model folders, in the
 * order of delineatecl_model_dir(). */
char *delineatecl_find_model(const char *name);

/* The i-th model folder searched (from 0): each folder of
 * $DELINEATECL_MODEL_PATH (colon-separated), then ~/models/delineate (the
 * folder delineatecl-fetch writes to), $XDG_DATA_HOME/delineatecl/models
 * (default ~/.local/share/delineatecl/models) and
 * /usr/share/delineatecl/models. Returns 0, or -1 past the last one. */
int delineatecl_model_dir(int i, char *buf, size_t len);

/* Print the OpenCL platforms and devices, with their detected profile, to
 * out (a FILE *; NULL = stdout). */
int delineatecl_list_devices(void *out);
/* The same listing as a malloc'ed string (free it with delineatecl_free),
 * or NULL. */
char *delineatecl_list_devices_text(void);
void delineatecl_free(void *p);

/* ------------------------------------------------------------------------
 * Context: the OpenCL device and the loaded models, kept across runs. */

typedef struct delineatecl_ctx delineatecl_ctx;

/* Open the device (o->device, o->profile) and load o->models (none when
 * o->nmodels is 0: they are then loaded by the first run). The verbosity
 * and the log function are those of o, for the life of the context. */
delineatecl_ctx *delineatecl_ctx_create(const delineatecl_options *o, char *err,
                                        size_t errlen);
void delineatecl_ctx_destroy(delineatecl_ctx *ctx);
const char *delineatecl_ctx_device_name(const delineatecl_ctx *ctx);
const char *delineatecl_ctx_platform_name(const delineatecl_ctx *ctx);
/* "cpu", "igpu", "dgpu" or "egpu". */
const char *delineatecl_ctx_profile(const delineatecl_ctx *ctx);
/* Why that profile ("forced", or detected from the device). */
const char *delineatecl_ctx_profile_reason(const delineatecl_ctx *ctx);
/* Models loaded now, and the file each came from. */
int delineatecl_ctx_num_models(const delineatecl_ctx *ctx);
const char *delineatecl_ctx_model_path(const delineatecl_ctx *ctx, int i);

/* Summary of the last run or array call of a context. */
typedef struct {
    char output[4096];     /* Fields GeoPackage ("" for array calls). */
    char simplified[4096]; /* Simplified copy, "" when not written. */
    long long fields;      /* Fields in the output layer. */
    long long simplified_fields;
    double area_m2;      /* Total field area. */
    double mean_area_m2; /* Mean field area. */
    long long tiles;     /* Tiles through the network (per model set). */
    int regions;
    int scale; /* Super-resolution used. */
    /* Seconds: whole run, then the stages. */
    double t_total, t_normalisation, t_tiles, t_network, t_wait_workers,
        t_region, t_polygonisation, t_merge, t_simplification;
} delineatecl_run_info;

const delineatecl_run_info *
delineatecl_ctx_last_run(const delineatecl_ctx *ctx);

/* Delineate on the context's device with its models (reloaded when
 * o->models names other ones). The device, profile, verbosity and log
 * function of o are ignored: those of the context apply. */
int delineatecl_run_ctx(delineatecl_ctx *ctx, const delineatecl_options *o,
                        char *err, size_t errlen);

/* Delineate: write the field polygons to o->output (layer o->layer_name,
 * fields id, bg, area in m2), then the simplified copy. A one-shot
 * wrapper around a context. */
int delineatecl_run(const delineatecl_options *o, char *err, size_t errlen);

/* ------------------------------------------------------------------------
 * In-memory input and output. */

typedef enum {
    DELINEATECL_UINT8 = 0,
    DELINEATECL_UINT16,
    DELINEATECL_INT16,
    DELINEATECL_UINT32,
    DELINEATECL_INT32,
    DELINEATECL_FLOAT32,
    DELINEATECL_FLOAT64
} delineatecl_dtype;

typedef struct delineatecl_result delineatecl_result;

/* Delineate an image held in memory: data is band-sequential, bands x rows
 * x cols values of dtype in native byte order (a C-contiguous numpy array
 * of shape (bands, rows, cols)). It is read in place, never copied.
 * geotransform is GDAL's (pixel (col, row) -> X = gt[0] + col * gt[1] +
 * row * gt[2], Y = gt[3] + col * gt[4] + row * gt[5]); crs_wkt is its CRS
 * (WKT, PROJ string or "EPSG:n"), which must be known for the areas in
 * m2. The other settings come from o (o->inputs and o->output are
 * ignored; o->mask may name a land-cover raster). Temporary files go to
 * o->temp_dir or $TMPDIR and are removed. *result gets the fields: the
 * simplified ones when o->simplify is set, else the delineated ones, in
 * the CRS of the image. */
int delineatecl_fields_from_array(
    delineatecl_ctx *ctx, const void *data, int bands, int rows, int cols,
    delineatecl_dtype dtype, const double geotransform[6], const char *crs_wkt,
    const delineatecl_options *o, delineatecl_result **result, char *err,
    size_t errlen);

long long delineatecl_result_count(const delineatecl_result *r);
/* Polygon or multipolygon i as ISO WKB (little endian); *len gets its
 * size. The pointer lives as long as the result. */
const unsigned char *delineatecl_result_polygon_wkb(const delineatecl_result *r,
                                                    long long i, size_t *len);
long long delineatecl_result_id(const delineatecl_result *r, long long i);
int delineatecl_result_bg(const delineatecl_result *r, long long i);
double delineatecl_result_area(const delineatecl_result *r, long long i);
/* 1 if the result holds the simplified fields. */
int delineatecl_result_simplified(const delineatecl_result *r);
void delineatecl_result_free(delineatecl_result *r);

/* Simplify an existing delineation GeoPackage into dst (the reference's
 * simplify.py). superres_scale is the scale used for the delineation (1 or
 * 2); resolution {0, 0} means 16384 x 16384. */
int delineatecl_simplify(const char *src, const char *dst,
                         const char *layer_name, int superres_scale,
                         double epsilon_scale, const int resolution[2],
                         int threads, int verbose, char *err, size_t errlen);

#if defined(DELINEATECL_BUILDING) && defined(__GNUC__)
#pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif

#endif
