/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    C versions of the OpenCV routines the Delineate-Anything
 *             reference relies on. They follow the algorithms of OpenCV
 *             4.x (imgproc: resize.cpp, morph, contours.cpp, drawing.cpp,
 *             approx.cpp; Apache-2.0) closely enough to give the same
 *             pixels, which tests/cvport_test.py checks against cv2.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cvport.h"

/* ------------------------------------------------------------------------
 * Resize. */

#define RESIZE_COEF_BITS 11
#define RESIZE_COEF_SCALE (1 << RESIZE_COEF_BITS)

static void cubic_coeffs(float x, float *c)
{
    const float A = -0.75f;

    c[0] = ((A * (x + 1) - 5 * A) * (x + 1) + 8 * A) * (x + 1) - 4 * A;
    c[1] = ((A + 2) * x - (A + 3)) * x * x + 1;
    c[2] = ((A + 2) * (1 - x) - (A + 3)) * (1 - x) * (1 - x) + 1;
    c[3] = 1.f - c[0] - c[1] - c[2];
}

static short sat_short(float v)
{
    const int i = (int)lrintf(v);

    return (short)(i < SHRT_MIN ? SHRT_MIN : i > SHRT_MAX ? SHRT_MAX : i);
}

/* Source index and fixed-point weights of every output column or row, as
 * resize() computes them for INTER_CUBIC on 8-bit data. */
static void cubic_table(int ssize, int dsize, int *ofs, short *alpha)
{
    const double scale = (double)ssize / dsize;

    for (int d = 0; d < dsize; d++) {
        float f = (float)((d + 0.5) * scale - 0.5);
        const int s = (int)floorf(f);
        float c[4];

        f -= s;
        cubic_coeffs(f, c);
        ofs[d] = s;
        for (int k = 0; k < 4; k++)
            alpha[d * 4 + k] = sat_short(c[k] * RESIZE_COEF_SCALE);
    }
}

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void cv_resize_cubic_u8(const uint8_t *src, int sw, int sh, int sstride,
                        uint8_t *dst, int dw, int dh, int dstride, int cn)
{
    int *xofs = malloc(sizeof(int) * dw), *yofs = malloc(sizeof(int) * dh);
    short *xa = malloc(sizeof(short) * 4 * dw);
    short *ya = malloc(sizeof(short) * 4 * dh);
    int *rows = malloc(sizeof(int) * 4 * (size_t)dw * cn);
    int cached[4] = {INT_MIN, INT_MIN, INT_MIN, INT_MIN};

    if (!xofs || !yofs || !xa || !ya || !rows)
        goto done;
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; y++)
            memcpy(dst + (size_t)y * dstride, src + (size_t)y * sstride,
                   (size_t)dw * cn);
        goto done;
    }
    cubic_table(sw, dw, xofs, xa);
    cubic_table(sh, dh, yofs, ya);
    for (int y = 0; y < dh; y++) {
        int *r[4];

        /* Horizontal pass of the four source rows (replicated border). */
        for (int k = 0; k < 4; k++) {
            const int sy = clampi(yofs[y] - 1 + k, 0, sh - 1);
            int slot = sy & 3;

            r[k] = rows + (size_t)slot * dw * cn;
            if (cached[slot] == sy)
                continue;
            cached[slot] = sy;
            {
                const uint8_t *s = src + (size_t)sy * sstride;

                for (int x = 0; x < dw; x++) {
                    const short *a = xa + x * 4;

                    for (int c = 0; c < cn; c++) {
                        int v = 0;

                        for (int j = 0; j < 4; j++) {
                            const int sx = clampi(xofs[x] - 1 + j, 0, sw - 1);

                            v += s[sx * cn + c] * a[j];
                        }
                        r[k][x * cn + c] = v;
                    }
                }
            }
        }
        {
            /* Vertical pass as OpenCV's vectorised VResizeCubicVec_32s8u:
             * in float, round to nearest even. Separate multiplies and
             * adds (this file is built with -ffp-contract=off): fused
             * ones change about one pixel in 10^5. */
            const float scale =
                1.f / (RESIZE_COEF_SCALE * (float)RESIZE_COEF_SCALE);
            const short *bs = ya + y * 4;
            const float b0 = bs[0] * scale, b1 = bs[1] * scale,
                        b2 = bs[2] * scale, b3 = bs[3] * scale;
            uint8_t *d = dst + (size_t)y * dstride;

            for (int i = 0; i < dw * cn; i++) {
                const float v = (float)r[0][i] * b0 +
                                ((float)r[1][i] * b1 +
                                 ((float)r[2][i] * b2 + (float)r[3][i] * b3));

                d[i] = (uint8_t)clampi((int)lrintf(v), 0, 255);
            }
        }
    }
done:
    free(xofs);
    free(yofs);
    free(xa);
    free(ya);
    free(rows);
}

void cv_resize_nearest_exact_u8(const uint8_t *src, int sw, int sh, int sstride,
                                uint8_t *dst, int dw, int dh, int dstride)
{
    const double fx = (double)sw / dw, fy = (double)sh / dh;

    for (int y = 0; y < dh; y++) {
        const int sy = clampi((int)floor((y + 0.5) * fy), 0, sh - 1);

        for (int x = 0; x < dw; x++) {
            const int sx = clampi((int)floor((x + 0.5) * fx), 0, sw - 1);

            dst[(size_t)y * dstride + x] = src[(size_t)sy * sstride + sx];
        }
    }
}

/* ------------------------------------------------------------------------
 * Erosion: separable minimum (a rectangle is separable), border ignored. */

int cv_erode_rect_u8(uint8_t *img, int w, int h, int k)
{
    const int r = k / 2;
    uint8_t *tmp = malloc((size_t)w * h);

    if (!tmp)
        return -1;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = img + (size_t)y * w;
        uint8_t *d = tmp + (size_t)y * w;

        for (int x = 0; x < w; x++) {
            uint8_t m = 255;

            for (int j = x - r; j <= x + r; j++)
                if (j >= 0 && j < w && s[j] < m)
                    m = s[j];
            d[x] = m;
        }
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t m = 255;

            for (int j = y - r; j <= y + r; j++)
                if (j >= 0 && j < h && tmp[(size_t)j * w + x] < m)
                    m = tmp[(size_t)j * w + x];
            img[(size_t)y * w + x] = m;
        }
    free(tmp);
    return 0;
}

/* ------------------------------------------------------------------------
 * Outer contours (findContours, RETR_EXTERNAL, CHAIN_APPROX_SIMPLE). */

/* Chain code steps: E, NE, N, NW, W, SW, S, SE (y down). */
static const int code_dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
static const int code_dy[8] = {0, -1, -1, -1, 0, 1, 1, 1};

struct pts {
    int *xy, n, cap;
};

static int pts_push(struct pts *p, int x, int y)
{
    if (p->n == p->cap) {
        int c = p->cap ? 2 * p->cap : 64;
        int *t = realloc(p->xy, sizeof(int) * 2 * c);

        if (!t)
            return -1;
        p->xy = t;
        p->cap = c;
    }
    p->xy[2 * p->n] = x;
    p->xy[2 * p->n + 1] = y;
    p->n++;
    return 0;
}

/* Follow the outer border that starts at (x, y) in the padded image pad
 * (stride pw, 0 outside the components), as icvFetchContour does for an
 * outer border, writing the CHAIN_APPROX_SIMPLE vertices (unpadded). */
static int fetch_outer(const uint8_t *pad, int pw, int x, int y,
                       struct pts *out)
{
    int delta[16];
    const long i0 = (long)y * pw + x;
    long i1, i3, i4 = 0;
    int s, s_end, prev_s;
    int px = x - 1, py = y - 1;

    for (int k = 0; k < 8; k++)
        delta[k] = delta[k + 8] = code_dx[k] + code_dy[k] * pw;
    s_end = s = 4;
    do {
        s = (s - 1) & 7;
        i1 = i0 + delta[s];
    } while (pad[i1] == 0 && s != s_end);
    if (s == s_end) /* Single pixel. */
        return pts_push(out, px, py);
    i3 = i0;
    prev_s = s ^ 4;
    for (;;) {
        s_end = s;
        while (s < 15) {
            i4 = i3 + delta[++s];
            if (pad[i4] != 0)
                break;
        }
        s &= 7;
        if (s != prev_s) {
            if (pts_push(out, px, py) < 0)
                return -1;
            prev_s = s;
        }
        px += code_dx[s];
        py += code_dy[s];
        if (i4 == i0 && i3 == i1)
            break;
        i3 = i4;
        s = (s + 4) & 7;
    }
    return 0;
}

static double contour_area(const struct pts *p)
{
    double a = 0;

    if (p->n < 3)
        return 0;
    for (int i = 0; i < p->n; i++) {
        const int j = (i + 1) % p->n;

        a += (double)p->xy[2 * i] * p->xy[2 * j + 1] -
             (double)p->xy[2 * j] * p->xy[2 * i + 1];
    }
    return fabs(a * 0.5);
}

/* ------------------------------------------------------------------------
 * fillPoly with LINE_4 (shift 0): edges drawn with the 4-connected line
 * iterator, interior filled by the edge collection scan. */

#define XY_SHIFT 16
#define XY_ONE (1LL << XY_SHIFT)

static void line4(uint8_t *img, int w, int h, long long x1, long long y1,
                  long long x2, long long y2)
{
    long long dx = x2 - x1, dy = y2 - y1, err, plus_delta, minus_delta;
    long long count;
    long long major_x = 1, major_y = 0, minor_x = 0, minor_y = 1;
    long long x, y;

    if (dx < 0) { /* leftToRight: start from the left end. */
        long long t;

        dx = -dx;
        dy = -dy;
        t = x1, x1 = x2, x2 = t;
        t = y1, y1 = y2, y2 = t;
    }
    if (dy < 0) {
        dy = -dy;
        minor_y = -1;
    }
    if (dy > dx) { /* Swap the roles of the axes. */
        long long t;

        t = dx, dx = dy, dy = t;
        t = major_x, major_x = minor_x, minor_x = t;
        t = major_y, major_y = minor_y, minor_y = t;
    }
    err = 0;
    plus_delta = 2 * dx + 2 * dy;
    minus_delta = -2 * dy;
    count = dx + dy + 1;
    x = x1, y = y1;
    for (long long i = 0; i < count; i++) {
        if (x >= 0 && x < w && y >= 0 && y < h)
            img[y * w + x] = 1;
        if (err < 0) {
            err += minus_delta + plus_delta;
            x += minor_x;
            y += minor_y;
        }
        else {
            err += minus_delta;
            x += major_x;
            y += major_y;
        }
    }
}

struct edge {
    int y0, y1;
    long long x, dx;
    struct edge *next;
};

static int cmp_edges(const void *pa, const void *pb)
{
    const struct edge *a = pa, *b = pb;

    if (a->y0 != b->y0)
        return a->y0 < b->y0 ? -1 : 1;
    if (a->x != b->x)
        return a->x < b->x ? -1 : 1;
    if (a->dx != b->dx)
        return a->dx < b->dx ? -1 : 1;
    return 0;
}

static int fill_poly4(uint8_t *img, int w, int h, const struct pts *p)
{
    struct edge *edges = malloc(sizeof(struct edge) * (p->n + 1)), tmp, *e;
    int total = 0, y_max = INT_MIN, y_min = INT_MAX, i, y;
    long long x_max = LLONG_MIN, x_min = LLONG_MAX;

    if (!edges)
        return -1;
    {
        long long x0 = (long long)p->xy[2 * (p->n - 1)] << XY_SHIFT;
        long long y0 = p->xy[2 * (p->n - 1) + 1];

        for (i = 0; i < p->n; i++) {
            const long long x1 = (long long)p->xy[2 * i] << XY_SHIFT;
            const long long y1 = p->xy[2 * i + 1];

            line4(img, w, h, (x0 + (XY_ONE >> 1)) >> XY_SHIFT, y0,
                  (x1 + (XY_ONE >> 1)) >> XY_SHIFT, y1);
            if (y0 != y1) {
                struct edge *ed = &edges[total++];

                ed->dx = (x1 - x0) / (y1 - y0);
                if (y0 < y1) {
                    ed->y0 = (int)y0;
                    ed->y1 = (int)y1;
                    ed->x = x0;
                }
                else {
                    ed->y0 = (int)y1;
                    ed->y1 = (int)y0;
                    ed->x = x1;
                }
            }
            x0 = x1;
            y0 = y1;
        }
    }
    if (total < 2) {
        free(edges);
        return 0;
    }
    for (i = 0; i < total; i++) {
        const struct edge *e1 = &edges[i];
        const long long x1 = e1->x + (e1->y1 - e1->y0) * e1->dx;

        y_min = e1->y0 < y_min ? e1->y0 : y_min;
        y_max = e1->y1 > y_max ? e1->y1 : y_max;
        x_min = e1->x < x_min ? e1->x : x_min;
        x_max = e1->x > x_max ? e1->x : x_max;
        x_min = x1 < x_min ? x1 : x_min;
        x_max = x1 > x_max ? x1 : x_max;
    }
    if (y_max < 0 || y_min >= h || x_max < 0 ||
        x_min >= ((long long)w << XY_SHIFT)) {
        free(edges);
        return 0;
    }
    qsort(edges, (size_t)total, sizeof(*edges), cmp_edges);
    edges[total].y0 = INT_MAX;
    tmp.next = NULL;
    i = 0;
    e = &edges[0];
    y_max = y_max < h ? y_max : h;
    for (y = e->y0; y < y_max; y++) {
        struct edge *last, *prelast, *keep_prelast;
        int draw = 0;
        const int clipline = y < 0;

        prelast = &tmp;
        last = tmp.next;
        while (last || e->y0 == y) {
            if (last && last->y1 == y) {
                prelast->next = last->next;
                last = last->next;
                continue;
            }
            keep_prelast = prelast;
            if (last && (e->y0 > y || last->x < e->x)) {
                prelast = last;
                last = last->next;
            }
            else if (i < total) {
                prelast->next = e;
                e->next = last;
                prelast = e;
                e = &edges[++i];
            }
            else
                break;
            if (draw) {
                if (!clipline) {
                    int x1, x2;

                    if (keep_prelast->x > prelast->x) {
                        x1 = (int)(prelast->x >> XY_SHIFT);
                        x2 = (int)(keep_prelast->x >> XY_SHIFT);
                    }
                    else {
                        x1 = (int)(keep_prelast->x >> XY_SHIFT);
                        x2 = (int)(prelast->x >> XY_SHIFT);
                    }
                    if (x1 < w && x2 >= 0) {
                        x1 = x1 < 0 ? 0 : x1;
                        x2 = x2 >= w ? w - 1 : x2;
                        memset(img + (size_t)y * w + x1, 1,
                               (size_t)(x2 - x1 + 1));
                    }
                }
                keep_prelast->x += keep_prelast->dx;
                prelast->x += prelast->dx;
            }
            draw ^= 1;
        }
        /* Bubble sort of the active edges by x. */
        keep_prelast = NULL;
        do {
            struct edge *last_exchange = NULL;

            prelast = &tmp;
            last = tmp.next;
            while (last != keep_prelast && last->next != NULL) {
                struct edge *te = last->next;

                if (last->x > te->x) {
                    prelast->next = te;
                    last->next = te->next;
                    te->next = last;
                    prelast = te;
                    last_exchange = prelast;
                }
                else {
                    prelast = last;
                    last = te;
                }
            }
            if (last_exchange == NULL)
                break;
            keep_prelast = last_exchange;
        } while (keep_prelast != tmp.next && keep_prelast != &tmp);
    }
    free(edges);
    return 0;
}

/* ------------------------------------------------------------------------
 * Biggest outer component. */

int cv_biggest_component(uint8_t *img, int w, int h)
{
    const int pw = w + 2, ph = h + 2;
    uint8_t *pad = calloc((size_t)pw * ph, 1);
    int *lab = calloc((size_t)w * h, sizeof(int));
    int *stack = NULL;
    uint8_t *outside = NULL;
    struct pts cur = {0}, best = {0};
    double best_area = -1;
    int ncomp = 0, rc = -1;

    if (!pad || !lab)
        goto done;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            pad[(size_t)(y + 1) * pw + x + 1] = img[(size_t)y * w + x] != 0;

    /* Background 4-connected to the frame: a component touching it is an
     * outer one; a component inside a hole of another is not listed by
     * RETR_EXTERNAL. */
    outside = calloc((size_t)pw * ph, 1);
    stack = malloc(sizeof(int) * (size_t)pw * ph);
    if (!outside || !stack)
        goto done;
    {
        int sp = 0;

        stack[sp++] = 0;
        outside[0] = 1;
        while (sp > 0) {
            const int p = stack[--sp], x = p % pw, y = p / pw;
            const int nb[4] = {x > 0 ? p - 1 : -1, x < pw - 1 ? p + 1 : -1,
                               y > 0 ? p - pw : -1, y < ph - 1 ? p + pw : -1};

            for (int k = 0; k < 4; k++)
                if (nb[k] >= 0 && !outside[nb[k]] && !pad[nb[k]]) {
                    outside[nb[k]] = 1;
                    stack[sp++] = nb[k];
                }
        }
    }

    /* Components in raster order of their first pixel; OpenCV lists the
     * contours last-found first and argmax takes the first maximum, so
     * among equal areas the last-found component wins (>=). */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int is_outer = 0, sp = 0;

            if (!img[(size_t)y * w + x] || lab[(size_t)y * w + x])
                continue;
            ncomp++;
            lab[(size_t)y * w + x] = ncomp;
            stack[sp++] = y * w + x;
            while (sp > 0) {
                const int p = stack[--sp], px = p % w, py = p / w;

                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        const int qx = px + dx, qy = py + dy;

                        if (qx < 0 || qy < 0 || qx >= w || qy >= h) {
                            continue;
                        }
                        if (!img[(size_t)qy * w + qx]) {
                            if ((dx == 0) != (dy == 0) &&
                                outside[(size_t)(qy + 1) * pw + qx + 1])
                                is_outer = 1;
                            continue;
                        }
                        if (!lab[(size_t)qy * w + qx]) {
                            lab[(size_t)qy * w + qx] = ncomp;
                            stack[sp++] = qy * w + qx;
                        }
                    }
                if (px == 0 || py == 0 || px == w - 1 || py == h - 1)
                    is_outer = 1;
            }
            if (!is_outer)
                continue;
            cur.n = 0;
            if (fetch_outer(pad, pw, x + 1, y + 1, &cur) < 0)
                goto done;
            {
                const double a = contour_area(&cur);

                if (a >= best_area) {
                    struct pts t = best;

                    best_area = a;
                    best = cur;
                    cur = t;
                }
            }
        }
    memset(img, 0, (size_t)w * h);
    if (best.n > 0 && fill_poly4(img, w, h, &best) < 0)
        goto done;
    rc = 0;
done:
    free(pad);
    free(lab);
    free(stack);
    free(outside);
    free(cur.xy);
    free(best.xy);
    return rc;
}

/* ------------------------------------------------------------------------
 * approxPolyDP (approx.cpp), in double precision. */

int cv_approx_poly_dp(const double *src, int count0, double eps, int closed0,
                      double *dst)
{
    int init_iters = 3, i, j, pos = 0, wpos, count = count0, new_count = 0;
    int is_closed = closed0, le_eps = 0, top = 0;
    int rs_start = 0, rs_end = 0, sl_start = 0, sl_end = 0;
    int *stack;
    double sx = 0, sy = 0, ex = 0, ey = 0, px = 0, py = 0;

    if (count == 0)
        return 0;
    stack = malloc(sizeof(int) * 2 * (size_t)(count + 2));
    if (!stack)
        return 0;
#define READ_PT(X, Y, P)                                                       \
    do {                                                                       \
        X = src[2 * (P)];                                                      \
        Y = src[2 * (P) + 1];                                                  \
        if (++(P) >= count)                                                    \
            (P) = 0;                                                           \
    } while (0)
#define READ_DST(X, Y, P)                                                      \
    do {                                                                       \
        X = dst[2 * (P)];                                                      \
        Y = dst[2 * (P) + 1];                                                  \
        if (++(P) >= count)                                                    \
            (P) = 0;                                                           \
    } while (0)
#define WRITE_PT(X, Y)                                                         \
    do {                                                                       \
        dst[2 * new_count] = X;                                                \
        dst[2 * new_count + 1] = Y;                                            \
        new_count++;                                                           \
    } while (0)
#define PUSH(A, B)                                                             \
    do {                                                                       \
        stack[2 * top] = A;                                                    \
        stack[2 * top + 1] = B;                                                \
        top++;                                                                 \
    } while (0)

    eps *= eps;
    if (!is_closed) {
        rs_start = count;
        ex = src[0], ey = src[1];
        sx = src[2 * (count - 1)], sy = src[2 * (count - 1) + 1];
        if (sx != ex || sy != ey) {
            sl_start = 0;
            sl_end = count - 1;
            PUSH(sl_start, sl_end);
        }
        else {
            is_closed = 1;
            init_iters = 1;
        }
    }
    if (is_closed) {
        rs_start = 0;
        for (i = 0; i < init_iters; i++) {
            double max_dist = 0;

            pos = (pos + rs_start) % count;
            READ_PT(sx, sy, pos);
            for (j = 1; j < count; j++) {
                double dx, dy, dist;

                READ_PT(px, py, pos);
                dx = px - sx;
                dy = py - sy;
                dist = dx * dx + dy * dy;
                if (dist > max_dist) {
                    max_dist = dist;
                    rs_start = j;
                }
            }
            le_eps = max_dist <= eps;
        }
        if (!le_eps) {
            rs_end = sl_start = pos % count;
            sl_end = rs_start = (rs_start + sl_start) % count;
            PUSH(rs_start, rs_end);
            PUSH(sl_start, sl_end);
        }
        else
            WRITE_PT(sx, sy);
    }
    while (top > 0) {
        top--;
        sl_start = stack[2 * top];
        sl_end = stack[2 * top + 1];
        ex = src[2 * sl_end];
        ey = src[2 * sl_end + 1];
        pos = sl_start;
        READ_PT(sx, sy, pos);
        if (pos != sl_end) {
            double dx = ex - sx, dy = ey - sy, max_dist = 0;

            while (pos != sl_end) {
                double dist;

                READ_PT(px, py, pos);
                dist = fabs((py - sy) * dx - (px - sx) * dy);
                if (dist > max_dist) {
                    max_dist = dist;
                    rs_start = (pos + count - 1) % count;
                }
            }
            le_eps = max_dist * max_dist <= eps * (dx * dx + dy * dy);
        }
        else {
            le_eps = 1;
            sx = src[2 * sl_start];
            sy = src[2 * sl_start + 1];
        }
        if (le_eps)
            WRITE_PT(sx, sy);
        else {
            rs_end = sl_end;
            sl_end = rs_start;
            PUSH(rs_start, rs_end);
            PUSH(sl_start, sl_end);
        }
    }
    if (!is_closed)
        WRITE_PT(src[2 * (count - 1)], src[2 * (count - 1) + 1]);

    /* Remove extra points on [almost] straight lines. */
    is_closed = closed0;
    count = new_count;
    pos = is_closed ? count - 1 : 0;
    READ_DST(sx, sy, pos);
    wpos = pos;
    READ_DST(px, py, pos);
    for (i = !is_closed; i < count - !is_closed && new_count > 2; i++) {
        double dx, dy, dist, inner;

        READ_DST(ex, ey, pos);
        dx = ex - sx;
        dy = ey - sy;
        dist = fabs((px - sx) * dy - (py - sy) * dx);
        inner = (px - sx) * (ex - px) + (py - sy) * (ey - py);
        if (dist * dist <= 0.5 * eps * (dx * dx + dy * dy) && dx != 0 &&
            dy != 0 && inner >= 0) {
            new_count--;
            dst[2 * wpos] = sx = ex;
            dst[2 * wpos + 1] = sy = ey;
            if (++wpos >= count)
                wpos = 0;
            READ_DST(px, py, pos);
            i++;
            continue;
        }
        dst[2 * wpos] = sx = px;
        dst[2 * wpos + 1] = sy = py;
        if (++wpos >= count)
            wpos = 0;
        px = ex;
        py = ey;
    }
    if (!is_closed) {
        dst[2 * wpos] = px;
        dst[2 * wpos + 1] = py;
    }
    free(stack);
    return new_count;
#undef READ_PT
#undef READ_DST
#undef WRITE_PT
#undef PUSH
}
