/*
 * MODULE:     libdelineatecl tests
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    Run the detection of 512 x 512 RGB tiles (raw bytes) and
 *             print every detection with its mask over the widened box, for
 *             tests/detect_test.py and for feeding these detections to the
 *             Python reference (tests/reference_with_dumps.py).
 *
 * SPDX-License-Identifier: Unlicense
 *
 * Usage: tile_dump [-r] MODEL TILE.rgb...   (-r: masks before the 3 x 3
 * opening and closing; the device comes from $YOLOCL_DEVICE.)
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

int main(int argc, char **argv)
{
    delineatecl_options o;
    const logger lg = {0, NULL, NULL};
    char err[512];
    const char *models[1];
    net *n;
    uint8_t *rgb = malloc(512 * 512 * 3);
    int a = 1, morph = 1;

    if (argc > 1 && !strcmp(argv[1], "-r")) {
        morph = 0;
        a++;
    }
    if (argc < a + 2) {
        fprintf(stderr, "usage: tile_dump [-r] MODEL TILE.rgb...\n");
        return 2;
    }
    delineatecl_options_default(&o);
    models[0] = argv[a];
    o.models = models;
    o.nmodels = 1;
    n = net_load(&o, &lg, err, sizeof(err));
    if (!n) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    for (int t = a + 1; t < argc; t++) {
        FILE *f = fopen(argv[t], "rb");
        tile_dets d;

        if (!f || fread(rgb, 1, 512 * 512 * 3, f) != 512 * 512 * 3) {
            fprintf(stderr, "cannot read %s\n", argv[t]);
            return 1;
        }
        fclose(f);
        if (net_detect(n, rgb, &d, err, sizeof(err)) < 0) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        printf("%d\n", d.n);
        for (int i = 0; i < d.n; i++) {
            const float *b = d.box + 4 * i;
            int x0 = (int)b[0] - 4, y0 = (int)b[1] - 4;
            int x1 = (int)ceilf(b[2]) + 4, y1 = (int)ceilf(b[3]) + 4;
            uint8_t *m;

            x0 = x0 < 0 ? 0 : x0;
            y0 = y0 < 0 ? 0 : y0;
            x1 = x1 > 512 ? 512 : x1;
            y1 = y1 > 512 ? 512 : y1;
            m = malloc((size_t)(x1 - x0) * (y1 - y0));
            det_mask(&d, i, x0, y0, x1, y1, morph, m);
            printf("%.9g %.9g %.9g %.9g %.9g %d %d %d %d ", d.score[i], b[0],
                   b[1], b[2], b[3], x0, y0, x1, y1);
            for (int k = 0; k < (x1 - x0) * (y1 - y0); k++)
                putchar('0' + m[k]);
            putchar('\n');
            free(m);
        }
        tile_dets_free(&d);
    }
    net_free(n);
    free(rgb);
    return 0;
}
