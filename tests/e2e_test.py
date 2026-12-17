"""End-to-end tests of the delineatecl command.

MODULE:     libdelineatecl tests
AUTHOR(S):  Yann Chemin
PURPOSE:    Run delineatecl on the Delineate-Anything sample (three 10 m
            RGB rasters and a land-cover mask) and check the GeoPackages it
            writes: schema, metadata, valid geometries, unique ids, area
            filters, the simplified copy, and optionally the agreement with
            an output of the Python reference.

SPDX-License-Identifier: Unlicense

Environment:
  DELINEATECL_BIN         the command (default build/delineatecl)
  DELINEATECL_MODEL_PATH  directory with DelineateAnything-S.yolocl
  DELINEATE_ANYTHING_PATH reference sources with data/ (default
                          ~/dev/Delineate-Anything)
  DELINEATECL_REFERENCE   optional: the reference's Sample.gpkg made with
                          the small model, for the agreement test
  YOLOCL_DEVICE           the OpenCL device
"""

import os
import subprocess
from pathlib import Path

import pytest

ogr = pytest.importorskip("osgeo.ogr")
ogr.UseExceptions()

HERE = Path(__file__).resolve().parent
BIN = Path(os.environ.get("DELINEATECL_BIN", HERE.parent / "build/delineatecl"))
DA = Path(
    os.environ.get("DELINEATE_ANYTHING_PATH", Path.home() / "dev/Delineate-Anything")
)
IMAGES = DA / "data/images/Sample"
MASK = DA / "data/masks/Sample.tif"
MODEL_DIR = os.environ.get("DELINEATECL_MODEL_PATH")

needs_binary = pytest.mark.skipif(not BIN.exists(), reason="delineatecl not built")
needs_data = pytest.mark.skipif(
    not (
        BIN.exists()
        and IMAGES.is_dir()
        and MASK.exists()
        and MODEL_DIR
        and (Path(MODEL_DIR) / "DelineateAnything-S.yolocl").exists()
    ),
    reason="sample data or small model not available",
)


def run(*args, check=True):
    return subprocess.run(
        [str(BIN), *map(str, args)], capture_output=True, text=True, check=check
    )


def features(path, layer="fields"):
    ds = ogr.Open(str(path))
    lyr = ds.GetLayerByName(layer)
    out = []
    for f in lyr:
        out.append(
            {
                "id": f.GetField("id"),
                "bg": f.GetField("bg"),
                "area": f.GetField("area"),
                "geom": f.GetGeometryRef().Clone(),
            }
        )
    return ds, lyr, out


@needs_binary
def test_list_options():
    r = run("--list-options")
    for key in ("minimal_confidence", "merge_iou", "filter_classes", "epsilon_scale"):
        assert key in r.stdout


@needs_binary
def test_unknown_option_fails(tmp_path):
    r = run("-O", "no_such_key=1", "-o", tmp_path / "x.gpkg", tmp_path, check=False)
    assert r.returncode != 0
    assert "no_such_key" in r.stderr


@needs_binary
def test_missing_input_fails(tmp_path):
    r = run("-o", tmp_path / "x.gpkg", tmp_path / "missing.tif", check=False)
    assert r.returncode != 0


@pytest.fixture(scope="module")
def sample(tmp_path_factory):
    out = tmp_path_factory.mktemp("e2e") / "Sample.gpkg"
    run("-q", "-m", "small", "--mask", MASK, "-o", out, IMAGES)
    return out


@needs_data
def test_schema_and_metadata(sample):
    ds, lyr, feats = features(sample)
    names = [lyr.GetLayerDefn().GetFieldDefn(i).GetName() for i in range(3)]
    assert names == ["id", "bg", "area"]
    md = ds.GetMetadata()
    # 10 m pixels at super-resolution 2.
    assert float(md["VERTEX_STEP_X"]) == pytest.approx(5.0)
    assert float(md["VERTEX_STEP_Y"]) == pytest.approx(-5.0)
    assert lyr.GetSpatialRef().GetAuthorityCode(None) == "32636"
    # The reference finds 423 fields here with PyTorch on the CPU.
    assert 380 <= len(feats) <= 470


@needs_data
def test_fields(sample):
    _, _, feats = features(sample)
    ids = [f["id"] for f in feats]
    assert len(set(ids)) == len(ids), "field ids must be unique"
    for f in feats:
        assert f["geom"].IsValid()
        assert f["geom"].GetGeometryName() == "POLYGON"
        # minimum_area_m2 2500 with the automatic area scale of 1 at 10 m.
        assert f["area"] >= 2500 * 0.999
        assert f["bg"] in (0, 1)


@needs_data
def test_simplified(sample):
    simp = sample.with_suffix(".simp.gpkg")
    ds, lyr, feats = features(simp)
    _, _, orig = features(sample)
    assert float(ds.GetMetadata()["SIMPLIFICATION_EPSILON"]) > 0
    ids = [f["id"] for f in feats]
    assert len(set(ids)) == len(ids), "the dissolve leaves one feature per id"
    assert len(feats) <= len(orig)
    a0 = sum(f["geom"].GetArea() for f in orig)
    a1 = sum(f["geom"].GetArea() for f in feats)
    assert a1 == pytest.approx(a0, rel=0.02)
    v0 = sum(f["geom"].GetGeometryRef(0).GetPointCount() for f in orig)
    v1 = sum(
        g.GetGeometryRef(0).GetPointCount()
        for f in feats
        for g in [f["geom"].GetGeometryRef(i) for i in range(f["geom"].GetGeometryCount())]
    )
    assert v1 < 0.5 * v0


@needs_data
def test_existing_output_needs_overwrite(sample):
    r = run("-q", "-m", "small", "-o", sample, IMAGES, check=False)
    assert r.returncode != 0
    assert "overwrite" in r.stderr


@needs_data
@pytest.mark.skipif(
    not os.environ.get("DELINEATECL_REFERENCE"), reason="no reference output given"
)
def test_agrees_with_reference(sample):
    import sys

    sys.path.insert(0, str(HERE))
    from compare import compare

    r = compare(os.environ["DELINEATECL_REFERENCE"], str(sample))
    # The network runs in FP32 on another device than PyTorch: a few
    # detections near the confidence threshold differ, nothing else.
    assert r["median_iou"] > 0.995
    assert r["ref_matched_0.9"] > 0.93
    assert r["area_ratio"] == pytest.approx(1, abs=0.01)
