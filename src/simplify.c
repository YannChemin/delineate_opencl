/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Topology-aware simplification of a delineation (the
 *             reference's simplification package): rings are densified on
 *             a half-pixel lattice, the lattice records from which
 *             directions boundaries pass each node, nodes where the number
 *             of directions changes (junctions between fields) and block
 *             edges are kept fixed, and the pieces between fixed nodes are
 *             simplified with Douglas-Peucker, so neighbouring fields keep
 *             a shared boundary.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cpl_conv.h>
#include <cpl_string.h>

#include "cvport.h"
#include "internal.h"

typedef struct {
    double step[2], off[2];
    int dimx, dimy;
    uint8_t *inc; /* dimx * dimy * 4 direction flags. */
} lattice;

/* to_key_and_ipos: np.round (half to even), + 0.5, truncation. */
static long long to_key(const lattice *L, double px, double py, int *ix,
                        int *iy)
{
    const int x = (int)(nearbyint((px - L->off[0]) / L->step[0]) + 0.5);
    const int y = (int)(nearbyint((py - L->off[1]) / L->step[1]) + 0.5);

    *ix = x;
    *iy = y;
    if (x < 0 || x >= L->dimx || y < 0 || y >= L->dimy)
        return -1;
    return (long long)L->dimx * y + x;
}

typedef struct {
    double *xy;
    long long *key;
    uint8_t *ch;
    int n, cap;
} dense;

static int dense_push(dense *d, double x, double y, long long k, int ch)
{
    if (d->n == d->cap) {
        const int c = d->cap ? 2 * d->cap : 256;
        double *a = realloc(d->xy, sizeof(double) * 2 * c);
        long long *b = a ? realloc(d->key, sizeof(long long) * c) : NULL;
        uint8_t *e = b ? realloc(d->ch, (size_t)c) : NULL;

        if (a)
            d->xy = a;
        if (b)
            d->key = b;
        if (!e)
            return -1;
        d->ch = e;
        d->cap = c;
    }
    d->xy[2 * d->n] = x;
    d->xy[2 * d->n + 1] = y;
    d->key[d->n] = k;
    d->ch[d->n] = (uint8_t)ch;
    d->n++;
    return 0;
}

static void dense_free(dense *d)
{
    free(d->xy);
    free(d->key);
    free(d->ch);
}

/* SimplificationWorker.densify: every segment as lattice steps; segments
 * of a single step add no vertex, as there. */
static int densify(const lattice *L, OGRGeometryH ring, dense *d)
{
    const int n = OGR_G_GetPointCount(ring);

    d->n = 0;
    for (int i = 0; i < n; i++) {
        const double sx = OGR_G_GetX(ring, i), sy = OGR_G_GetY(ring, i);
        const double ex = OGR_G_GetX(ring, (i + 1) % n),
                     ey = OGR_G_GetY(ring, (i + 1) % n);
        int ix0, iy0, ix1, iy1, ch, l;
        const long long ks = to_key(L, sx, sy, &ix0, &iy0);
        int dx, dy;

        to_key(L, ex, ey, &ix1, &iy1);
        dx = ix1 - ix0;
        dy = iy1 - iy0;
        l = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
        if (l == 0)
            continue;
        if (abs(dx) >= abs(dy))
            ch = dx >= 0 ? 0 : 2;
        else
            ch = dy >= 0 ? 1 : 3;
        if (l > 1) {
            const double stx = L->step[0] * ((dx > 0) - (dx < 0));
            const double sty = L->step[1] * ((dy > 0) - (dy < 0));
            double px = sx, py = sy;

            if (dense_push(d, sx, sy, ks, ch) < 0)
                return -1;
            for (int s = 0; s < l - 1; s++) {
                int a, b;

                px += stx;
                py += sty;
                if (dense_push(d, px, py, to_key(L, px, py, &a, &b), ch) < 0)
                    return -1;
            }
        }
    }
    return 0;
}

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/* simplify_with_fixed (closed). Returns the point count written to out
 * (capacity: 2 * n + 4 points). */
static int simplify_with_fixed(const double *pts, int n, double eps, int *fixed,
                               int nf, double *out, double *tmp)
{
    int k = 0, m = 0;

    if (nf >= 2) {
        qsort(fixed, (size_t)nf, sizeof(int), cmp_int);
        for (int i = 1; i < nf; i++)
            if (fixed[i] != fixed[m])
                fixed[++m] = fixed[i];
        nf = m + 1;
    }
    if (nf < 2)
        return cv_approx_poly_dp(pts, n, eps, 1, out);
    for (int i = 0; i < nf; i++) {
        const int s = fixed[i], e = fixed[(i + 1) % nf];
        int len = 0, rev, a;

        if (s == e)
            continue;
        if (s < e)
            for (int p = s; p <= e; p++, len++)
                tmp[2 * len] = pts[2 * p], tmp[2 * len + 1] = pts[2 * p + 1];
        else {
            for (int p = s; p < n; p++, len++)
                tmp[2 * len] = pts[2 * p], tmp[2 * len + 1] = pts[2 * p + 1];
            for (int p = 0; p <= e; p++, len++)
                tmp[2 * len] = pts[2 * p], tmp[2 * len + 1] = pts[2 * p + 1];
        }
        /* The same direction for a boundary whichever field it bounds. */
        rev = tmp[2 * (len - 1) + 1] < tmp[1] ||
              (tmp[2 * (len - 1) + 1] == tmp[1] && tmp[2 * (len - 1)] < tmp[0]);
        if (rev)
            for (int p = 0; p < len / 2; p++)
                for (int c = 0; c < 2; c++) {
                    const double t = tmp[2 * p + c];

                    tmp[2 * p + c] = tmp[2 * (len - 1 - p) + c];
                    tmp[2 * (len - 1 - p) + c] = t;
                }
        a = cv_approx_poly_dp(tmp, len, eps, 0, out + 2 * k);
        out[2 * k] = tmp[0];
        out[2 * k + 1] = tmp[1];
        out[2 * (k + a - 1)] = tmp[2 * (len - 1)];
        out[2 * (k + a - 1) + 1] = tmp[2 * (len - 1) + 1];
        if (rev)
            for (int p = 0; p < a / 2; p++)
                for (int c = 0; c < 2; c++) {
                    const double t = out[2 * (k + p) + c];

                    out[2 * (k + p) + c] = out[2 * (k + a - 1 - p) + c];
                    out[2 * (k + a - 1 - p) + c] = t;
                }
        k += a;
    }
    return k;
}

/* ------------------------------------------------------------------------
 * Features of a block. */

typedef struct {
    GIntBig id;
    OGRGeometryH g;   /* Clipped and cleaned, or NULL. */
    OGRFeatureH src;  /* For the fields. */
    OGRGeometryH out; /* Simplified. */
} sfeat;

typedef struct {
    lattice *L;
    sfeat *f;
    int i0, i1, mode; /* 0 count vertices, 1 simplify. */
    double eps;
    int failed;
} sjob;

static void count_ring(lattice *L, OGRGeometryH ring, dense *d)
{
    if (OGR_G_GetPointCount(ring) < 3 || densify(L, ring, d) < 0)
        return;
    for (int i = 0; i < d->n; i++)
        if (d->key[i] >= 0) {
            const long long fk = d->key[i] * 4 + d->ch[i];

            if (fk < (long long)L->dimx * L->dimy * 4)
                __atomic_store_n(&L->inc[fk], 1, __ATOMIC_RELAXED);
        }
}

static int incidence(const lattice *L, long long k)
{
    if (k < 0 || k * 4 + 3 >= (long long)L->dimx * L->dimy * 4)
        return 0;
    return L->inc[k * 4] + L->inc[k * 4 + 1] + L->inc[k * 4 + 2] +
           L->inc[k * 4 + 3];
}

static OGRGeometryH simplify_polygon(const lattice *L, OGRGeometryH poly,
                                     double eps, dense *d)
{
    OGRGeometryH np = OGR_G_CreateGeometry(wkbPolygon);
    int empty = 1;

    for (int r = 0; r < OGR_G_GetGeometryCount(poly); r++) {
        OGRGeometryH ring = OGR_G_GetGeometryRef(poly, r);
        int count, start = 0, nv = 0, nf = 0, prev_edge = 0, *inc, *fixed;
        double *v, *s1, *s2, *tmp;

        if (densify(L, ring, d) < 0)
            break;
        count = d->n;
        if (count < 3)
            continue;
        inc = malloc(sizeof(int) * count);
        fixed = malloc(sizeof(int) * (2 * count + 2));
        v = malloc(sizeof(double) * 2 * count);
        s1 = malloc(sizeof(double) * 2 * (2 * count + 4));
        s2 = malloc(sizeof(double) * 2 * (2 * count + 4));
        tmp = malloc(sizeof(double) * 2 * (2 * count + 4));
        if (!inc || !fixed || !v || !s1 || !s2 || !tmp)
            goto next;
        for (int j = 0; j < count; j++)
            inc[j] = incidence(L, d->key[j]);
        for (int j = 1; j < count; j++)
            if (d->xy[2 * j] > d->xy[2 * start] ||
                (d->xy[2 * j] == d->xy[2 * start] &&
                 d->xy[2 * j + 1] > d->xy[2 * start + 1]))
                start = j;
        for (int jj = start; jj < start + count; jj++) {
            const int j = jj % count;
            const long long key = d->key[j];
            int anchor = 0, is_edge;

            if (key < 0) {
                prev_edge = 0;
                continue;
            }
            is_edge = key < L->dimx || (key + 1) % L->dimx == 0 ||
                      key % L->dimx == 0 ||
                      key >= (long long)(L->dimy - 1) * L->dimx;
            if (!prev_edge && is_edge)
                anchor = 1;
            else if (prev_edge && !is_edge)
                anchor = 2;
            v[2 * nv] = d->xy[2 * j];
            v[2 * nv + 1] = d->xy[2 * j + 1];
            nv++;
            if (anchor > 0) {
                /* As the reference: prev_is_edge is not updated here. */
                fixed[nf++] = nv - anchor;
                continue;
            }
            {
                const int pi = inc[(jj - 1 + count) % count], ci = inc[j],
                          ni = inc[(jj + 1) % count];

                if (ci > pi || ci > ni)
                    anchor = 1;
            }
            prev_edge = is_edge;
            if (anchor > 0)
                fixed[nf++] = nv - anchor;
        }
        if (nv > 2) {
            int n1 = simplify_with_fixed(v, nv, eps, fixed, nf, s1, tmp);
            int n2 = simplify_with_fixed(s1, n1, 1e-3 * eps, fixed, 0, s2, tmp);

            if (n2 > 2) {
                OGRGeometryH nr = OGR_G_CreateGeometry(wkbLinearRing);

                for (int p = 0; p < n2; p++)
                    OGR_G_AddPoint_2D(nr, s2[2 * p], s2[2 * p + 1]);
                OGR_G_CloseRings(nr);
                OGR_G_AddGeometryDirectly(np, nr);
                empty = 0;
            }
        }
    next:
        free(inc);
        free(fixed);
        free(v);
        free(s1);
        free(s2);
        free(tmp);
    }
    if (empty) {
        OGR_G_DestroyGeometry(np);
        return NULL;
    }
    {
        OGRGeometryH b = OGR_G_Buffer(np, 0, 30);

        OGR_G_DestroyGeometry(np);
        if (b && wkbFlatten(OGR_G_GetGeometryType(b)) == wkbPolygon)
            b = OGR_G_ForceToMultiPolygon(b);
        return b;
    }
}

/* Polygons of a clipped geometry (handle_any_geom). */
static int collect_polys(OGRGeometryH g, OGRGeometryH *out, int *n, int cap)
{
    if (wkbFlatten(OGR_G_GetGeometryType(g)) == wkbPolygon) {
        if (*n < cap)
            out[(*n)++] = g;
        return 0;
    }
    for (int i = 0; i < OGR_G_GetGeometryCount(g); i++)
        collect_polys(OGR_G_GetGeometryRef(g, i), out, n, cap);
    return 0;
}

static void sjob_run(void *arg)
{
    sjob *j = arg;
    dense d = {0};
    OGRGeometryH polys[4096];

    for (int i = j->i0; i < j->i1; i++) {
        sfeat *f = &j->f[i];
        int np = 0;

        if (!f->g)
            continue;
        collect_polys(f->g, polys, &np, 4096);
        if (j->mode == 0) {
            for (int p = 0; p < np; p++)
                for (int r = 0; r < OGR_G_GetGeometryCount(polys[p]); r++)
                    count_ring(j->L, OGR_G_GetGeometryRef(polys[p], r), &d);
        }
        else {
            OGRGeometryH mp = NULL;

            /* One output feature per polygon part, as the reference. */
            for (int p = 0; p < np; p++) {
                OGRGeometryH s = simplify_polygon(j->L, polys[p], j->eps, &d);

                if (!s)
                    continue;
                if (!mp)
                    mp = OGR_G_CreateGeometry(wkbGeometryCollection);
                OGR_G_AddGeometryDirectly(mp, s);
            }
            f->out = mp;
        }
    }
    dense_free(&d);
}

/* Read the features intersecting the block, clipped to it. */
static int read_block(OGRLayerH l, int idf, const double ext[4], sfeat **fs,
                      int *nfs, int *cap)
{
    OGRGeometryH box = OGR_G_CreateGeometry(wkbPolygon);
    OGRGeometryH ring = OGR_G_CreateGeometry(wkbLinearRing);
    OGRFeatureH ft;

    OGR_G_AddPoint_2D(ring, ext[0], ext[2]);
    OGR_G_AddPoint_2D(ring, ext[1], ext[2]);
    OGR_G_AddPoint_2D(ring, ext[1], ext[3]);
    OGR_G_AddPoint_2D(ring, ext[0], ext[3]);
    OGR_G_AddPoint_2D(ring, ext[0], ext[2]);
    OGR_G_AddGeometryDirectly(box, ring);
    OGR_L_SetSpatialFilter(l, box);
    OGR_L_ResetReading(l);
    *nfs = 0;
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        OGRGeometryH g = OGR_F_GetGeometryRef(ft), v = NULL, c, cb;
        sfeat *f;

        if (!g) {
            OGR_F_Destroy(ft);
            continue;
        }
        if (!OGR_G_IsValid(g))
            v = OGR_G_MakeValid(g);
        c = OGR_G_Intersection(box, v ? v : g);
        cb = c ? OGR_G_Buffer(c, 0, 30) : NULL;
        if (v)
            OGR_G_DestroyGeometry(v);
        if (c)
            OGR_G_DestroyGeometry(c);
        if (cb && (OGR_G_IsEmpty(cb) || !OGR_G_IsValid(cb))) {
            OGR_G_DestroyGeometry(cb);
            cb = NULL;
        }
        if (grow((void **)fs, cap, *nfs + 1, sizeof(sfeat)) < 0) {
            OGR_F_Destroy(ft);
            if (cb)
                OGR_G_DestroyGeometry(cb);
            OGR_G_DestroyGeometry(box);
            return -1;
        }
        f = &(*fs)[(*nfs)++];
        f->id = OGR_F_GetFieldAsInteger64(ft, idf);
        f->g = cb;
        f->src = ft;
        f->out = NULL;
    }
    OGR_L_SetSpatialFilter(l, NULL);
    OGR_G_DestroyGeometry(box);
    return 0;
}

static void free_block(sfeat *fs, int n)
{
    for (int i = 0; i < n; i++) {
        if (fs[i].g)
            OGR_G_DestroyGeometry(fs[i].g);
        if (fs[i].out)
            OGR_G_DestroyGeometry(fs[i].out);
        OGR_F_Destroy(fs[i].src);
    }
}

static void run_pass(pool *pl, lattice *L, sfeat *fs, int n, int mode,
                     double eps, int threads)
{
    const int nj = n < threads * 4 ? (n > 0 ? n : 1) : threads * 4;
    sjob *jobs = calloc((size_t)nj, sizeof(sjob));

    if (!jobs)
        return;
    for (int k = 0; k < nj; k++) {
        jobs[k].L = L;
        jobs[k].f = fs;
        jobs[k].i0 = (int)((long long)n * k / nj);
        jobs[k].i1 = (int)((long long)n * (k + 1) / nj);
        jobs[k].mode = mode;
        jobs[k].eps = eps;
        pool_submit(pl, sjob_run, &jobs[k]);
    }
    pool_wait(pl);
    free(jobs);
}

static int cmp_pair(const void *a, const void *b)
{
    const GIntBig *x = a, *y = b;

    if (x[0] != y[0])
        return x[0] < y[0] ? -1 : 1;
    return x[1] < y[1] ? -1 : x[1] > y[1];
}

/* dissolve_inplace: one feature per id, then areas in m2 (EPSG:6933). */
static int dissolve(GDALDatasetH ds, OGRLayerH l, int idf, int bgf, int af,
                    char *err, size_t errlen)
{
    OGRFeatureH ft;
    GIntBig *ids = NULL, *fids = NULL;
    int n = 0, cap = 0, cap2 = 0;
    OGRSpatialReferenceH dst = OSRNewSpatialReference(NULL);
    OGRCoordinateTransformationH ct;
    int bad = 0;

    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        if (grow((void **)&ids, &cap, n + 1, sizeof(GIntBig)) < 0 ||
            grow((void **)&fids, &cap2, n + 1, sizeof(GIntBig)) < 0) {
            OGR_F_Destroy(ft);
            free(ids);
            free(fids);
            set_err(err, errlen, "out of memory");
            return -1;
        }
        ids[n] = OGR_F_GetFieldAsInteger64(ft, idf);
        fids[n++] = OGR_F_GetFID(ft);
        OGR_F_Destroy(ft);
    }
    bad |= OGR_L_StartTransaction(l) != OGRERR_NONE;
    {
        /* Features grouped by id, in layer order within a group. */
        GIntBig *key = malloc(sizeof(GIntBig) * 2 * ((size_t)n + 1));

        if (!key) {
            OGR_L_RollbackTransaction(l);
            free(ids);
            free(fids);
            set_err(err, errlen, "out of memory");
            return -1;
        }
        for (int i = 0; i < n; i++)
            key[2 * i] = ids[i], key[2 * i + 1] = i;
        qsort(key, (size_t)n, 2 * sizeof(GIntBig), cmp_pair);
        for (int i = 0; i < n;) {
            int e = i;

            while (e < n && key[2 * e] == key[2 * i])
                e++;
            if (e - i > 1) {
                OGRGeometryH u = NULL;
                int bg = 0;

                for (int k = i; k < e; k++) {
                    const GIntBig fid = fids[key[2 * k + 1]];
                    OGRFeatureH f = OGR_L_GetFeature(l, fid);
                    OGRGeometryH g = f ? OGR_F_GetGeometryRef(f) : NULL;

                    if (k == i && f)
                        bg = OGR_F_GetFieldAsInteger(f, bgf);
                    if (g) {
                        if (!u)
                            u = OGR_G_Clone(g);
                        else {
                            OGRGeometryH t = OGR_G_Union(u, g);

                            OGR_G_DestroyGeometry(u);
                            u = t;
                        }
                    }
                    if (f)
                        OGR_F_Destroy(f);
                    bad |= OGR_L_DeleteFeature(l, fid) != OGRERR_NONE;
                }
                if (u) {
                    OGRFeatureH nf = OGR_F_Create(OGR_L_GetLayerDefn(l));

                    if (wkbFlatten(OGR_G_GetGeometryType(u)) != wkbMultiPolygon)
                        u = OGR_G_ForceToMultiPolygon(u);
                    OGR_F_SetFieldInteger64(nf, idf, key[2 * i]);
                    /* The reference leaves bg unset on dissolved fields; it
                     * is kept here. */
                    OGR_F_SetFieldInteger(nf, bgf, bg);
                    OGR_F_SetGeometryDirectly(nf, u);
                    bad |= OGR_L_CreateFeature(l, nf) != OGRERR_NONE;
                    OGR_F_Destroy(nf);
                }
            }
            i = e;
        }
        free(key);
    }
    bad |= OGR_L_CommitTransaction(l) != OGRERR_NONE;
    free(ids);
    free(fids);
    if (bad) {
        OSRDestroySpatialReference(dst);
        set_err(err, errlen, "cannot dissolve the simplified fields: %s",
                CPLGetLastErrorMsg());
        return -1;
    }

    OSRImportFromEPSG(dst, 6933);
    OSRSetAxisMappingStrategy(dst, OAMS_TRADITIONAL_GIS_ORDER);
    {
        OGRSpatialReferenceH src = OSRClone(OGR_L_GetSpatialRef(l));

        OSRSetAxisMappingStrategy(src, OAMS_TRADITIONAL_GIS_ORDER);
        ct = OCTNewCoordinateTransformation(src, dst);
        OSRDestroySpatialReference(src);
    }
    OSRDestroySpatialReference(dst);
    if (!ct) {
        set_err(err, errlen, "no transformation to EPSG:6933");
        return -1;
    }
    bad |= OGR_L_StartTransaction(l) != OGRERR_NONE;
    OGR_L_ResetReading(l);
    while ((ft = OGR_L_GetNextFeature(l)) != NULL) {
        OGRGeometryH g = OGR_F_GetGeometryRef(ft);

        if (g) {
            OGRGeometryH c = OGR_G_Clone(g);

            OGR_G_Transform(c, ct);
            OGR_F_SetFieldDouble(ft, af, OGR_G_Area(c));
            OGR_G_DestroyGeometry(c);
            bad |= OGR_L_SetFeature(l, ft) != OGRERR_NONE;
        }
        OGR_F_Destroy(ft);
    }
    bad |= OGR_L_CommitTransaction(l) != OGRERR_NONE;
    OCTDestroyCoordinateTransformation(ct);
    (void)ds;
    if (bad) {
        set_err(err, errlen, "cannot write the field areas: %s",
                CPLGetLastErrorMsg());
        return -1;
    }
    return 0;
}

int simplify_run(const char *src, const char *dst, const char *layer,
                 int superres_scale, double epsilon_scale,
                 const int resolution[2], int threads, progress *pg, char *err,
                 size_t errlen)
{
    GDALDatasetH in =
        GDALOpenEx(src, GDAL_OF_VECTOR | GDAL_OF_READONLY, NULL, NULL, NULL);
    GDALDatasetH out = NULL;
    OGRLayerH sl, dl = NULL;
    const char *vx, *vy;
    lattice L;
    double eps, ext[4], minx, miny, width, height;
    OGREnvelope env;
    sfeat *fs = NULL;
    int nfs = 0, fcap = 0, rc = -1, idf, bgf, af, nblocks, iblock = 0, bad = 0;
    pool *pl = NULL;
    char buf[64];

    memset(&L, 0, sizeof(L));
    sl = in ? GDALDatasetGetLayerByName(in, layer) : NULL;
    if (!sl) {
        set_err(err, errlen, "cannot open layer %s of %s", layer, src);
        goto done;
    }
    vx = GDALGetMetadataItem(in, "VERTEX_STEP_X", NULL);
    vy = GDALGetMetadataItem(in, "VERTEX_STEP_Y", NULL);
    if (!vx || !vy) {
        set_err(err, errlen,
                "%s has no VERTEX_STEP_X/Y metadata: not a delineation output",
                src);
        goto done;
    }
    L.step[0] = fabs(atof(vx) / 2);
    L.step[1] = fabs(atof(vy) / 2);
    eps = 2 * epsilon_scale * superres_scale *
          sqrt(L.step[0] * L.step[0] + L.step[1] * L.step[1]);
    L.dimx = resolution[0] > 0 ? resolution[0] : 16384;
    L.dimy = resolution[1] > 0 ? resolution[1] : 16384;
    idf = OGR_FD_GetFieldIndex(OGR_L_GetLayerDefn(sl), "id");
    bgf = OGR_FD_GetFieldIndex(OGR_L_GetLayerDefn(sl), "bg");
    af = OGR_FD_GetFieldIndex(OGR_L_GetLayerDefn(sl), "area");
    if (idf < 0 || bgf < 0 || af < 0) {
        set_err(err, errlen, "%s: layer %s lacks the id, bg and area fields",
                src, layer);
        goto done;
    }
    L.inc = calloc((size_t)L.dimx * L.dimy, 4);
    pl = pool_create(threads);
    if (!L.inc || !pl) {
        set_err(err, errlen, "out of memory for a %dx%d simplification raster",
                L.dimx, L.dimy);
        goto done;
    }

    /* Destination: same fields, MultiPolygon, metadata plus epsilon. */
    unlink(dst);
    out = GDALCreate(GDALGetDriverByName("GPKG"), dst, 0, 0, 0, GDT_Unknown,
                     NULL);
    if (!out) {
        set_err(err, errlen, "cannot create %s: %s", dst, CPLGetLastErrorMsg());
        goto done;
    }
    {
        char **md = CSLDuplicate(GDALGetMetadata(in, NULL));

        snprintf(buf, sizeof(buf), "%.17g", eps);
        md = CSLSetNameValue(md, "SIMPLIFICATION_EPSILON", buf);
        GDALSetMetadata(out, md, NULL);
        CSLDestroy(md);
    }
    dl = GDALDatasetCreateLayer(out, layer, OGR_L_GetSpatialRef(sl),
                                wkbMultiPolygon, NULL);
    for (int i = 0; dl && i < OGR_FD_GetFieldCount(OGR_L_GetLayerDefn(sl)); i++)
        OGR_L_CreateField(dl, OGR_FD_GetFieldDefn(OGR_L_GetLayerDefn(sl), i),
                          TRUE);
    if (!dl) {
        set_err(err, errlen, "cannot create layer %s in %s", layer, dst);
        goto done;
    }

    OGR_L_GetExtent(sl, &env, TRUE);
    ext[0] = env.MinX, ext[1] = env.MaxX, ext[2] = env.MinY, ext[3] = env.MaxY;
    width = (L.dimx - 1) * L.step[0];
    height = (L.dimy - 1) * L.step[1];
    nblocks = (int)(ceil((ext[1] - ext[0]) / width) *
                    ceil((ext[3] - ext[2]) / height));
    nblocks = nblocks > 0 ? nblocks : 1;
    minx = ext[0];
    miny = ext[2];
    for (;;) {
        const double bx[4] = {minx, minx + width, miny, miny + height};

        memset(L.inc, 0, (size_t)L.dimx * L.dimy * 4);
        L.off[0] = minx;
        L.off[1] = miny;
        if (read_block(sl, idf, bx, &fs, &nfs, &fcap) < 0) {
            set_err(err, errlen, "out of memory");
            goto done;
        }
        run_pass(pl, &L, fs, nfs, 0, eps, threads);
        run_pass(pl, &L, fs, nfs, 1, eps, threads);
        bad |= OGR_L_StartTransaction(dl) != OGRERR_NONE;
        for (int i = 0; i < nfs; i++) {
            OGRGeometryH c = fs[i].out;

            for (int p = 0; c && p < OGR_G_GetGeometryCount(c); p++) {
                OGRFeatureH nf = OGR_F_Create(OGR_L_GetLayerDefn(dl));

                OGR_F_SetFrom(nf, fs[i].src, TRUE);
                OGR_F_SetFID(nf, OGRNullFID);
                OGR_F_SetGeometry(nf, OGR_G_GetGeometryRef(c, p));
                bad |= OGR_L_CreateFeature(dl, nf) != OGRERR_NONE;
                OGR_F_Destroy(nf);
            }
        }
        bad |= OGR_L_CommitTransaction(dl) != OGRERR_NONE;
        free_block(fs, nfs);
        if (bad) {
            set_err(err, errlen, "cannot write to %s: %s", dst,
                    CPLGetLastErrorMsg());
            nfs = 0;
            goto done;
        }
        progress_report(pg, "simplification", (++iblock) * 0.9 / nblocks, NULL);
        minx += width;
        if (minx >= ext[1]) {
            miny += height;
            minx = ext[0];
            if (miny >= ext[3])
                break;
        }
    }
    if (dissolve(out, dl, idf, bgf, af, err, errlen) < 0)
        goto done;
    rc = 0;
done:
    free(fs);
    free(L.inc);
    pool_destroy(pl);
    if (out)
        GDALClose(out);
    if (in)
        GDALClose(in);
    return rc;
}

int delineatecl_simplify(const char *src, const char *dst,
                         const char *layer_name, int superres_scale,
                         double epsilon_scale, const int resolution[2],
                         int threads, int verbose, char *err, size_t errlen)
{
    progress pg;
    delineatecl_options o;
    const logger lg = {verbose, NULL, NULL};
    int rc;

    delineatecl_options_default(&o);
    GDALAllRegister();
    progress_init(&pg, &o, &lg, "simplify");
    rc = simplify_run(src, dst, layer_name ? layer_name : "fields",
                      superres_scale, epsilon_scale, resolution,
                      threads > 0 ? threads : num_cpus(), &pg, err, errlen);
    progress_end(&pg, rc == 0, rc == 0 ? "done" : err);
    return rc;
}
