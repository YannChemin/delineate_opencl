"""Run the Python Delineate-Anything reference on detections made by
libdelineatecl, to check the port's post-processing in isolation.

MODULE:     libdelineatecl tests
AUTHOR(S):  Yann Chemin
PURPOSE:    YOLO.predict is replaced by tile_dump (libyolocl network and the
            C decoding, masks before the 3 x 3 morphology), so the reference
            composes, merges, polygonises and simplifies exactly the masks
            the port sees. The two outputs then differ only by the port's
            own post-processing.

SPDX-License-Identifier: Unlicense

Usage: reference_with_dumps.py TILE_DUMP MODEL.yolocl MODEL.pt OUTPUT.gpkg
       IMAGES_DIR [MASK.tif] [key=json overrides]
Needs the Delineate-Anything sources in ~/dev/Delineate-Anything (or
$DELINEATE_ANYTHING_PATH) and Ultralytics.
"""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import torch
import yaml

ROOT = Path(os.environ.get("DELINEATE_ANYTHING_PATH", Path.home() / "dev/Delineate-Anything"))
sys.path.insert(0, str(ROOT))
sys.path.insert(0, os.environ.get("ULTRALYTICS_PATH", str(Path.home() / "dev/ultralytics")))


class _Boxes:
    def __init__(self, xyxy):
        self.all = xyxy

    def __getitem__(self, j):
        b = _Boxes(self.all[j : j + 1])
        b.xyxy = b.all
        return b

    def cpu(self):
        return self


class _Masks:
    def __init__(self, data):
        self.data = data

    def __len__(self):
        return self.data.shape[0]


class _Result:
    def __init__(self, boxes, masks):
        self.boxes = _Boxes(boxes)
        self.masks = _Masks(masks) if len(boxes) else None

    def cpu(self):
        return self


def make_predict(dump, model):
    def predict(self, images, **kw):
        out = []
        with tempfile.TemporaryDirectory() as d:
            paths = []
            for k, im in enumerate(images):
                p = Path(d) / f"{k}.rgb"
                p.write_bytes(np.ascontiguousarray(im, dtype=np.uint8).tobytes())
                paths.append(str(p))
            lines = subprocess.run(
                [dump, "-r", model, *paths], check=True, capture_output=True, text=True
            ).stdout.split("\n")
        i = 0
        for _ in images:
            n = int(lines[i])
            i += 1
            boxes = np.zeros((n, 4), np.float32)
            masks = np.zeros((n, 512, 512), np.float32)
            for j in range(n):
                f = lines[i].split()
                i += 1
                boxes[j] = [float(v) for v in f[1:5]]
                x0, y0, x1, y1 = (int(v) for v in f[5:9])
                masks[j, y0:y1, x0:x1] = (
                    np.frombuffer(f[9].encode(), np.uint8).reshape(y1 - y0, x1 - x0)
                    - ord("0")
                )
            out.append(_Result(torch.from_numpy(boxes), torch.from_numpy(masks)))
        return out

    return predict


def main():
    dump, ycl, pt, out, images = sys.argv[1:6]
    rest = sys.argv[6:]
    mask = rest.pop(0) if rest and "=" not in rest[0] else None
    from ultralytics import YOLO

    from methods.main import inference

    YOLO.predict = make_predict(dump, ycl)
    cfg = yaml.safe_load((ROOT / "conf_sample.yaml").read_text())
    cfg["model"] = [pt]
    cfg["passes"][0]["model_args"][0]["name"] = pt
    for kv in rest:
        k, v = kv.split("=", 1)
        d = cfg
        ks = k.split(".")
        for p in ks[:-1]:
            d = d[int(p)] if p.isdigit() else d[p]
        d[ks[-1]] = json.loads(v)
    cfg["execution_args"] = {
        "src_folder": images,
        "temp_folder": str(Path(out).parent / "temp"),
        "output_path": out,
        "keep_temp": False,
        "mask_filepath": mask,
    }
    inference.execute([pt], cfg, False)


if __name__ == "__main__":
    main()
