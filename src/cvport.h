/*
 * MODULE:     libdelineatecl
 * AUTHOR(S):  Yann Chemin
 * PURPOSE:    C versions of the OpenCV routines the Delineate-Anything
 *             reference relies on, bit-exact where its results depend on
 *             them: bicubic resize of 8-bit images, rectangular erosion,
 *             outer contour following with CHAIN_APPROX_SIMPLE,
 *             contourArea, fillPoly with LINE_4, and approxPolyDP.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DELINEATECL_CVPORT_H
#define DELINEATECL_CVPORT_H

#include <stdint.h>

/* cv::resize(INTER_CUBIC) of an interleaved 8-bit image with cn channels,
 * (sw, sh) -> (dw, dh). */
void cv_resize_cubic_u8(const uint8_t *src, int sw, int sh, int sstride,
                        uint8_t *dst, int dw, int dh, int dstride, int cn);

/* cv::resize(INTER_NEAREST_EXACT) of a single-channel 8-bit image. */
void cv_resize_nearest_exact_u8(const uint8_t *src, int sw, int sh, int sstride,
                                uint8_t *dst, int dw, int dh, int dstride);

/* cv::erode with a k x k rectangle and the default border (pixels outside
 * the image do not erode), in place on a 0/1 image. */
int cv_erode_rect_u8(uint8_t *img, int w, int h, int k);

/* PostprocWorker.get_biggest_component_raster: among the outer contours
 * (findContours RETR_EXTERNAL, CHAIN_APPROX_SIMPLE) of the 0/1 image, the
 * one with the largest contourArea (first of equals in OpenCV's order) is
 * filled with fillPoly(LINE_4) into img, which is cleared first. Returns
 * 0, or -1 when out of memory. */
int cv_biggest_component(uint8_t *img, int w, int h);

/* cv::approxPolyDP on double points (x y interleaved, n points); writes
 * at most n points to out and returns their count. */
int cv_approx_poly_dp(const double *pts, int n, double eps, int closed,
                      double *out);

#endif
