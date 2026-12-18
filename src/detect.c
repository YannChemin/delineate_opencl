/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    The segmentation network on the OpenCL device (libyolocl),
 *             and what Ultralytics' predict(retina_masks=True) does on its
 *             raw outputs: DFL box decoding, confidence filter, NMS, mask
 *             assembly from the prototypes at tile resolution, then the
 *             reference's 3 x 3 opening and closing of every mask.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <yolocl.h>

#include "internal.h"

#define MAX_NMS 30000 /* Ultralytics' max_nms. */

struct model {
    yolocl_model *m;
    int A, reg_max, nm, ph, pw;
    int levels[3][3]; /* Grid h, w and stride of each level. */
    float *boxes, *scores, *coef, *proto;
};

struct net {
    yolocl_ctx *ctx;
    logger lg;
    int nmodels;
    struct model mod[DELINEATECL_MAX_MODELS];
    char *names[DELINEATECL_MAX_MODELS]; /* As requested. */
    char *paths[DELINEATECL_MAX_MODELS]; /* Files loaded. */
    char reason[96];
    float *chw;
    float conf, iou;
    int max_det;
    double t_forward, t_read, t_decode;
    long tiles;
};

const char *net_device(const net *n)
{
    return yolocl_ctx_device_name(n->ctx);
}

const char *net_platform(const net *n)
{
    return yolocl_ctx_platform_name(n->ctx);
}

const char *net_profile(const net *n)
{
    return yolocl_profile_name(yolocl_ctx_profile(n->ctx));
}

const char *net_profile_reason(const net *n)
{
    return n->reason;
}

int net_num_models(const net *n)
{
    return n->nmodels;
}

const char *net_model_path(const net *n, int i)
{
    return i >= 0 && i < n->nmodels ? n->paths[i] : NULL;
}

double net_network_seconds(const net *n)
{
    return n->t_forward + n->t_read + n->t_decode;
}

long net_tiles(const net *n)
{
    return n->tiles;
}

void net_reset_profile(net *n)
{
    n->t_forward = n->t_read = n->t_decode = 0;
    n->tiles = 0;
    yolocl_reset_profile(n->ctx);
}

static void free_models(net *n)
{
    for (int i = 0; i < n->nmodels; i++) {
        yolocl_model_free(n->mod[i].m);
        free(n->mod[i].boxes);
        free(n->mod[i].scores);
        free(n->mod[i].coef);
        free(n->mod[i].proto);
        free(n->names[i]);
        free(n->paths[i]);
        n->names[i] = n->paths[i] = NULL;
    }
    memset(n->mod, 0, sizeof(n->mod));
    n->nmodels = 0;
}

void net_free(net *n)
{
    if (!n)
        return;
    free_models(n);
    if (n->ctx)
        yolocl_ctx_destroy(n->ctx);
    free(n->chw);
    free(n);
}

net *net_open(const delineatecl_options *o, const logger *lg, char *err,
              size_t errlen)
{
    net *n = calloc(1, sizeof(*n));
    yolocl_ctx_options co;
    int forced = 0;

    if (!n) {
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    n->lg = *lg;
    yolocl_ctx_options_default(&co);
    co.device = o->device;
    /* libyolocl prints on stderr: only when nobody else takes messages. */
    co.verbose = lg->fn ? 0 : lg->verbose;
    if (o->profile) {
        const int p = yolocl_profile_parse(o->profile);

        if (p < 0) {
            set_err(err, errlen,
                    "unknown profile '%s' (auto, cpu, igpu, dgpu, egpu)",
                    o->profile);
            free(n);
            return NULL;
        }
        co.profile = (yolocl_profile)p;
        forced = p != YOLOCL_PROFILE_AUTO;
    }
    n->ctx = yolocl_ctx_create(&co, err, errlen);
    if (!n->ctx) {
        free(n);
        return NULL;
    }
    snprintf(n->reason, sizeof(n->reason), "%s",
             forced ? "forced by the profile option"
                    : "detected by libyolocl from the device type and memory");
    msg(lg, 1, "device %s (%s), profile %s (%s)",
        yolocl_ctx_device_name(n->ctx), yolocl_ctx_platform_name(n->ctx),
        yolocl_profile_name(yolocl_ctx_profile(n->ctx)), n->reason);
    n->chw = malloc(sizeof(float) * 3 * TILE_PX * TILE_PX);
    if (!n->chw) {
        set_err(err, errlen, "out of memory");
        net_free(n);
        return NULL;
    }
    return n;
}

static int same_models(const net *n, const delineatecl_options *o)
{
    if (n->nmodels != o->nmodels)
        return 0;
    for (int i = 0; i < n->nmodels; i++)
        if (strcmp(n->names[i], o->models[i]))
            return 0;
    return 1;
}

int net_load_models(net *n, const delineatecl_options *o, char *err,
                    size_t errlen)
{
    const logger *lg = &n->lg;

    n->conf = o->conf;
    n->iou = o->iou;
    n->max_det = o->max_det;
    if (o->nmodels < 1 || o->nmodels > DELINEATECL_MAX_MODELS) {
        set_err(err, errlen, "give between 1 and %d models",
                DELINEATECL_MAX_MODELS);
        return -1;
    }
    if (same_models(n, o))
        return 0;
    free_models(n);
    for (int i = 0; i < o->nmodels; i++) {
        struct model *md = &n->mod[i];
        char *path = delineatecl_find_model(o->models[i]);
        int w, h, a = 0;
        long nb, ns, nc, np;

        if (!path)
            goto fail_notfound;
        md->m = yolocl_model_load(n->ctx, path, err, errlen);
        n->names[i] = strdup(o->models[i]);
        n->paths[i] = path;
        n->nmodels = i + 1;
        if (!md->m || !n->names[i]) {
            if (md->m)
                set_err(err, errlen, "out of memory");
            goto fail;
        }
        msg(lg, 1, "model %s: %s, %.1f GFLOP per tile", o->models[i], path,
            yolocl_model_flops(md->m) * 1e-9);
        yolocl_model_input_size(md->m, &w, &h);
        if (yolocl_model_task(md->m) != YOLOCL_TASK_SEGMENT || w != TILE_PX ||
            h != TILE_PX) {
            set_err(err, errlen,
                    "model '%s' is not a %dx%d segmentation model (task %s, "
                    "input %dx%d)",
                    o->models[i], TILE_PX, TILE_PX,
                    yolocl_task_name(yolocl_model_task(md->m)), w, h);
            goto fail;
        }
        nb = yolocl_output(md->m, "o2m.boxes", NULL, 0);
        ns = yolocl_output(md->m, "o2m.scores", NULL, 0);
        nc = yolocl_output(md->m, "o2m.mask_coefficient", NULL, 0);
        np = yolocl_output(md->m, "proto", NULL, 0);
        if (nb < 0 || ns < 0 || nc < 0 || np < 0) {
            set_err(err, errlen,
                    "model '%s' lacks the o2m segmentation outputs",
                    o->models[i]);
            goto fail;
        }
        /* Strides 8, 16, 32: the anchors of a 512 input. */
        for (int l = 0; l < 3; l++) {
            const int s = 8 << l;

            md->levels[l][0] = TILE_PX / s;
            md->levels[l][1] = TILE_PX / s;
            md->levels[l][2] = s;
            a += (TILE_PX / s) * (TILE_PX / s);
        }
        if (ns % a) {
            set_err(err, errlen, "model '%s': %ld scores for %d anchors",
                    o->models[i], ns, a);
            goto fail;
        }
        md->A = a;
        if (ns / a != 1)
            msg(lg, 1, "model %s has %ld classes; all are fields", o->models[i],
                ns / a);
        md->reg_max = (int)(nb / a / 4);
        md->nm = (int)(nc / a);
        md->ph = md->pw = (int)lrint(sqrt((double)np / md->nm));
        if ((long)md->nm * md->ph * md->pw != np ||
            nb != 4L * md->reg_max * a) {
            set_err(err, errlen, "model '%s': unexpected output shapes",
                    o->models[i]);
            goto fail;
        }
        if (i > 0 && (md->nm != n->mod[0].nm || md->ph != n->mod[0].ph)) {
            set_err(err, errlen, "models with different mask prototypes");
            goto fail;
        }
        md->boxes = malloc(sizeof(float) * nb);
        md->scores = malloc(sizeof(float) * ns);
        md->coef = malloc(sizeof(float) * nc);
        md->proto = malloc(sizeof(float) * np);
        if (!md->boxes || !md->scores || !md->coef || !md->proto) {
            set_err(err, errlen, "out of memory");
            goto fail;
        }
        continue;
    fail_notfound:
        model_not_found(o->models[i], err, errlen);
        goto fail;
    }
    return 0;
fail:
    /* A partly loaded set is never kept. */
    free_models(n);
    return -1;
}

net *net_load(const delineatecl_options *o, const logger *lg, char *err,
              size_t errlen)
{
    net *n = net_open(o, lg, err, errlen);

    if (n && net_load_models(n, o, err, errlen) < 0) {
        net_free(n);
        return NULL;
    }
    return n;
}

void net_print_profile(net *n)
{
    log_stream ls;
    FILE *f;

    if (n->tiles == 0)
        return;
    prof(&n->lg,
         "%ld tiles: forward %.1f ms, outputs %.1f ms, decode %.1f ms per tile",
         n->tiles, 1e3 * n->t_forward / n->tiles, 1e3 * n->t_read / n->tiles,
         1e3 * n->t_decode / n->tiles);
    f = log_stream_begin(&n->lg, &ls);
    if (f)
        yolocl_print_profile(n->ctx, f);
    log_stream_end(&n->lg, &ls, 2);
}

void tile_dets_free(tile_dets *d)
{
    free(d->box);
    free(d->score);
    free(d->coef);
    free(d->model);
    free(d->proto);
    memset(d, 0, sizeof(*d));
}

struct cand {
    int a;
    float score, box[4];
};

static int cmp_cand(const void *pa, const void *pb)
{
    const struct cand *a = pa, *b = pb;

    if (a->score != b->score)
        return a->score > b->score ? -1 : 1;
    return a->a - b->a;
}

static float iou_xyxy(const float *a, const float *b)
{
    const float iw = fminf(a[2], b[2]) - fmaxf(a[0], b[0]);
    const float ih = fminf(a[3], b[3]) - fmaxf(a[1], b[1]);
    float inter, u;

    if (iw <= 0 || ih <= 0)
        return 0;
    inter = iw * ih;
    u = (a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - inter;
    return u > 0 ? inter / u : 0;
}

/* Decode the raw outputs of model md and append the kept detections. */
static int decode(net *n, int mi, tile_dets *d)
{
    struct model *md = &n->mod[mi];
    const int A = md->A, R = md->reg_max, C = (int)(1);
    struct cand *c = malloc(sizeof(*c) * A);
    unsigned char *drop;
    int nc = 0, k = 0, a = 0, base;

    if (!c)
        return -1;
    (void)C;
    for (int l = 0; l < 3; l++)
        for (int gy = 0; gy < md->levels[l][0]; gy++)
            for (int gx = 0; gx < md->levels[l][1]; gx++, a++) {
                const float s = 1.f / (1.f + expf(-md->scores[a]));
                const float st = (float)md->levels[l][2];
                float dist[4];

                if (!(s > n->conf))
                    continue;
                for (int j = 0; j < 4; j++) {
                    float mx = -INFINITY, sum = 0, e = 0;

                    for (int b = 0; b < R; b++)
                        mx = fmaxf(mx, md->boxes[(size_t)(j * R + b) * A + a]);
                    for (int b = 0; b < R; b++) {
                        const float p =
                            expf(md->boxes[(size_t)(j * R + b) * A + a] - mx);

                        sum += p;
                        e += p * b;
                    }
                    dist[j] = e / sum;
                }
                c[nc].a = a;
                c[nc].score = s;
                c[nc].box[0] = (gx + 0.5f - dist[0]) * st;
                c[nc].box[1] = (gy + 0.5f - dist[1]) * st;
                c[nc].box[2] = (gx + 0.5f + dist[2]) * st;
                c[nc].box[3] = (gy + 0.5f + dist[3]) * st;
                nc++;
            }
    qsort(c, (size_t)nc, sizeof(*c), cmp_cand);
    if (nc > MAX_NMS)
        nc = MAX_NMS;
    drop = calloc((size_t)nc + 1, 1);
    if (!drop) {
        free(c);
        return -1;
    }
    for (int i = 0; i < nc; i++) {
        if (drop[i])
            continue;
        for (int j = i + 1; j < nc; j++)
            if (!drop[j] && iou_xyxy(c[i].box, c[j].box) > n->iou)
                drop[j] = 1;
    }
    for (int i = 0; i < nc && k < n->max_det; i++)
        if (!drop[i])
            c[k++] = c[i];
    free(drop);

    base = d->n;
    if (grow((void **)&d->box, &d->cap_box, base + k, 4 * sizeof(float)) < 0 ||
        grow((void **)&d->score, &d->cap_score, base + k, sizeof(float)) < 0 ||
        grow((void **)&d->coef, &d->cap_coef, base + k,
             (size_t)md->nm * sizeof(float)) < 0 ||
        grow((void **)&d->model, &d->cap_model, base + k, sizeof(int)) < 0) {
        free(c);
        return -1;
    }
    for (int i = 0; i < k; i++) {
        float *b = d->box + 4 * (base + i);

        /* scale_boxes clips to the image. */
        for (int j = 0; j < 4; j++)
            b[j] = fminf(fmaxf(c[i].box[j], 0.f), (float)TILE_PX);
        d->score[base + i] = c[i].score;
        d->model[base + i] = mi;
        for (int j = 0; j < md->nm; j++)
            d->coef[(size_t)(base + i) * md->nm + j] =
                md->coef[(size_t)j * A + c[i].a];
    }
    d->n += k;
    free(c);
    return 0;
}

int net_detect(net *n, const uint8_t *rgb, tile_dets *d, char *err,
               size_t errlen)
{
    const size_t plane = (size_t)TILE_PX * TILE_PX;
    double t0 = now_s(), t1;

    memset(d, 0, sizeof(*d));
    /* Ultralytics treats a numpy array as BGR and reverses the channels, so
     * the model sees the configured bands in reverse order. */
    for (size_t i = 0; i < plane; i++)
        for (int ch = 0; ch < 3; ch++)
            n->chw[ch * plane + i] = rgb[i * 3 + (2 - ch)] / 255.f;
    for (int mi = 0; mi < n->nmodels; mi++) {
        struct model *md = &n->mod[mi];
        long np = (long)md->nm * md->ph * md->pw;

        if (yolocl_forward(md->m, n->chw, err, errlen) < 0)
            return -1;
        t1 = now_s();
        n->t_forward += t1 - t0;
        t0 = t1;
        if (yolocl_output(md->m, "o2m.scores", md->scores, md->A) < 0 ||
            yolocl_output(md->m, "o2m.boxes", md->boxes,
                          4L * md->reg_max * md->A) < 0 ||
            yolocl_output(md->m, "o2m.mask_coefficient", md->coef,
                          (long)md->nm * md->A) < 0) {
            set_err(err, errlen, "cannot read the network outputs");
            return -1;
        }
        t1 = now_s();
        n->t_read += t1 - t0;
        t0 = t1;
        {
            const int before = d->n;

            if (decode(n, mi, d) < 0) {
                set_err(err, errlen, "out of memory");
                return -1;
            }
            d->nm = md->nm;
            d->ph = md->ph;
            d->pw = md->pw;
            if (d->n > before) {
                float *p = realloc(d->proto, sizeof(float) * np * n->nmodels);

                if (!p) {
                    set_err(err, errlen, "out of memory");
                    return -1;
                }
                d->proto = p;
                if (yolocl_output(md->m, "proto", d->proto + np * mi, np) < 0) {
                    set_err(err, errlen, "cannot read the mask prototypes");
                    return -1;
                }
            }
        }
        t1 = now_s();
        n->t_decode += t1 - t0;
        t0 = t1;
    }
    n->tiles++;
    return 0;
}

/* ------------------------------------------------------------------------
 * Masks. */

/* 3 x 3 minimum (erode) or maximum (dilate) over the window; neighbours
 * outside the tile are ignored (max_pool2d pads with -inf), neighbours in
 * the tile but outside the window are 0. */
static void morph3(const uint8_t *in, uint8_t *out, uint8_t *tmp, int w, int h,
                   int x0, int y0, int dilate)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int v = dilate ? 0 : 1;

            for (int d = -1; d <= 1; d++) {
                const int xx = x + d;
                int s;

                if (x0 + xx < 0 || x0 + xx >= TILE_PX)
                    continue;
                s = xx < 0 || xx >= w ? 0 : in[y * w + xx];
                v = dilate ? (v | s) : (v & s);
            }
            tmp[y * w + x] = (uint8_t)v;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int v = dilate ? 0 : 1;

            for (int d = -1; d <= 1; d++) {
                const int yy = y + d;
                int s;

                if (y0 + yy < 0 || y0 + yy >= TILE_PX)
                    continue;
                s = yy < 0 || yy >= h ? 0 : tmp[yy * w + x];
                v = dilate ? (v | s) : (v & s);
            }
            out[y * w + x] = (uint8_t)v;
        }
}

void det_mask(const tile_dets *d, int i, int x0, int y0, int x1, int y1,
              int morph, uint8_t *out)
{
    const int w = x1 - x0, h = y1 - y0, nm = d->nm, ph = d->ph, pw = d->pw;
    const float *coef = d->coef + (size_t)i * nm;
    const float *proto = d->proto + (size_t)d->model[i] * nm * ph * pw;
    const float *b = d->box + 4 * i;
    const float sc = (float)ph / TILE_PX;
    int px0, py0, px1, py1, lw, lh;
    float *logit;
    uint8_t *tmp, *tmp2;

    memset(out, 0, (size_t)w * h);
    /* Proto window covering the bilinear samples of the box. */
    px0 = (int)fmaxf((x0 + 0.5f) * sc - 0.5f, 0);
    py0 = (int)fmaxf((y0 + 0.5f) * sc - 0.5f, 0);
    px1 = (int)fmaxf((x1 - 0.5f) * sc - 0.5f, 0) + 2;
    py1 = (int)fmaxf((y1 - 0.5f) * sc - 0.5f, 0) + 2;
    px1 = px1 > pw ? pw : px1;
    py1 = py1 > ph ? ph : py1;
    lw = px1 - px0;
    lh = py1 - py0;
    logit = malloc(sizeof(float) * (size_t)lw * lh);
    tmp = malloc((size_t)w * h);
    tmp2 = malloc((size_t)w * h);
    if (!logit || !tmp || !tmp2)
        goto done;
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < lw; x++) {
            const size_t pi = (size_t)(py0 + y) * pw + px0 + x;
            float v = 0;

            for (int k = 0; k < nm; k++)
                v += coef[k] * proto[(size_t)k * ph * pw + pi];
            logit[y * lw + x] = v;
        }
    /* upsample_bilinear2d (align_corners=False), threshold at 0, then
     * crop_mask: keep x1 <= x < x2 and y1 <= y < y2. */
    for (int y = 0; y < h; y++) {
        const int ty = y0 + y;
        float sy = (ty + 0.5f) * sc - 0.5f;
        int iy0, iy1;
        float ly1, ly0;

        if (!((float)ty >= b[1] && (float)ty < b[3]))
            continue;
        sy = sy < 0 ? 0 : sy;
        iy0 = (int)sy;
        iy1 = iy0 + (iy0 < ph - 1);
        ly1 = sy - iy0;
        ly0 = 1.f - ly1;
        iy0 -= py0;
        iy1 -= py0;
        for (int x = 0; x < w; x++) {
            const int tx = x0 + x;
            float sx = (tx + 0.5f) * sc - 0.5f, lx1, lx0, v;
            int ix0, ix1;

            if (!((float)tx >= b[0] && (float)tx < b[2]))
                continue;
            sx = sx < 0 ? 0 : sx;
            ix0 = (int)sx;
            ix1 = ix0 + (ix0 < pw - 1);
            lx1 = sx - ix0;
            lx0 = 1.f - lx1;
            ix0 -= px0;
            ix1 -= px0;
            v = ly0 * (lx0 * logit[iy0 * lw + ix0] +
                       lx1 * logit[iy0 * lw + ix1]) +
                ly1 *
                    (lx0 * logit[iy1 * lw + ix0] + lx1 * logit[iy1 * lw + ix1]);
            out[(size_t)y * w + x] = v > 0;
        }
    }
    /* -maxpool(-m), maxpool, maxpool, -maxpool(-m): opening then closing. */
    if (!morph)
        goto done;
    morph3(out, tmp2, tmp, w, h, x0, y0, 0);
    morph3(tmp2, out, tmp, w, h, x0, y0, 1);
    morph3(out, tmp2, tmp, w, h, x0, y0, 1);
    morph3(tmp2, out, tmp, w, h, x0, y0, 0);
done:
    free(logit);
    free(tmp);
    free(tmp2);
}
