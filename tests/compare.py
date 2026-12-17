"""Compare two delineations (GeoPackage layers of field polygons).

MODULE:     libdelineatecl tests
AUTHOR(S):  Yann Chemin
PURPOSE:    Match the fields of a delineation against a reference one and
            report how many have a counterpart, how well they overlap and
            how the total area compares.

SPDX-License-Identifier: Unlicense

Usage: compare.py REFERENCE.gpkg CANDIDATE.gpkg [layer]
"""

import sys

import numpy as np
from osgeo import ogr
from shapely import STRtree, from_wkb


def load(path, layer="fields"):
    ds = ogr.Open(path)
    lyr = ds.GetLayerByName(layer)
    geoms, bgs = [], []
    for f in lyr:
        g = f.GetGeometryRef()
        if g is None:
            continue
        geoms.append(from_wkb(bytes(g.ExportToWkb())))
        bgs.append(f.GetField("bg"))
    return geoms, np.array(bgs)


def match(ref, cand):
    """Best IoU of every reference field among the candidate fields."""
    tree = STRtree(cand)
    best = np.zeros(len(ref))
    for i, g in enumerate(ref):
        for j in tree.query(g):
            inter = g.intersection(cand[j]).area
            if inter > 0:
                iou = inter / g.union(cand[j]).area
                best[i] = max(best[i], iou)
    return best


def compare(ref_path, cand_path, layer="fields"):
    ref, _ = load(ref_path, layer)
    cand, _ = load(cand_path, layer)
    r2c, c2r = match(ref, cand), match(cand, ref)
    ra, ca = sum(g.area for g in ref), sum(g.area for g in cand)
    return {
        "n_ref": len(ref),
        "n_cand": len(cand),
        "ref_matched_0.9": float(np.mean(r2c > 0.9)),
        "cand_matched_0.9": float(np.mean(c2r > 0.9)),
        "ref_matched_0.5": float(np.mean(r2c > 0.5)),
        "median_iou": float(np.median(r2c)),
        "area_ratio": ca / ra,
    }


if __name__ == "__main__":
    r = compare(*sys.argv[1:])
    for k, v in r.items():
        print(f"{k:18s} {v:.4f}" if isinstance(v, float) else f"{k:18s} {v}")
