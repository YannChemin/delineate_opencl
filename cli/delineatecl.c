/*
 * MODULE:     delineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Command-line front end of libdelineatecl: delineate
 *             agricultural fields in georeferenced images with the
 *             Delineate-Anything models on an OpenCL device, and write
 *             them to a GeoPackage.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <dirent.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <yolocl.h>

#include "delineatecl.h"

static void usage(FILE *f)
{
    fprintf(
        f,
        "Usage: delineatecl [options] -o OUTPUT.gpkg INPUT...\n"
        "Delineate agricultural fields with Delineate-Anything on an OpenCL "
        "device.\n"
        "INPUT is a georeferenced raster or a directory of .tif files; all "
        "inputs must\n"
        "share their CRS, pixel size and data type. The fields go to "
        "OUTPUT.gpkg\n"
        "(layer 'fields': id, bg, area in m2), the simplified fields to "
        "OUTPUT.simp.gpkg.\n"
        "\n"
        "Model and device:\n"
        "  -m, --model NAME|FILE   small, large or large_v2 (default), or a "
        ".yolocl file;\n"
        "                          repeat for an ensemble\n"
        "  -d, --device SPEC       OpenCL device: 'P:D' or a name substring "
        "(default\n"
        "                          $YOLOCL_DEVICE or the first GPU)\n"
        "  -p, --profile P         auto|cpu|igpu|dgpu|egpu (default auto)\n"
        "      --list-devices      list the OpenCL devices and exit\n"
        "\n"
        "Data:\n"
        "      --mask FILE         land cover raster (LCLU) for the clip, "
        "filter and\n"
        "                          background classes (see --list-options)\n"
        "  -b, --bands R,G,B       bands used as red, green, blue (default "
        "3,2,1)\n"
        "  -s, --super-resolution N  image scale (1, 2, 4); default 2 under 4 "
        "m pixels,\n"
        "                          else 1\n"
        "      --vrt               mosaic the inputs into one virtual raster "
        "first\n"
        "\n"
        "Detection:\n"
        "  -c, --conf X            minimal confidence (default 0.15)\n"
        "      --iou X             NMS IoU (default 0.7)\n"
        "  -O, --set KEY=VALUE     any setting of the reference "
        "configuration, by its\n"
        "                          key (e.g. -O merge_iou=0.75 -O "
        "filter_classes=1,10)\n"
        "      --list-options      print every KEY with its default and "
        "exit\n"
        "\n"
        "Output and run:\n"
        "  -o, --output FILE       output GeoPackage (required)\n"
        "      --overwrite         replace an existing output\n"
        "      --no-simplify       do not write OUTPUT.simp.gpkg\n"
        "      --simplify-only SRC simplify an existing delineation SRC into "
        "OUTPUT\n"
        "                          (with --scale, the super-resolution it was "
        "made with)\n"
        "      --scale N           for --simplify-only (default 2)\n"
        "      --temp DIR          temporary files (default: next to the "
        "output)\n"
        "      --keep-temp         keep them (the warped mask is then "
        "reused)\n"
        "  -t, --threads N         worker threads (default: all CPUs)\n"
        "  -v, --verbose           messages; -vv adds per-stage and "
        "per-kernel timing\n"
        "  -q, --quiet             no progress line\n"
        "  -V, --version\n"
        "  -h, --help\n"
        "\n"
        "Models are found by name in $DELINEATECL_MODEL_PATH,\n"
        "~/.local/share/delineatecl/models and /usr/share/delineatecl/models;\n"
        "delineatecl-fetch downloads and converts them.\n");
}

static int quiet, tty;

static void on_progress(void *user, const char *stage, double f,
                        const char *detail)
{
    static int last = -1;
    const int pm = (int)(f * 1000);

    (void)user;
    if (quiet || !tty || pm == last)
        return;
    last = pm;
    fprintf(stderr, "\r\033[K%5.1f%% %s%s%s", f * 100, stage,
            detail ? ": " : "", detail ? detail : "");
    fflush(stderr);
}

static int has_suffix(const char *s, const char *suf)
{
    const size_t a = strlen(s), b = strlen(suf);

    return a >= b && !strcasecmp(s + a - b, suf);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Inputs: files as given, directories expanded to their .tif/.tiff files
 * (sorted). */
static int add_input(char ***v, int *n, const char *p)
{
    struct stat st;

    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(p);
        struct dirent *e;
        const int first = *n;

        if (!d)
            return -1;
        while ((e = readdir(d)) != NULL) {
            char path[PATH_MAX];

            if (!has_suffix(e->d_name, ".tif") &&
                !has_suffix(e->d_name, ".tiff"))
                continue;
            snprintf(path, sizeof(path), "%s/%s", p, e->d_name);
            *v = realloc(*v, sizeof(char *) * (*n + 1));
            (*v)[(*n)++] = strdup(path);
        }
        closedir(d);
        qsort(*v + first, (size_t)(*n - first), sizeof(char *), cmp_str);
        if (*n == first) {
            fprintf(stderr, "delineatecl: no .tif file in %s\n", p);
            return -1;
        }
        return 0;
    }
    *v = realloc(*v, sizeof(char *) * (*n + 1));
    (*v)[(*n)++] = strdup(p);
    return 0;
}

enum {
    OPT_LIST_DEVICES = 256,
    OPT_MASK,
    OPT_VRT,
    OPT_IOU,
    OPT_LIST_OPTIONS,
    OPT_OVERWRITE,
    OPT_NO_SIMPLIFY,
    OPT_SIMPLIFY_ONLY,
    OPT_SCALE,
    OPT_TEMP,
    OPT_KEEP_TEMP,
};

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        {"model", required_argument, 0, 'm'},
        {"device", required_argument, 0, 'd'},
        {"profile", required_argument, 0, 'p'},
        {"list-devices", no_argument, 0, OPT_LIST_DEVICES},
        {"mask", required_argument, 0, OPT_MASK},
        {"bands", required_argument, 0, 'b'},
        {"super-resolution", required_argument, 0, 's'},
        {"vrt", no_argument, 0, OPT_VRT},
        {"conf", required_argument, 0, 'c'},
        {"iou", required_argument, 0, OPT_IOU},
        {"set", required_argument, 0, 'O'},
        {"list-options", no_argument, 0, OPT_LIST_OPTIONS},
        {"output", required_argument, 0, 'o'},
        {"overwrite", no_argument, 0, OPT_OVERWRITE},
        {"no-simplify", no_argument, 0, OPT_NO_SIMPLIFY},
        {"simplify-only", required_argument, 0, OPT_SIMPLIFY_ONLY},
        {"scale", required_argument, 0, OPT_SCALE},
        {"temp", required_argument, 0, OPT_TEMP},
        {"keep-temp", no_argument, 0, OPT_KEEP_TEMP},
        {"threads", required_argument, 0, 't'},
        {"verbose", no_argument, 0, 'v'},
        {"quiet", no_argument, 0, 'q'},
        {"version", no_argument, 0, 'V'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    delineatecl_options o;
    char err[1024] = "";
    const char *models[8];
    int nmodels = 0, c, rc, scale = 2;
    char **inputs = NULL;
    int ninputs = 0;
    const char *simplify_src = NULL;
    delineatecl_options_default(&o);
    tty = isatty(2);
    while ((c = getopt_long(argc, argv, "m:d:p:b:s:c:O:o:t:vqVh", lo, NULL)) !=
           -1) {
        switch (c) {
        case 'm':
            if (nmodels == 8) {
                fprintf(stderr, "delineatecl: at most 8 models\n");
                return 2;
            }
            models[nmodels++] = optarg;
            break;
        case 'd':
            o.device = optarg;
            break;
        case 'p':
            o.profile = optarg;
            break;
        case OPT_LIST_DEVICES:
            return yolocl_list_devices(stdout) < 0;
        case OPT_MASK:
            o.mask = optarg;
            break;
        case 'b':
            if (delineatecl_options_set(&o, "bands", optarg, err, sizeof(err)) <
                0)
                goto bad;
            break;
        case 's':
            o.super_resolution = atoi(optarg);
            break;
        case OPT_VRT:
            o.treat_as_vrt = 1;
            break;
        case 'c':
            if (delineatecl_options_set(&o, "minimal_confidence", optarg, err,
                                        sizeof(err)) < 0)
                goto bad;
            break;
        case OPT_IOU:
            if (delineatecl_options_set(&o, "iou", optarg, err, sizeof(err)) <
                0)
                goto bad;
            break;
        case 'O': {
            char *eq = strchr(optarg, '=');

            if (!eq) {
                snprintf(err, sizeof(err), "-O expects KEY=VALUE, not '%s'",
                         optarg);
                goto bad;
            }
            *eq = 0;
            if (delineatecl_options_set(&o, optarg, eq + 1, err, sizeof(err)) <
                0)
                goto bad;
            break;
        }
        case OPT_LIST_OPTIONS:
            printf("Settings for -O KEY=VALUE, with their values:\n");
            delineatecl_options_print(&o, stdout);
            return 0;
        case 'o':
            o.output = optarg;
            break;
        case OPT_OVERWRITE:
            o.overwrite = 1;
            break;
        case OPT_NO_SIMPLIFY:
            o.simplify = 0;
            break;
        case OPT_SIMPLIFY_ONLY:
            simplify_src = optarg;
            break;
        case OPT_SCALE:
            scale = atoi(optarg);
            break;
        case OPT_TEMP:
            o.temp_dir = optarg;
            break;
        case OPT_KEEP_TEMP:
            o.keep_temp = 1;
            break;
        case 't':
            o.threads = atoi(optarg);
            break;
        case 'v':
            o.verbose++;
            break;
        case 'q':
            quiet = 1;
            break;
        case 'V':
            printf("delineatecl %s (libyolocl %s)\n", delineatecl_version(),
                   yolocl_version());
            return 0;
        case 'h':
            usage(stdout);
            return 0;
        default:
            usage(stderr);
            return 2;
        }
    }
    if (!o.output) {
        fprintf(stderr, "delineatecl: -o OUTPUT.gpkg is required\n");
        usage(stderr);
        return 2;
    }
    if (o.verbose)
        tty = 0; /* Messages and a redrawn line do not mix. */
    if (simplify_src) {
        if (!o.overwrite && access(o.output, F_OK) == 0) {
            fprintf(stderr,
                    "delineatecl: %s already exists (use --overwrite)\n",
                    o.output);
            return 1;
        }
        rc = delineatecl_simplify(simplify_src, o.output, o.layer_name, scale,
                                  o.epsilon_scale, o.simplify_resolution,
                                  o.threads, o.verbose, err, sizeof(err));
        if (rc < 0) {
            fprintf(stderr, "delineatecl: %s\n", err);
            return 1;
        }
        return 0;
    }
    for (int i = optind; i < argc; i++)
        if (add_input(&inputs, &ninputs, argv[i]) < 0) {
            fprintf(stderr, "delineatecl: cannot read %s\n", argv[i]);
            return 1;
        }
    if (ninputs == 0) {
        fprintf(stderr, "delineatecl: no input raster\n");
        usage(stderr);
        return 2;
    }
    if (nmodels == 0)
        models[nmodels++] = "large_v2";
    o.inputs = (const char *const *)inputs;
    o.ninputs = ninputs;
    o.models = models;
    o.nmodels = nmodels;
    o.progress = on_progress;
    rc = delineatecl_run(&o, err, sizeof(err));
    if (tty && !quiet)
        fputs("\r\033[K", stderr);
    for (int i = 0; i < ninputs; i++)
        free(inputs[i]);
    free(inputs);
    if (rc < 0) {
        fprintf(stderr, "delineatecl: %s\n", err);
        return 1;
    }
    return 0;
bad:
    fprintf(stderr, "delineatecl: %s\n", err);
    return 2;
}
