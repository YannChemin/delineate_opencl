"""Check the C versions of the OpenCV routines (src/cvport.c) against cv2.

MODULE:     libdelineatecl tests
AUTHOR(S):  Yann Chemin
PURPOSE:    The reference's results depend on OpenCV's exact pixels (bicubic
            resize, contour filling) and vertices (approxPolyDP); compare
            the ports on random data.

SPDX-License-Identifier: Unlicense

Run with DELINEATECL_CVPORT_LIB pointing at a shared build of cvport.c:
gcc -O2 -shared -fPIC -o libcvport.so src/cvport.c -lm
"""

import ctypes
import os

import numpy as np
import pytest

cv2 = pytest.importorskip("cv2")
ndimage = pytest.importorskip("scipy.ndimage")

LIB = os.environ.get("DELINEATECL_CVPORT_LIB")
pytestmark = pytest.mark.skipif(not LIB, reason="DELINEATECL_CVPORT_LIB not set")

u8p = np.ctypeslib.ndpointer(np.uint8, flags="C_CONTIGUOUS")
f8p = np.ctypeslib.ndpointer(np.float64, flags="C_CONTIGUOUS")


@pytest.fixture(scope="module")
def lib():
    lib = ctypes.CDLL(LIB)
    lib.cv_resize_cubic_u8.argtypes = [u8p] + [ctypes.c_int] * 3 + [u8p] + [
        ctypes.c_int
    ] * 4
    lib.cv_erode_rect_u8.argtypes = [u8p] + [ctypes.c_int] * 3
    lib.cv_biggest_component.argtypes = [u8p, ctypes.c_int, ctypes.c_int]
    lib.cv_approx_poly_dp.argtypes = [
        f8p,
        ctypes.c_int,
        ctypes.c_double,
        ctypes.c_int,
        f8p,
    ]
    return lib


@pytest.mark.parametrize("scale", [1, 2, 4])
def test_resize_cubic(lib, scale):
    rng = np.random.default_rng(scale)
    for _ in range(5):
        s = 512 // scale
        img = rng.integers(0, 256, (s, s, 3), dtype=np.uint8)
        img = ndimage.uniform_filter(img, (3, 3, 1)) if rng.random() < 0.5 else img
        ref = cv2.resize(img, (512, 512), interpolation=cv2.INTER_CUBIC)
        out = np.zeros((512, 512, 3), np.uint8)
        lib.cv_resize_cubic_u8(img, s, s, s * 3, out, 512, 512, 512 * 3, 3)
        assert np.array_equal(out, ref)


def test_erode(lib):
    rng = np.random.default_rng(0)
    m = (rng.random((97, 113)) < 0.9).astype(np.uint8)
    ref = cv2.erode(m, np.ones((5, 5)))
    out = m.copy()
    lib.cv_erode_rect_u8(out, 113, 97, 5)
    assert np.array_equal(out, ref)


def biggest_ref(m):
    buff = m.copy()
    contours, _ = cv2.findContours(buff, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    contours = [c.squeeze(1) for c in contours]
    areas = np.array([cv2.contourArea(c) for c in contours])
    buff[:, :] = 0
    if len(areas) == 0:
        return buff
    c = contours[int(np.argmax(areas))]
    return cv2.fillPoly(buff, [c.astype("int32")], 1, cv2.LINE_4)


def test_biggest_component(lib):
    rng = np.random.default_rng(7)
    bad = 0
    for t in range(600):
        h, w = rng.integers(5, 90, 2)
        n = ndimage.gaussian_filter(rng.random((h, w)), rng.uniform(0.6, 5))
        m = (n > np.quantile(n, rng.uniform(0.3, 0.95))).astype(np.uint8)
        if t % 3 == 0:  # The masks the pipeline sees went through 3x3 morphology.
            k = np.ones((3, 3), np.uint8)
            m = cv2.morphologyEx(cv2.morphologyEx(m, cv2.MORPH_OPEN, k), cv2.MORPH_CLOSE, k)
        ref = biggest_ref(m)
        out = m.copy()
        lib.cv_biggest_component(out, int(w), int(h))
        bad += not np.array_equal(out, ref)
    assert bad == 0


@pytest.mark.parametrize("closed", [0, 1])
def test_approx_poly_dp(lib, closed):
    rng = np.random.default_rng(3 + closed)
    for _ in range(300):
        n = int(rng.integers(3, 200))
        t = np.sort(rng.random(n)) * 2 * np.pi
        r = 50 + rng.normal(0, 6, n).cumsum() * 0.3
        pts = np.stack([np.round(r * np.cos(t)), np.round(r * np.sin(t))], 1)
        eps = float(rng.uniform(0.5, 8))
        ref = cv2.approxPolyDP(pts.astype(np.float32).reshape(-1, 1, 2), eps, bool(closed))
        ref = ref.reshape(-1, 2).astype(np.float64)
        src = np.ascontiguousarray(pts, dtype=np.float64)
        out = np.zeros_like(src)
        k = lib.cv_approx_poly_dp(src, n, eps, closed, out)
        assert np.array_equal(out[:k], ref)
