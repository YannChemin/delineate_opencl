"""Compare the detections and masks of one tile with Ultralytics.

MODULE:     libdelineatecl tests
AUTHOR(S):  Yann Chemin
PURPOSE:    Feed the same 512 x 512 tiles to tile_dump (libyolocl on the
            OpenCL device plus the C decoding) and to Ultralytics' predict
            as the reference calls it, then match the detections and their
            masks after the 3 x 3 opening and closing.

SPDX-License-Identifier: Unlicense

Needs the Ultralytics sources and PyTorch, the .pt checkpoints and their
.yolocl conversions:
DELINEATECL_TILE_DUMP=build/tile_dump DELINEATECL_PT=~/models/delineate/DelineateAnything-S.pt
DELINEATECL_YOLOCL=.../DelineateAnything-S.yolocl pytest tests/detect_test.py
"""

import os
import subprocess
import sys
from pathlib import Path

import numpy as np
import pytest

DUMP = os.environ.get("DELINEATECL_TILE_DUMP")
PT = os.environ.get("DELINEATECL_PT")
YCL = os.environ.get("DELINEATECL_YOLOCL")
SAMPLE = Path.home() / "dev/Delineate-Anything/data/images/Sample/part_1.tif"
pytestmark = pytest.mark.skipif(
    not (DUMP and PT and YCL and SAMPLE.exists()), reason="test data not configured"
)


def tiles(n):
    """Tiles as the reference cuts them: 256-pixel windows of the sample
    (bands 3, 2, 1), bicubic to 512."""
    cv2 = pytest.importorskip("cv2")
    from osgeo import gdal

    ds = gdal.Open(str(SAMPLE))
    img = np.dstack([ds.GetRasterBand(b).ReadAsArray() for b in (3, 2, 1)])
    out = []
    for k in range(n):
        y, x = 128 * (2 + 3 * k % 8), 128 * (1 + 5 * k % 9)
        t = img[y : y + 256, x : x + 256]
        out.append(cv2.resize(t, (512, 512), interpolation=cv2.INTER_CUBIC))
    return out


def reference(model, tile):
    import torch
    import torch.nn.functional as F

    r = model.predict(
        [tile], conf=0.15, iou=0.7, max_det=300, retina_masks=True, verbose=False
    )[0]
    if r.masks is None:
        return np.zeros((0, 4)), np.zeros((0, 512, 512), np.uint8)
    with torch.no_grad():
        m = r.masks.data.float()[None]
        m = -F.max_pool2d(-m, 3, 1, 1)
        m = F.max_pool2d(m, 3, 1, 1)
        m = F.max_pool2d(m, 3, 1, 1)
        m = -F.max_pool2d(-m, 3, 1, 1)
    return r.boxes.xyxy.cpu().numpy(), m[0].cpu().numpy().astype(np.uint8)


def ours(tile, tmp):
    p = tmp / "t.rgb"
    p.write_bytes(np.ascontiguousarray(tile).tobytes())
    lines = subprocess.run(
        [DUMP, YCL, str(p)], check=True, capture_output=True, text=True
    ).stdout.split("\n")
    n = int(lines[0])
    boxes, masks = [], []
    for ln in lines[1 : n + 1]:
        f = ln.split()
        b = [float(v) for v in f[1:5]]
        x0, y0, x1, y1 = (int(v) for v in f[5:9])
        m = np.zeros((512, 512), np.uint8)
        m[y0:y1, x0:x1] = np.frombuffer(f[9].encode(), np.uint8).reshape(
            y1 - y0, x1 - x0
        ) - ord("0")
        boxes.append(b)
        masks.append(m)
    return np.array(boxes).reshape(-1, 4), np.array(masks).reshape(-1, 512, 512)


def test_detections(tmp_path):
    for p in (os.environ.get("ULTRALYTICS_PATH"), str(Path.home() / "dev/ultralytics")):
        if p and Path(p).exists():
            sys.path.insert(0, p)
    yolo = pytest.importorskip("ultralytics")
    model = yolo.YOLO(PT)
    stats = []
    for tile in tiles(6):
        rb, rm = reference(model, tile)
        ob, om = ours(tile, tmp_path)
        # Detections with a score near the threshold may come and go.
        assert abs(len(rb) - len(ob)) <= max(2, 0.05 * len(rb))
        if len(ob) == 0:
            continue
        flat_o = om.reshape(len(om), -1).astype(np.float32)
        area_o = flat_o.sum(1)
        for i in range(len(rb)):
            r = rm[i].reshape(-1).astype(np.float32)
            inter = flat_o @ r
            iou = inter / np.maximum(area_o + r.sum() - inter, 1)
            stats.append(iou.max())
    stats = np.array(stats)
    print(f"masks: {len(stats)}, median IoU {np.median(stats):.4f}, "
          f"above 0.95: {np.mean(stats > 0.95):.3f}")
    assert np.median(stats) > 0.99
    assert np.mean(stats > 0.95) > 0.9
