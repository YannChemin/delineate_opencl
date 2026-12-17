/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    The region rasters of the reference's PostprocHandler: field
 *             composition inside a tile and merging with the fields already
 *             written (PostprocWorker), the id union-find (IDMapper), the
 *             id opening, and the background classes (BackgroundLoader).
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cpl_conv.h>
#include <gdal_alg.h>
#include <gdalwarper.h>

#include "cvport.h"
#include "internal.h"

/* ------------------------------------------------------------------------
 * Id store. */

int ids_reserve(id_store *s, long long max_id)
{
    const long long need = max_id + 1;

    if (need > (long long)AREA_PAGES << AREA_PAGE_BITS || need > INT32_MAX)
        return -1;
    for (long long p = 0; p <= (need - 1) >> AREA_PAGE_BITS; p++)
        if (!s->page[p]) {
            s->page[p] = calloc((size_t)1 << AREA_PAGE_BITS, sizeof(int32_t));
            if (!s->page[p])
                return -1;
        }
    if (need > s->cap) {
        /* IncrementalFastMapper grows by a million at a time. */
        const long long c = need + 1000000;
        int32_t *t = realloc(s->parent, sizeof(int32_t) * c);
        uint8_t *d = realloc(s->is_dirty, (size_t)c);

        if (!t || !d) {
            s->parent = t ? t : s->parent;
            s->is_dirty = d ? d : s->is_dirty;
            return -1;
        }
        for (long long i = s->cap; i < c; i++) {
            t[i] = (int32_t)i;
            d[i] = 0;
        }
        s->parent = t;
        s->is_dirty = d;
        s->cap = (int)c;
    }
    return 0;
}

int32_t ids_area(const id_store *s, int32_t id)
{
    const int32_t *p = s->page[id >> AREA_PAGE_BITS];

    return p ? p[id & ((1 << AREA_PAGE_BITS) - 1)] : 0;
}

void ids_set_area(id_store *s, int32_t id, int32_t area)
{
    s->page[id >> AREA_PAGE_BITS][id & ((1 << AREA_PAGE_BITS) - 1)] = area;
}

static int32_t ids_find(id_store *s, int32_t x)
{
    int32_t root = x;

    while (s->parent[root] != root)
        root = s->parent[root];
    while (x != root) {
        const int32_t p = s->parent[x];

        s->parent[x] = root;
        x = p;
    }
    return root;
}

static int mark_dirty(id_store *s, int32_t x)
{
    if (s->is_dirty[x])
        return 0;
    if (grow((void **)&s->dirty, &s->dirty_cap, s->ndirty + 1,
             sizeof(int32_t)) < 0)
        return -1;
    s->is_dirty[x] = 1;
    s->dirty[s->ndirty++] = x;
    return 0;
}

int ids_union(id_store *s, const int32_t *ids, int n)
{
    int32_t rmin = INT32_MAX;

    for (int i = 0; i < n; i++) {
        if (ids_reserve(s, ids[i]) < 0)
            return -1;
        {
            const int32_t r = ids_find(s, ids[i]);

            rmin = r < rmin ? r : rmin;
        }
    }
    for (int i = 0; i < n; i++) {
        const int32_t r = ids_find(s, ids[i]);

        if (r != rmin) {
            s->parent[r] = rmin;
            if (mark_dirty(s, r) < 0)
                return -1;
        }
    }
    for (int i = 0; i < n; i++)
        if (mark_dirty(s, ids[i]) < 0)
            return -1;
    return 0;
}

/* IncrementalFastMapper.finalize: only the ids touched since the last call
 * get their root; the others keep their parent, as in the reference. */
void ids_finalize(id_store *s)
{
    for (int i = 0; i < s->ndirty; i++) {
        s->parent[s->dirty[i]] = ids_find(s, s->dirty[i]);
        s->is_dirty[s->dirty[i]] = 0;
    }
    s->ndirty = 0;
}

void ids_free(id_store *s)
{
    for (int p = 0; p < AREA_PAGES; p++)
        free(s->page[p]);
    free(s->parent);
    free(s->dirty);
    free(s->is_dirty);
    memset(s, 0, sizeof(*s));
}

/* ------------------------------------------------------------------------
 * Counting hash map (uint64 key -> count). */

typedef struct {
    uint64_t *key;
    long long *cnt;
    uint8_t *used;
    size_t cap, n;
} counter;

static uint64_t hash64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static int counter_init(counter *c, size_t cap)
{
    c->cap = cap;
    c->n = 0;
    c->key = malloc(sizeof(uint64_t) * cap);
    c->cnt = malloc(sizeof(long long) * cap);
    c->used = calloc(cap, 1);
    return c->key && c->cnt && c->used ? 0 : -1;
}

static void counter_free(counter *c)
{
    free(c->key);
    free(c->cnt);
    free(c->used);
}

static int counter_add(counter *c, uint64_t k, long long v);

static int counter_rehash(counter *c)
{
    counter t;

    if (counter_init(&t, c->cap * 2) < 0) {
        counter_free(&t);
        return -1;
    }
    for (size_t i = 0; i < c->cap; i++)
        if (c->used[i])
            counter_add(&t, c->key[i], c->cnt[i]);
    counter_free(c);
    *c = t;
    return 0;
}

static int counter_add(counter *c, uint64_t k, long long v)
{
    size_t i;

    if (2 * (c->n + 1) > c->cap && counter_rehash(c) < 0)
        return -1;
    i = hash64(k) & (c->cap - 1);
    while (c->used[i] && c->key[i] != k)
        i = (i + 1) & (c->cap - 1);
    if (!c->used[i]) {
        c->used[i] = 1;
        c->key[i] = k;
        c->cnt[i] = 0;
        c->n++;
    }
    c->cnt[i] += v;
    return 0;
}

static long long counter_get(const counter *c, uint64_t k)
{
    size_t i = hash64(k) & (c->cap - 1);

    while (c->used[i]) {
        if (c->key[i] == k)
            return c->cnt[i];
        i = (i + 1) & (c->cap - 1);
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * PostprocWorker. */

struct field {
    int x0, y0, x1, y1; /* Crop window in the tile. */
    uint8_t *m;
    long long area;
    double rel;
};

static int push_group(tile_job *j, const int32_t *ids, int n)
{
    int cap = j->groups_cap;

    if (grow((void **)&j->groups, &cap, j->ngroups_len + n + 1,
             sizeof(int32_t)) < 0)
        return -1;
    j->groups_cap = cap;
    j->groups[j->ngroups_len++] = n;
    memcpy(j->groups + j->ngroups_len, ids, sizeof(int32_t) * n);
    j->ngroups_len += n;
    return 0;
}

/* find_edge_mapping over the window shared by the region (cur) and the new
 * tile (nw, stride TILE_PX). */
static int edge_mapping(tile_job *j, const int32_t *cur, int cstride,
                        const int32_t *nw, int w, int h)
{
    const delineatecl_options *o = j->o;
    counter pairs, cc, nc;
    int rc = -1;
    struct {
        uint64_t key;
    } *keys = NULL;
    size_t nk = 0;

    if (counter_init(&pairs, 1024) < 0 || counter_init(&cc, 256) < 0 ||
        counter_init(&nc, 256) < 0)
        goto done;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint32_t c = (uint32_t)cur[(size_t)y * cstride + x];
            const uint32_t n = (uint32_t)nw[(size_t)y * TILE_PX + x];

            if (counter_add(&pairs, ((uint64_t)c << 32) | n, 1) < 0 ||
                counter_add(&cc, c, 1) < 0 || counter_add(&nc, n, 1) < 0)
                goto done;
        }
    keys = malloc(sizeof(*keys) * (pairs.n + 1));
    if (!keys)
        goto done;
    for (size_t i = 0; i < pairs.cap; i++)
        if (pairs.used[i])
            keys[nk++].key = pairs.key[i];
    for (size_t i = 0; i < nk; i++) {
        const uint64_t key = keys[i].key;
        const int32_t kc = (int32_t)(key >> 32),
                      kn = (int32_t)(key & 0xffffffffu);
        uint64_t kc0, kc1, kn0, kn1;
        long long inter = 0, acl, anl;
        double ac, an, iou, rc_, rn;
        int case0, case1;

        if (kc < 2 || kn < 2)
            continue;
        kc0 = (uint64_t)(2 * (kc / 2));
        kc1 = kc0 | 1;
        kn0 = (uint64_t)(2 * (kn / 2));
        kn1 = kn0 | 1;
        inter = counter_get(&pairs, (kc0 << 32) | kn0) +
                counter_get(&pairs, (kc0 << 32) | kn1) +
                counter_get(&pairs, (kc1 << 32) | kn0) +
                counter_get(&pairs, (kc1 << 32) | kn1);
        ac = ids_area(j->ids, kc);
        an = ids_area(j->ids, kn);
        {
            const double u = ac + an - inter;

            iou = inter / (u > 1 ? u : 1);
        }
        case0 = ((kc % 2 == 1 || kn % 2 == 1) &&
                 (iou > o->merge_edge_iou || inter > o->merge_edge_pixels)) ||
                iou > o->merge_iou;
        acl = counter_get(&cc, kc0) + counter_get(&cc, kc1);
        anl = counter_get(&nc, kn0) + counter_get(&nc, kn1);
        rc_ = (double)inter / acl;
        rn = (double)inter / anl;
        case1 = (rc_ > o->merge_relative_area_threshold &&
                 rn > o->merge_relative_area_threshold) ||
                (inter > o->merge_asymetric_pixel_area_threshold &&
                 rc_ > o->merge_asymetric_relative_area_threshold) ||
                (inter > o->merge_asymetric_pixel_area_threshold &&
                 rn > o->merge_asymetric_relative_area_threshold);
        if (case0 && case1) {
            const int32_t g[2] = {kc, kn};

            if (push_group(j, g, 2) < 0)
                goto done;
        }
    }
    rc = 0;
done:
    free(keys);
    counter_free(&pairs);
    counter_free(&cc);
    counter_free(&nc);
    return rc;
}

static int cmp_area_desc(const void *pa, const void *pb, void *ctx)
{
    const int a = *(const int *)pa, b = *(const int *)pb;
    const struct field *f = ctx;

    /* np.argsort(areas)[::-1]: descending, equal areas by index descending
     * (as a stable ascending sort, reversed). */
    if (f[a].area != f[b].area)
        return f[a].area > f[b].area ? -1 : 1;
    return b - a;
}

void tile_job_run(void *arg)
{
    tile_job *j = arg;
    const delineatecl_options *o = j->o;
    const tile_dets *d = &j->dets;
    const int n = d->n, E = o->merging_edge_width;
    struct field *f = calloc((size_t)n + 1, sizeof(*f));
    int *order = malloc(sizeof(int) * ((size_t)n + 1));
    int32_t *write_id = malloc(sizeof(int32_t) * ((size_t)n + 1));
    long long *id_area = malloc(sizeof(long long) * ((size_t)n + 1));
    long long *inter = calloc((size_t)n + 1, sizeof(long long));
    int *touched = malloc(sizeof(int) * ((size_t)n + 1));
    int32_t *inst = calloc((size_t)TILE_PX * TILE_PX, sizeof(int32_t));
    float *wgt = calloc((size_t)TILE_PX * TILE_PX, sizeof(float));

    j->failed = 1;
    if (!f || !order || !write_id || !id_area || !inter || !touched || !inst ||
        !wgt)
        goto done;

    /* first_wave_postprocessing and the clean-up of process_fields. */
    for (int i = 0; i < n; i++) {
        const float *b = d->box + 4 * i;
        struct field *fi = &f[i];
        int w, h;
        long long valid = 0;

        fi->x0 = (int)b[0] - 4;
        fi->y0 = (int)b[1] - 4;
        fi->x1 = (int)ceilf(b[2]) + 4;
        fi->y1 = (int)ceilf(b[3]) + 4;
        fi->x0 = fi->x0 < 0 ? 0 : fi->x0;
        fi->y0 = fi->y0 < 0 ? 0 : fi->y0;
        fi->x1 = fi->x1 > TILE_PX ? TILE_PX : fi->x1;
        fi->y1 = fi->y1 > TILE_PX ? TILE_PX : fi->y1;
        w = fi->x1 - fi->x0;
        h = fi->y1 - fi->y0;
        fi->m = malloc((size_t)(w > 0 ? w : 1) * (h > 0 ? h : 1));
        if (!fi->m)
            goto done;
        if (w <= 0 || h <= 0) {
            fi->x1 = fi->x0;
            continue;
        }
        det_mask(d, i, fi->x0, fi->y0, fi->x1, fi->y1, 1, fi->m);
        if (cv_biggest_component(fi->m, w, h) < 0)
            goto done;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const size_t ti = (size_t)(fi->y0 + y) * TILE_PX + fi->x0 + x;
                uint8_t *m = fi->m + (size_t)y * w + x;

                *m = *m && j->clip[ti];
                fi->area += *m;
                valid += *m && j->filter[ti];
            }
        fi->rel = fi->area ? (double)valid / fi->area : 0;
    }
    for (int i = 0; i < n; i++) {
        order[i] = i;
        write_id[i] = j->id_base + 2 * i;
        id_area[i] = f[i].area;
    }
    qsort_r(order, (size_t)n, sizeof(int), cmp_area_desc, f);

    /* Compose: the larger fields first; a field mostly inside one already
     * drawn joins it. */
    for (int oi = 0; oi < n; oi++) {
        const int idx = order[oi];
        const struct field *fi = &f[idx];
        const int w = fi->x1 - fi->x0;
        int nt = 0;

        if (fi->area < o->pixel_area_threshold ||
            fi->rel < o->remaining_area_threshold) {
            write_id[idx] = 0;
            continue;
        }
        for (int y = fi->y0; y < fi->y1; y++)
            for (int x = fi->x0; x < fi->x1; x++) {
                const int32_t v = inst[(size_t)y * TILE_PX + x];

                if (!fi->m[(size_t)(y - fi->y0) * w + x - fi->x0])
                    continue;
                {
                    const int k = v ? (v - j->id_base) / 2 : n;

                    if (inter[k]++ == 0)
                        touched[nt++] = k;
                }
            }
        /* np.unique order: increasing ids, 0 (index n) first. */
        for (int a = 1; a < nt; a++)
            for (int b2 = a; b2 > 0 && touched[b2 - 1] > touched[b2]; b2--) {
                const int t = touched[b2];

                touched[b2] = touched[b2 - 1];
                touched[b2 - 1] = t;
            }
        for (int t = 0; t < nt; t++) {
            const int k = touched[t];
            double u, iou;

            if (k == n || id_area[k] < o->pixel_area_threshold)
                continue;
            u = (double)(fi->area + id_area[k] - inter[k]);
            iou = inter[k] / (u > 1 ? u : 1);
            if (iou > o->compose_merge_iou) {
                const int32_t kid = j->id_base + 2 * k;

                id_area[k] += fi->area - inter[k];
                id_area[idx] = 0;
                for (int y = fi->y0; y < fi->y1; y++)
                    for (int x = fi->x0; x < fi->x1; x++)
                        if (fi->m[(size_t)(y - fi->y0) * w + x - fi->x0])
                            inst[(size_t)y * TILE_PX + x] = kid;
                write_id[idx] = kid;
                break;
            }
        }
        if (id_area[idx] >= o->pixel_area_threshold) {
            const int32_t iid = j->id_base + 2 * idx;

            for (int y = fi->y0; y < fi->y1; y++)
                for (int x = fi->x0; x < fi->x1; x++)
                    if (fi->m[(size_t)(y - fi->y0) * w + x - fi->x0])
                        inst[(size_t)y * TILE_PX + x] = iid;
            for (int t = 0; t < nt; t++)
                if (touched[t] != n)
                    id_area[touched[t]] -= inter[touched[t]];
        }
        for (int t = 0; t < nt; t++)
            inter[touched[t]] = 0;
    }

    /* Redraw with the final ids, weights 1 / area. */
    memset(inst, 0, sizeof(int32_t) * TILE_PX * TILE_PX);
    for (int oi = 0; oi < n; oi++) {
        const int idx = order[oi];
        const struct field *fi = &f[idx];
        const int32_t id = write_id[idx];
        const int w = fi->x1 - fi->x0;
        long long area;

        if (id == 0)
            continue;
        area = id_area[(id - j->id_base) / 2];
        if (area < o->pixel_area_threshold)
            continue;
        for (int y = fi->y0; y < fi->y1; y++)
            for (int x = fi->x0; x < fi->x1; x++)
                if (fi->m[(size_t)(y - fi->y0) * w + x - fi->x0]) {
                    inst[(size_t)y * TILE_PX + x] = id;
                    wgt[(size_t)y * TILE_PX + x] = (float)(1.0 / area);
                }
        ids_set_area(j->ids, id, (int32_t)area);
        ids_set_area(j->ids, id | 1, (int32_t)area);
        {
            const int32_t g[2] = {id, id | 1};

            if (push_group(j, g, 2) < 0)
                goto done;
        }
    }

    /* Tile edges: odd ids (and 1 on empty pixels) mark fields cut there. */
    for (int y = 0; y < TILE_PX; y++)
        for (int x = 0; x < TILE_PX; x++)
            if (y < E || y >= TILE_PX - E || x < E || x >= TILE_PX - E)
                inst[(size_t)y * TILE_PX + x] |= 1;

    /* Merge into the region raster. */
    {
        region_raster *rr = j->rr;
        const int bx = j->inregion[0], by = j->inregion[1], s = TILE_PX;
        const int x0 = bx > 0 ? bx : 0, x1 = bx + s < rr->w ? bx + s : rr->w;
        const int y0 = by > 0 ? by : 0, y1 = by + s < rr->h ? by + s : rr->h;

        if (x0 < x1 && y0 < y1) {
            const int tx = x0 - bx, ty = y0 - by, w = x1 - x0, h = y1 - y0;
            int32_t *cur = rr->inst + (size_t)y0 * rr->w + x0;
            float *cw = rr->weight + (size_t)y0 * rr->w + x0;
            const int32_t *nw = inst + (size_t)ty * TILE_PX + tx;
            const float *nwt = wgt + (size_t)ty * TILE_PX + tx;

            if (edge_mapping(j, cur, rr->w, nw, w, h) < 0)
                goto done;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const float nv = nwt[(size_t)y * TILE_PX + x];
                    float *ov = cw + (size_t)y * rr->w + x;

                    if (nv > *ov) {
                        *ov = nv;
                        cur[(size_t)y * rr->w + x] =
                            nw[(size_t)y * TILE_PX + x];
                    }
                }
        }
    }
    j->failed = 0;
done:
    if (f)
        for (int i = 0; i < n; i++)
            free(f[i].m);
    free(f);
    free(order);
    free(write_id);
    free(id_area);
    free(inter);
    free(touched);
    free(inst);
    free(wgt);
}

void tile_job_free(tile_job *j)
{
    if (!j)
        return;
    tile_dets_free(&j->dets);
    free(j->clip);
    free(j->filter);
    free(j->groups);
    free(j);
}

/* ------------------------------------------------------------------------
 * Region-level steps. */

int region_map(region_raster *rr, id_store *ids)
{
    const size_t n = (size_t)rr->w * rr->h;

    ids_finalize(ids);
#pragma omp parallel for schedule(static)
    for (size_t i = 0; i < n; i++) {
        const int32_t v = rr->inst[i];

        if (v >= 0 && v < ids->cap)
            rr->inst[i] = ids->parent[v];
    }
    return 0;
}

/* Cross (plus-shaped) maximum or minimum, edge pixels replicated. */
static void cross_filter(const int32_t *in, int32_t *out, int w, int h,
                         int is_max)
{
    for (int y = 0; y < h; y++) {
        const int32_t *r = in + (size_t)y * w;
        const int32_t *u = in + (size_t)(y > 0 ? y - 1 : y) * w;
        const int32_t *dn = in + (size_t)(y < h - 1 ? y + 1 : y) * w;

        for (int x = 0; x < w; x++) {
            int32_t v = r[x];
            const int32_t c[4] = {r[x > 0 ? x - 1 : x],
                                  r[x < w - 1 ? x + 1 : x], u[x], dn[x]};

            for (int k = 0; k < 4; k++)
                v = is_max ? (c[k] > v ? c[k] : v) : (c[k] < v ? c[k] : v);
            out[(size_t)y * w + x] = v;
        }
    }
}

/* PostprocHandler.__id_opening: drop the pixels between different ids,
 * grow the ids back over the gaps twice, then clear the pixels next to any
 * remaining gap. In 2048-pixel chunks with a 2-pixel halo, in order, over
 * the raster as earlier chunks left it (as the reference does). */
int region_opening(region_raster *rr)
{
    const int chunk = 2048, halo = 2, H = rr->h, W = rr->w;
    const size_t fmax = (size_t)(chunk + 2 * halo) * (chunk + 2 * halo);
    int32_t *frag = malloc(sizeof(int32_t) * fmax);
    int32_t *mx = malloc(sizeof(int32_t) * fmax);
    int32_t *mn = malloc(sizeof(int32_t) * fmax);

    if (!frag || !mx || !mn) {
        free(frag);
        free(mx);
        free(mn);
        return -1;
    }
    for (int i = 0; i < H; i += chunk)
        for (int j = 0; j < W; j += chunk) {
            const int i0 = i - halo > 0 ? i - halo : 0;
            const int i1 = i + chunk + halo < H ? i + chunk + halo : H;
            const int j0 = j - halo > 0 ? j - halo : 0;
            const int j1 = j + chunk + halo < W ? j + chunk + halo : W;
            const int fh = i1 - i0, fw = j1 - j0;
            const size_t fn = (size_t)fh * fw;
            const int wi = i > 0 ? halo : 0, wj = j > 0 ? halo : 0;
            const int ah = chunk < H - i ? chunk : H - i;
            const int aw = chunk < W - j ? chunk : W - j;

            for (int y = 0; y < fh; y++)
                memcpy(frag + (size_t)y * fw,
                       rr->inst + (size_t)(i0 + y) * W + j0,
                       sizeof(int32_t) * fw);
            cross_filter(frag, mx, fw, fh, 1);
            cross_filter(frag, mn, fw, fh, 0);
            for (size_t k = 0; k < fn; k++)
                if (mx[k] != mn[k])
                    frag[k] = 0;
            for (int pass = 0; pass < 2; pass++) {
                cross_filter(frag, mx, fw, fh, 1);
                for (size_t k = 0; k < fn; k++)
                    if (frag[k] == 0)
                        frag[k] = mx[k];
            }
            for (size_t k = 0; k < fn; k++)
                mn[k] = frag[k] == 0;
            cross_filter(mn, mx, fw, fh, 1);
            for (size_t k = 0; k < fn; k++)
                if (mx[k])
                    frag[k] = 0;
            for (int y = 0; y < ah; y++)
                memcpy(rr->inst + (size_t)(i + y) * W + j,
                       frag + (size_t)(wi + y) * fw + wj, sizeof(int32_t) * aw);
        }
    free(frag);
    free(mx);
    free(mn);
    return 0;
}

int region_background(region_raster *rr, const delineatecl_options *o,
                      const char *lclu_path, const double gt[6],
                      const char *wkt, int *middle_offset, char *err,
                      size_t errlen)
{
    const size_t n = (size_t)rr->w * rr->h;
    const int use_lclu = lclu_path && o->nbackground_classes > 0;
    int32_t *bg = NULL;
    GDALDriverH mem = GDALGetDriverByName("MEM");
    int rc = -1;

    *middle_offset = 1;
    if (o->nbackground_classes > 0) {
        *middle_offset = o->background_classes[0];
        for (int i = 1; i < o->nbackground_classes; i++)
            if (o->background_classes[i] > *middle_offset)
                *middle_offset = o->background_classes[i];
    }
    if (!use_lclu && !o->additional_source)
        return 0;
    bg = calloc(n, sizeof(int32_t));
    if (!bg) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    if (use_lclu) {
        GDALDatasetH src = GDALOpen(lclu_path, GA_ReadOnly);
        GDALDatasetH dst =
            GDALCreate(mem, "", rr->w, rr->h, 1, GDT_Int32, NULL);

        if (!src || !dst) {
            set_err(err, errlen, "cannot open %s", lclu_path);
            if (src)
                GDALClose(src);
            if (dst)
                GDALClose(dst);
            goto done;
        }
        GDALSetGeoTransform(dst, (double *)gt);
        GDALSetProjection(dst, wkt);
        if (GDALReprojectImage(src, NULL, dst, NULL, GRA_NearestNeighbour, 0, 0,
                               NULL, NULL, NULL) != CE_None ||
            GDALRasterIO(GDALGetRasterBand(dst, 1), GF_Read, 0, 0, rr->w, rr->h,
                         bg, rr->w, rr->h, GDT_Int32, 0, 0) != CE_None) {
            set_err(err, errlen, "cannot resample %s: %s", lclu_path,
                    CPLGetLastErrorMsg());
            GDALClose(src);
            GDALClose(dst);
            goto done;
        }
        GDALClose(src);
        GDALClose(dst);
        for (size_t i = 0; i < n; i++) {
            int keep = 0;

            if (o->mask_range > 0 && (bg[i] < 0 || bg[i] >= o->mask_range)) {
                set_err(err, errlen, "mask value %d outside its range 0..%d",
                        bg[i], o->mask_range - 1);
                goto done;
            }
            for (int k = 0; k < o->nbackground_classes; k++)
                keep |= bg[i] == o->background_classes[k];
            if (!keep)
                bg[i] = 0;
        }
    }
    if (o->additional_source) {
        GDALDatasetH vds =
            GDALOpenEx(o->additional_source, GDAL_OF_VECTOR, NULL, NULL, NULL);
        GDALDatasetH dst =
            GDALCreate(mem, "", rr->w, rr->h, 1, GDT_Int32, NULL);
        OGRLayerH lyr;
        int32_t *v = malloc(sizeof(int32_t) * n);
        char *opts[] = {"ATTRIBUTE=id", NULL};
        int band = 1;

        if (!vds || !dst || !v) {
            set_err(err, errlen, "cannot open %s", o->additional_source);
            if (vds)
                GDALClose(vds);
            if (dst)
                GDALClose(dst);
            free(v);
            goto done;
        }
        lyr = o->additional_layer
                  ? GDALDatasetGetLayerByName(vds, o->additional_layer)
                  : GDALDatasetGetLayer(vds, 0);
        GDALSetGeoTransform(dst, (double *)gt);
        GDALSetProjection(dst, wkt);
        if (!lyr ||
            GDALRasterizeLayers(dst, 1, &band, 1, &lyr, NULL, NULL, NULL, opts,
                                NULL, NULL) != CE_None ||
            GDALRasterIO(GDALGetRasterBand(dst, 1), GF_Read, 0, 0, rr->w, rr->h,
                         v, rr->w, rr->h, GDT_Int32, 0, 0) != CE_None) {
            set_err(err, errlen, "cannot rasterise %s: %s",
                    o->additional_source, CPLGetLastErrorMsg());
            GDALClose(vds);
            GDALClose(dst);
            free(v);
            goto done;
        }
        GDALClose(vds);
        GDALClose(dst);
        for (size_t i = 0; i < n; i++) {
            const int32_t a = v[i] < 0 ? -v[i] : v[i];

            if (a > 0)
                bg[i] = use_lclu ? *middle_offset + a : a;
        }
        free(v);
    }
    for (size_t i = 0; i < n; i++)
        if (rr->inst[i] < 2)
            rr->inst[i] = -bg[i];
    rc = 0;
done:
    free(bg);
    return rc;
}
