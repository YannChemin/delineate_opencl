/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Options: the defaults of the reference's conf_sample.yaml,
 *             setting them by the reference's configuration keys, and model
 *             lookup.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "internal.h"

const char *delineatecl_version(void)
{
    return DELINEATECL_VERSION;
}

int delineatecl_abi_version(void)
{
    return DELINEATECL_ABI_VERSION;
}

size_t delineatecl_options_size(void)
{
    return sizeof(delineatecl_options);
}

void delineatecl_free(void *p)
{
    free(p);
}

void delineatecl_options_default(delineatecl_options *o)
{
    static const int filter[] = {1, 10, 11, 12, 23}, clip[] = {0, 13, 14};

    memset(o, 0, sizeof(*o));
    o->layer_name = "fields";
    /* The reference replaces an existing output (override_if_exists);
     * here it takes --overwrite. */
    o->overwrite = 0;
    o->conf = 0.15f;
    o->iou = 0.7f;
    o->max_det = 300;
    o->bands[0] = 3, o->bands[1] = 2, o->bands[2] = 1;
    o->has_nodata = 1;
    o->max_tiles_inflight = 8;
    o->tile_step = 0.5;
    o->pixel_area_threshold = 512;
    o->remaining_area_threshold = 0.8;
    o->compose_merge_iou = 0.8;
    o->merge_iou = 0.8;
    o->merge_relative_area_threshold = 0.5;
    o->merge_asymetric_pixel_area_threshold = 32;
    o->merge_asymetric_relative_area_threshold = 0.7;
    o->merging_edge_width = 4;
    o->merge_edge_iou = 0.6;
    o->merge_edge_pixels = 192;
    o->mask_range = 40;
    memcpy(o->filter_classes, filter, sizeof(filter));
    o->nfilter_classes = 5;
    memcpy(o->clip_classes, clip, sizeof(clip));
    o->nclip_classes = 3;
    o->automatic_area_scale = 1;
    o->minimum_area_m2 = 2500;
    o->minimum_part_area_m2 = 0;
    o->minimum_hole_area_m2 = 2500;
    o->minimum_background_field_area_m2 = 50000;
    o->minimum_background_field_hole_area_m2 = 25000;
    o->minimum_middleground_field_area_m2 = 10000;
    o->minimum_middleground_field_hole_area_m2 = 5000;
    o->simplify = 1;
    o->epsilon_scale = 2;
    o->metamonitor = 1;
}

/* ------------------------------------------------------------------------
 * Setting options by key. */

enum kind { K_INT, K_FLOAT, K_DOUBLE, K_BOOL, K_INTS, K_PAIR, K_TRIPLE_D };

struct key {
    const char *name;
    enum kind kind;
    size_t off;
    size_t count_off; /* K_INTS: offset of the count. */
    const char *help;
};

#define OFF(f) offsetof(delineatecl_options, f)

static const struct key keys[] = {
    {"minimal_confidence", K_FLOAT, OFF(conf), 0, "detection confidence"},
    {"iou", K_FLOAT, OFF(iou), 0, "NMS IoU"},
    {"max_det", K_INT, OFF(max_det), 0, "detections per tile"},
    {"super_resolution", K_INT, OFF(super_resolution), 0,
     "image scale, 0 = auto"},
    {"treat_as_vrt", K_BOOL, OFF(treat_as_vrt), 0, "mosaic the inputs"},
    {"bands", K_INTS, OFF(bands), 0, "R G B bands (1-based)"},
    {"nodata_band", K_INT, OFF(nodata_band), 0, "nodata band, 0 = none"},
    {"nodata_value", K_TRIPLE_D, OFF(nodata_value), 0,
     "nodata value(s), 'null' = none"},
    {"min", K_TRIPLE_D, OFF(min), 0, "normalisation minimum per band"},
    {"max", K_TRIPLE_D, OFF(max), 0, "normalisation maximum per band"},
    {"region_width", K_INT, OFF(region_width), 0, "0 = auto"},
    {"region_height", K_INT, OFF(region_height), 0, "0 = auto"},
    {"pixel_offset", K_PAIR, OFF(pixel_offset), 0, "x y"},
    {"num_workers", K_PAIR, OFF(workers_grid), 0,
     "polygonisation grid ny nx, 0 0 = auto"},
    {"threads", K_INT, OFF(threads), 0, "worker threads, 0 = all CPUs"},
    {"max_tiles_inflight", K_INT, OFF(max_tiles_inflight), 0,
     "tiles queued for post-processing"},
    {"tile_size", K_INT, OFF(tile_size), 0, "in image pixels, 0 = auto"},
    {"tile_step", K_DOUBLE, OFF(tile_step), 0, "tile overlap ratio"},
    {"pixel_area_threshold", K_INT, OFF(pixel_area_threshold), 0, ""},
    {"remaining_area_threshold", K_DOUBLE, OFF(remaining_area_threshold), 0,
     ""},
    {"compose_merge_iou", K_DOUBLE, OFF(compose_merge_iou), 0, ""},
    {"merge_iou", K_DOUBLE, OFF(merge_iou), 0, ""},
    {"merge_relative_area_threshold", K_DOUBLE,
     OFF(merge_relative_area_threshold), 0, ""},
    {"merge_asymetric_pixel_area_threshold", K_INT,
     OFF(merge_asymetric_pixel_area_threshold), 0, ""},
    {"merge_asymetric_relative_area_threshold", K_DOUBLE,
     OFF(merge_asymetric_relative_area_threshold), 0, ""},
    {"merging_edge_width", K_INT, OFF(merging_edge_width), 0, ""},
    {"merge_edge_iou", K_DOUBLE, OFF(merge_edge_iou), 0, ""},
    {"merge_edge_pixels", K_INT, OFF(merge_edge_pixels), 0, ""},
    {"range", K_INT, OFF(mask_range), 0,
     "mask classes, 0 = 'null' (negative values)"},
    {"filter_classes", K_INTS, OFF(filter_classes), OFF(nfilter_classes),
     "mask classes that remove whole fields"},
    {"clip_classes", K_INTS, OFF(clip_classes), OFF(nclip_classes),
     "mask classes clipped out of fields"},
    {"background_classes_from_mask", K_INTS, OFF(background_classes),
     OFF(nbackground_classes), "mask classes added as background"},
    {"automatic_area_scale", K_BOOL, OFF(automatic_area_scale), 0, ""},
    {"minimum_area_m2", K_DOUBLE, OFF(minimum_area_m2), 0, ""},
    {"minimum_part_area_m2", K_DOUBLE, OFF(minimum_part_area_m2), 0, ""},
    {"minimum_hole_area_m2", K_DOUBLE, OFF(minimum_hole_area_m2), 0, ""},
    {"minimum_background_field_area_m2", K_DOUBLE,
     OFF(minimum_background_field_area_m2), 0, ""},
    {"minimum_background_field_hole_area_m2", K_DOUBLE,
     OFF(minimum_background_field_hole_area_m2), 0, ""},
    {"minimum_middleground_field_area_m2", K_DOUBLE,
     OFF(minimum_middleground_field_area_m2), 0, ""},
    {"minimum_middleground_field_hole_area_m2", K_DOUBLE,
     OFF(minimum_middleground_field_hole_area_m2), 0, ""},
    {"simplify", K_BOOL, OFF(simplify), 0, "write <output>.simp.gpkg"},
    {"epsilon_scale", K_DOUBLE, OFF(epsilon_scale), 0, ""},
    {"raster_resolution", K_PAIR, OFF(simplify_resolution), 0,
     "simplification raster, 0 0 = auto"},
};

/* Split a list "1,2 3" or "[1, 2, 3]" into numbers. */
static int parse_list(const char *v, double *out, int max, char *err,
                      size_t errlen)
{
    int n = 0;
    const char *p = v;

    while (*p) {
        char *end;
        double d;

        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == '[' ||
                      *p == ']'))
            p++;
        if (!*p)
            break;
        errno = 0;
        d = strtod(p, &end);
        if (end == p || errno) {
            set_err(err, errlen, "bad number in '%s'", v);
            return -1;
        }
        if (n == max) {
            set_err(err, errlen, "too many values in '%s' (at most %d)", v,
                    max);
            return -1;
        }
        out[n++] = d;
        p = end;
    }
    return n;
}

static int parse_bool(const char *v, int *b)
{
    if (!strcasecmp(v, "1") || !strcasecmp(v, "true") ||
        !strcasecmp(v, "yes") || !strcasecmp(v, "on"))
        *b = 1;
    else if (!strcasecmp(v, "0") || !strcasecmp(v, "false") ||
             !strcasecmp(v, "no") || !strcasecmp(v, "off"))
        *b = 0;
    else
        return -1;
    return 0;
}

int delineatecl_options_set(delineatecl_options *o, const char *key,
                            const char *value, char *err, size_t errlen)
{
    char *base = (char *)o;
    const int is_null =
        !strcmp(value, "null") || !strcmp(value, "none") || !strcmp(value, "~");

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const struct key *k = &keys[i];
        double v[DELINEATECL_MAX_CLASSES];
        int n;

        if (strcmp(k->name, key))
            continue;
        if (!strcmp(key, "nodata_value") && is_null) {
            o->has_nodata = 0;
            return 0;
        }
        if ((!strcmp(key, "min") || !strcmp(key, "max")) && is_null) {
            o->has_minmax = 0;
            return 0;
        }
        if (!strcmp(key, "range") && is_null) {
            o->mask_range = 0;
            return 0;
        }
        switch (k->kind) {
        case K_BOOL:
            if (parse_bool(value, (int *)(base + k->off)) < 0) {
                set_err(err, errlen, "%s: expected true or false, not '%s'",
                        key, value);
                return -1;
            }
            return 0;
        case K_INT:
        case K_FLOAT:
        case K_DOUBLE:
            if (parse_list(value, v, 1, err, errlen) != 1) {
                set_err(err, errlen, "%s: expected one number, not '%s'", key,
                        value);
                return -1;
            }
            if (k->kind == K_INT)
                *(int *)(base + k->off) = (int)v[0];
            else if (k->kind == K_FLOAT)
                *(float *)(base + k->off) = (float)v[0];
            else
                *(double *)(base + k->off) = v[0];
            return 0;
        case K_PAIR:
            if (parse_list(value, v, 2, err, errlen) != 2) {
                set_err(err, errlen, "%s: expected two numbers, not '%s'", key,
                        value);
                return -1;
            }
            ((int *)(base + k->off))[0] = (int)v[0];
            ((int *)(base + k->off))[1] = (int)v[1];
            return 0;
        case K_TRIPLE_D:
            n = parse_list(value, v, 3, err, errlen);
            if (n != 3 && !(n == 1 && !strcmp(key, "nodata_value"))) {
                set_err(err, errlen, "%s: expected three numbers, not '%s'",
                        key, value);
                return -1;
            }
            for (int j = 0; j < 3; j++)
                ((double *)(base + k->off))[j] = v[n == 1 ? 0 : j];
            if (!strcmp(key, "nodata_value"))
                o->has_nodata = 1;
            else
                o->has_minmax = 1;
            return 0;
        case K_INTS:
            n = is_null
                    ? 0
                    : parse_list(
                          value, v,
                          !strcmp(key, "bands") ? 3 : DELINEATECL_MAX_CLASSES,
                          err, errlen);
            if (n < 0)
                return -1;
            if (!strcmp(key, "bands") && n != 3) {
                set_err(err, errlen, "bands: expected three band numbers");
                return -1;
            }
            for (int j = 0; j < n; j++)
                ((int *)(base + k->off))[j] = (int)v[j];
            if (k->count_off)
                *(int *)(base + k->count_off) = n;
            return 0;
        }
    }
    set_err(err, errlen, "unknown option '%s' (see --list-options)", key);
    return -1;
}

void delineatecl_options_print(const delineatecl_options *o, void *file)
{
    FILE *f = file;
    const char *base = (const char *)o;

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const struct key *k = &keys[i];
        const void *p = base + k->off;

        fprintf(f, "  %-42s ", k->name);
        switch (k->kind) {
        case K_INT:
            fprintf(f, "%d", *(const int *)p);
            break;
        case K_BOOL:
            fprintf(f, "%s", *(const int *)p ? "true" : "false");
            break;
        case K_FLOAT:
            fprintf(f, "%g", *(const float *)p);
            break;
        case K_DOUBLE:
            fprintf(f, "%g", *(const double *)p);
            break;
        case K_PAIR:
            fprintf(f, "%d %d", ((const int *)p)[0], ((const int *)p)[1]);
            break;
        case K_TRIPLE_D:
            if ((!strcmp(k->name, "nodata_value") && !o->has_nodata) ||
                (strcmp(k->name, "nodata_value") && !o->has_minmax))
                fprintf(f, "null");
            else
                fprintf(f, "%g %g %g", ((const double *)p)[0],
                        ((const double *)p)[1], ((const double *)p)[2]);
            break;
        case K_INTS: {
            const int n =
                k->count_off ? *(const int *)(base + k->count_off) : 3;

            fputc('[', f);
            for (int j = 0; j < n; j++)
                fprintf(f, "%s%d", j ? ", " : "", ((const int *)p)[j]);
            fputc(']', f);
            break;
        }
        }
        if (k->help[0])
            fprintf(f, "   (%s)", k->help);
        fputc('\n', f);
    }
}

/* ------------------------------------------------------------------------
 * Model lookup. */

static const struct {
    const char *name, *file;
} model_names[] = {
    {"small", "DelineateAnything-S"},
    {"large", "DelineateAnything"},
    {"large_v2", "DelineateAnythingv2"},
};

static char *try_dir(const char *dir, const char *stem)
{
    char path[4096];

    if (snprintf(path, sizeof(path), "%s/%s.yolocl", dir, stem) >=
        (int)sizeof(path))
        return NULL;
    return access(path, R_OK) == 0 ? strdup(path) : NULL;
}

int delineatecl_model_dir(int i, char *buf, size_t len)
{
    const char *env = getenv("DELINEATECL_MODEL_PATH");
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_DATA_HOME");
    int k = 0;

    if (i < 0 || !buf || !len)
        return -1;
    if (env) {
        const char *p = env;

        while (*p) {
            const char *e = strchr(p, ':');
            const size_t l = e ? (size_t)(e - p) : strlen(p);

            if (l > 0 && k++ == i) {
                if (l >= len)
                    return -1;
                memcpy(buf, p, l);
                buf[l] = 0;
                return 0;
            }
            p = e ? e + 1 : p + l;
        }
    }
    if (home && *home && k++ == i)
        return snprintf(buf, len, "%s/models/delineate", home) < (int)len ? 0
                                                                          : -1;
    if (xdg && *xdg) {
        if (k++ == i)
            return snprintf(buf, len, "%s/delineatecl/models", xdg) < (int)len
                       ? 0
                       : -1;
    }
    else if (home && *home && k++ == i)
        return snprintf(buf, len, "%s/.local/share/delineatecl/models", home) <
                       (int)len
                   ? 0
                   : -1;
    if (k++ == i)
        return snprintf(buf, len, "/usr/share/delineatecl/models") < (int)len
                   ? 0
                   : -1;
    return -1;
}

/* The two file stems of a model name: the name, and the Delineate-Anything
 * file name for the short names. */
static void model_stems(const char *name, const char *stems[2])
{
    stems[0] = name;
    stems[1] = NULL;
    for (size_t i = 0; i < sizeof(model_names) / sizeof(model_names[0]); i++)
        if (!strcmp(name, model_names[i].name))
            stems[1] = model_names[i].file;
}

char *delineatecl_find_model(const char *name)
{
    const char *stems[2];
    char dir[4096];

    if (!name || !*name)
        return NULL;
    if (strchr(name, '/') || strstr(name, ".yolocl"))
        return access(name, R_OK) == 0 ? strdup(name) : NULL;
    model_stems(name, stems);
    for (int d = 0; delineatecl_model_dir(d, dir, sizeof(dir)) == 0; d++)
        for (int s = 0; s < 2; s++) {
            char *r;

            if (stems[s] && (r = try_dir(dir, stems[s])))
                return r;
        }
    return NULL;
}

int model_not_found(const char *name, char *err, size_t errlen)
{
    const char *stems[2];
    char dir[4096], dirs[2048] = "";
    size_t used = 0;

    model_stems(name, stems);
    for (int d = 0; delineatecl_model_dir(d, dir, sizeof(dir)) == 0; d++) {
        int n = snprintf(dirs + used, sizeof(dirs) - used, "%s%s",
                         d ? ", " : "", dir);

        if (n > 0 && (size_t)n < sizeof(dirs) - used)
            used += (size_t)n;
        /* A checkpoint that was never converted. */
        for (int s = 0; s < 2; s++) {
            char pt[4200];

            if (!stems[s])
                continue;
            snprintf(pt, sizeof(pt), "%s/%s.pt", dir, stems[s]);
            if (access(pt, R_OK) == 0) {
                set_err(err, errlen,
                        "model '%s' not converted: %s exists but no %s.yolocl; "
                        "run delineatecl-fetch --from %s %s",
                        name, pt, stems[s], dir, name);
                return -1;
            }
        }
    }
    set_err(err, errlen,
            "model '%s' not found (looked for %s.yolocl%s%s%s in %s); "
            "delineatecl-fetch installs the models",
            name, name, stems[1] ? " and " : "", stems[1] ? stems[1] : "",
            stems[1] ? ".yolocl" : "", dirs);
    return -1;
}
