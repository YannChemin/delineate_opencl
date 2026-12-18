"""Tests of the delineatecl Python module.

MODULE:     delineatecl (Python) tests
AUTHOR(S):  Yann Chemin
PURPOSE:    The ctypes layer against the library (structure layout, errors,
            model folders) and, when an OpenCL device and the small model are
            available, delineation of the selftest tile from its file and
            from a numpy array, callbacks, and two contexts in two threads.

SPDX-License-Identifier: Unlicense

Environment:
  DELINEATECL_LIBRARY       the library to test (e.g. build/libdelineatecl.so.0)
  DELINEATECL_SELFTEST_DIR  tile.tif and expected-*.gpkg (default
                            data/selftest of the source tree)
  DELINEATECL_MODEL_PATH    folder with DelineateAnything-S.yolocl
  YOLOCL_DEVICE             the OpenCL device
"""

import ctypes
import os
import threading
from pathlib import Path

import delineatecl
import numpy as np
import pytest
from delineatecl import _lib

HERE = Path(__file__).resolve().parent
SELFTEST = Path(
    os.environ.get("DELINEATECL_SELFTEST_DIR", HERE.parent.parent / "data/selftest")
)
TILE = SELFTEST / "tile.tif"


def _device_ok():
    try:
        with delineatecl.Context():
            return True
    except delineatecl.Error:
        return False


HAVE_MODEL = delineatecl.find_model("small") is not None
needs_run = pytest.mark.skipif(
    not (HAVE_MODEL and TILE.exists() and _device_ok()),
    reason="no OpenCL device, small model or selftest tile",
)


def test_version_and_abi():
    assert delineatecl.version().count(".") == 2
    assert delineatecl.abi_version() == delineatecl.ABI_VERSION


def test_options_layout():
    """Every numeric key set by the C library lands in the ctypes field."""
    cases = {
        "minimal_confidence": ("conf", 0.25),
        "iou": ("iou", 0.5),
        "max_det": ("max_det", 123),
        "super_resolution": ("super_resolution", 1),
        "nodata_band": ("nodata_band", 4),
        "region_width": ("region_width", 1024),
        "region_height": ("region_height", 2048),
        "threads": ("threads", 3),
        "max_tiles_inflight": ("max_tiles_inflight", 5),
        "tile_size": ("tile_size", 256),
        "tile_step": ("tile_step", 0.25),
        "pixel_area_threshold": ("pixel_area_threshold", 100),
        "remaining_area_threshold": ("remaining_area_threshold", 0.6),
        "compose_merge_iou": ("compose_merge_iou", 0.61),
        "merge_iou": ("merge_iou", 0.62),
        "merge_relative_area_threshold": ("merge_relative_area_threshold", 0.63),
        "merge_asymetric_pixel_area_threshold": (
            "merge_asymetric_pixel_area_threshold",
            33,
        ),
        "merge_asymetric_relative_area_threshold": (
            "merge_asymetric_relative_area_threshold",
            0.64,
        ),
        "merging_edge_width": ("merging_edge_width", 7),
        "merge_edge_iou": ("merge_edge_iou", 0.65),
        "merge_edge_pixels": ("merge_edge_pixels", 99),
        "range": ("mask_range", 12),
        "minimum_area_m2": ("minimum_area_m2", 11.0),
        "minimum_part_area_m2": ("minimum_part_area_m2", 12.0),
        "minimum_hole_area_m2": ("minimum_hole_area_m2", 13.0),
        "minimum_background_field_area_m2": ("minimum_background_field_area_m2", 14.0),
        "minimum_background_field_hole_area_m2": (
            "minimum_background_field_hole_area_m2",
            15.0,
        ),
        "minimum_middleground_field_area_m2": (
            "minimum_middleground_field_area_m2",
            16.0,
        ),
        "minimum_middleground_field_hole_area_m2": (
            "minimum_middleground_field_hole_area_m2",
            17.0,
        ),
        "epsilon_scale": ("epsilon_scale", 3.5),
    }
    o, _, _ = delineatecl.Options(**{k: v for k, (_, v) in cases.items()})._struct()
    for key, (field, value) in cases.items():
        assert getattr(o, field) == pytest.approx(value, rel=1e-6), key
    o, _, _ = delineatecl.Options(
        bands=[1, 2, 3],
        filter_classes=[4, 5],
        clip_classes=[],
        background_classes_from_mask=[7],
        pixel_offset=[3, 4],
        num_workers=[2, 3],
        raster_resolution=[100, 200],
        simplify=False,
        automatic_area_scale=False,
        treat_as_vrt=True,
        nodata_value=None,
        min=[1, 2, 3],
        max=[4, 5, 6],
        metamonitor=0,
        device="pocl",
    )._struct()
    assert list(o.bands) == [1, 2, 3]
    assert (o.nfilter_classes, list(o.filter_classes[:2])) == (2, [4, 5])
    assert o.nclip_classes == 0
    assert (o.nbackground_classes, o.background_classes[0]) == (1, 7)
    assert list(o.pixel_offset) == [3, 4]
    assert list(o.workers_grid) == [2, 3]
    assert list(o.simplify_resolution) == [100, 200]
    assert (o.simplify, o.automatic_area_scale, o.treat_as_vrt) == (0, 0, 1)
    assert o.has_nodata == 0 and o.has_minmax == 1
    assert list(o.max) == [4, 5, 6]
    assert o.metamonitor == 0 and o.device == b"pocl"


def test_defaults():
    o, _, _ = delineatecl.Options()._struct()
    assert o.metamonitor == 1 and o.simplify == 1
    assert o.layer_name == b"fields"
    assert ctypes.sizeof(o) == _lib.load().delineatecl_options_size()


def test_bad_settings():
    with pytest.raises(delineatecl.Error, match="unknown option"):
        delineatecl.Options(no_such_key=1)
    with pytest.raises(delineatecl.Error, match="bands"):
        delineatecl.Options(bands=[1, 2])


def test_model_dirs(monkeypatch):
    monkeypatch.setenv("DELINEATECL_MODEL_PATH", "/nonexistent/x")
    dirs = delineatecl.model_dirs()
    assert dirs[0] == "/nonexistent/x"
    assert dirs[1].endswith("/models/delineate")
    assert dirs[-1] == "/usr/share/delineatecl/models"
    assert delineatecl.find_model("no-such-model") is None


def test_errors_raise():
    with pytest.raises(delineatecl.Error):
        delineatecl.run([], "/nonexistent/out.gpkg", models=["small"])


def _tile():
    from osgeo import gdal

    gdal.UseExceptions()
    ds = gdal.Open(str(TILE))
    return ds.ReadAsArray(), ds.GetGeoTransform(), ds.GetProjection()


@needs_run
def test_run_and_fields(tmp_path):
    pytest.importorskip("osgeo.gdal")
    stages, logs = [], []
    with delineatecl.Context(
        models=["small"], verbose=1, log=lambda lvl, m: logs.append(m)
    ) as ctx:
        assert ctx.profile in ("cpu", "igpu", "dgpu", "egpu")
        s = ctx.run(
            TILE,
            tmp_path / "f.gpkg",
            progress=lambda st, f, d: stages.append((st, f)),
            metamonitor=0,
        )
        assert s["fields"] > 10 and s["simplified_fields"] > 10
        assert Path(s["output"]).exists() and Path(s["simplified"]).exists()
        assert s["tiles"] > 0 and s["seconds"]["total"] > 0
        assert stages and all(0 <= f <= 1 for _, f in stages)
        assert any("device" in m for m in logs)

        arr, gt, wkt = _tile()
        out = ctx.fields(arr, gt, wkt, simplify=False, metamonitor=0)
        assert len(out["geometry"]) == s["fields"]
        assert out["area"].sum() == pytest.approx(s["area_m2"], rel=1e-9)
        assert out["id"].dtype == np.int64 and out["bg"].dtype == bool
        assert all(g[0] == 1 and g[1] in (3, 6) for g in out["geometry"])
        assert out["simplified"] is False

        # A non-contiguous array is copied once: the same fields.
        out2 = ctx.fields(
            np.asfortranarray(arr), gt, wkt, simplify=False, metamonitor=0
        )
        assert len(out2["geometry"]) == len(out["geometry"])
        # Big-endian samples are converted to native order.
        out3 = ctx.fields(arr.astype(">u2"), gt, wkt, simplify=False, metamonitor=0)
        assert len(out3["geometry"]) > 0


@needs_run
def test_callback_error_propagates(tmp_path):
    def boom(stage, fraction, detail):
        raise ValueError("stop here")

    with pytest.raises(ValueError, match="stop here"):
        delineatecl.run(
            TILE, tmp_path / "f.gpkg", models=["small"], progress=boom, metamonitor=0
        )


@needs_run
def test_two_contexts_in_threads():
    arr, gt, wkt = _tile()
    results = [None, None]

    def work(k):
        with delineatecl.Context(models=["small"]) as ctx:
            results[k] = ctx.fields(arr, gt, wkt, simplify=False, metamonitor=0)

    th = [threading.Thread(target=work, args=(k,)) for k in range(2)]
    for t in th:
        t.start()
    for t in th:
        t.join()
    assert results[0] is not None and results[1] is not None
    assert len(results[0]["geometry"]) == len(results[1]["geometry"]) > 0
