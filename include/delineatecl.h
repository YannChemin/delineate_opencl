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
 * Typical use:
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
 * Every function that can fail takes an error buffer and returns a
 * negative value on failure.
 */

#ifndef DELINEATECL_H
#define DELINEATECL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DELINEATECL_VERSION "0.1.0"

const char *delineatecl_version(void);

/* Progress of a run: stage name ("normalisation", "delineation",
 * "merging", "simplification", ...), fraction of the whole run in [0, 1],
 * and a short detail line. */
typedef void (*delineatecl_progress_fn)(void *user, const char *stage,
                                        double fraction, const char *detail);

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
 * ("large_v2" -> DelineateAnythingv2.yolocl) in $DELINEATECL_MODEL_PATH,
 * ~/.local/share/delineatecl/models and /usr/share/delineatecl/models. */
char *delineatecl_find_model(const char *name);

/* Delineate: write the field polygons to o->output (layer o->layer_name,
 * fields id, bg, area in m2), then the simplified copy. */
int delineatecl_run(const delineatecl_options *o, char *err, size_t errlen);

/* Simplify an existing delineation GeoPackage into dst (the reference's
 * simplify.py). superres_scale is the scale used for the delineation (1 or
 * 2); resolution {0, 0} means 16384 x 16384. */
int delineatecl_simplify(const char *src, const char *dst,
                         const char *layer_name, int superres_scale,
                         double epsilon_scale, const int resolution[2],
                         int threads, int verbose, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif
