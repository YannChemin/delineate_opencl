"""Agricultural field delineation with Delineate-Anything on OpenCL.

MODULE:     delineatecl (Python)
AUTHOR(S):  Yann Chemin
PURPOSE:    Python interface to libdelineatecl through ctypes: delineate
            fields in raster files or in numpy arrays on any OpenCL device,
            with no PyTorch and no Ultralytics.

SPDX-License-Identifier: Unlicense

Example::

    import delineatecl

    summary = delineatecl.run(["scene.tif"], "fields.gpkg", models=["small"])
    print(summary["fields"], "fields")

    # From memory: a (bands, rows, cols) array, its geotransform and CRS.
    out = delineatecl.fields(array, geotransform, "EPSG:32636", models=["small"])
    # out["geometry"] holds WKB; with geopandas:
    # gpd.GeoDataFrame(out, geometry=gpd.GeoSeries.from_wkb(out["geometry"]),
    #                  crs=out["crs"])

Every setting of the reference configuration can be given by its key
(``merge_iou=0.75``, ``filter_classes=[1, 10]``); ``delineatecl
--list-options`` lists them. C errors raise :class:`Error` with the library's
message. A :class:`Context` keeps the device and the models across calls.
"""

import ctypes
import os

import numpy as np

from . import _lib
from ._lib import ABI_VERSION, LibraryError

__all__ = [
    "ABI_VERSION",
    "Context",
    "Error",
    "LibraryError",
    "Options",
    "abi_version",
    "fields",
    "find_model",
    "list_devices",
    "model_dirs",
    "run",
    "simplify",
    "version",
]

_LIB = _lib.load()
_ERRLEN = 2048


class Error(RuntimeError):
    """A failure reported by libdelineatecl, with its message."""


def _b(s):
    if s is None:
        return None
    return os.fsencode(s) if not isinstance(s, bytes) else s


def _s(b):
    return b.decode("utf-8", "replace") if b is not None else None


def _errbuf():
    return ctypes.create_string_buffer(_ERRLEN)


def version():
    """Version of the library.

    :return: e.g. ``"0.2.0"``
    """
    return _s(_LIB.delineatecl_version())


def abi_version():
    """Binary interface version of the library.

    :return: the library's DELINEATECL_ABI_VERSION
    """
    return _LIB.delineatecl_abi_version()


def find_model(name):
    """Path of a model by name (``small``, ``large``, ``large_v2``) or file.

    :param name: model name or ``.yolocl`` path
    :return: the file found, or None
    """
    p = _LIB.delineatecl_find_model(_b(name))
    if not p:
        return None
    try:
        return _s(ctypes.string_at(p))
    finally:
        _LIB.delineatecl_free(p)


def model_dirs():
    """The model folders, in search order.

    :return: list of folder paths
    """
    out, buf, i = [], ctypes.create_string_buffer(4096), 0
    while _LIB.delineatecl_model_dir(i, buf, len(buf)) == 0:
        out.append(_s(buf.value))
        i += 1
    return out


def list_devices():
    """The OpenCL platforms and devices with their detected profile.

    :return: the listing as text
    """
    p = _LIB.delineatecl_list_devices_text()
    if not p:
        raise Error("cannot list the OpenCL devices")
    try:
        return _s(ctypes.string_at(p))
    finally:
        _LIB.delineatecl_free(p)


# Settings that are fields of the options structure rather than keys of
# delineatecl_options_set.
_STRINGS = (
    "mask",
    "layer_name",
    "temp_dir",
    "device",
    "profile",
    "additional_source",
    "additional_layer",
)
_FLAGS = ("overwrite", "keep_temp", "verbose", "metamonitor")
_ALIASES = {"conf": "minimal_confidence"}


def _text(v):
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, (list, tuple, np.ndarray)):
        return " ".join(repr(float(x)) if isinstance(x, float) else str(x) for x in v)
    return repr(v) if isinstance(v, float) else str(v)


def _callbacks(opts):
    """Wrap Python callables as C callbacks; errors are kept for later."""
    errors = []

    def guard(fn):
        def call(*args):
            if errors:
                return
            try:
                fn(*args)
            except BaseException as e:  # noqa: BLE001 - re-raised after the call.
                errors.append(e)

        return call

    progress = log = None
    if opts.get("progress"):
        user = opts["progress"]
        progress = _lib.PROGRESS_FN(guard(lambda _u, st, f, d: user(_s(st), f, _s(d))))
    if opts.get("log"):
        user_log = opts["log"]
        log = _lib.LOG_FN(guard(lambda _u, lvl, m: user_log(lvl, _s(m))))
    return progress, log, errors


class Options:
    """Settings of a delineation.

    Keyword settings are the reference configuration's keys (any key of
    ``delineatecl --list-options``) plus ``models`` (names or ``.yolocl``
    files), ``device``, ``profile`` (auto, cpu, igpu, dgpu, egpu), ``conf``,
    ``mask`` (land-cover raster), ``layer_name``, ``overwrite``,
    ``temp_dir``, ``keep_temp``, ``verbose``, ``metamonitor``,
    ``additional_source``, ``additional_layer``, ``progress`` (a callable
    ``progress(stage, fraction, detail)``) and ``log`` (a callable
    ``log(level, message)``).

    :raises Error: for an unknown key or a bad value
    """

    def __init__(self, **settings):
        self.settings = dict(settings)
        self._struct()  # Fails now on a bad setting.

    def updated(self, **more):
        """A copy with more settings.

        :return: a new :class:`Options`
        """
        s = dict(self.settings)
        s.update(more)
        return Options(**s)

    def _struct(self, inputs=(), output=None):
        """Build delineatecl_options; returns it and the objects to keep alive."""
        o = _lib.Options()
        _LIB.delineatecl_options_default(ctypes.byref(o))
        keep = []
        err = _errbuf()
        for key, value in self.settings.items():
            key = _ALIASES.get(key, key)
            if key in ("progress", "log"):
                continue
            if key == "models":
                names = [value] if isinstance(value, (str, os.PathLike)) else value
                arr = (ctypes.c_char_p * max(len(names), 1))(*[_b(n) for n in names])
                keep.append(arr)
                o.models = ctypes.cast(arr, _lib.c_char_pp)
                o.nmodels = len(names)
            elif key in _STRINGS:
                b = _b(os.fspath(value)) if value is not None else None
                keep.append(b)
                setattr(o, key, b)
            elif key in _FLAGS:
                setattr(o, key, int(value))
            elif (
                _LIB.delineatecl_options_set(
                    ctypes.byref(o), _b(key), _b(_text(value)), err, len(err)
                )
                < 0
            ):
                raise Error(_s(err.value))
        if inputs:
            arr = (ctypes.c_char_p * len(inputs))(*[_b(p) for p in inputs])
            keep.append(arr)
            o.inputs = ctypes.cast(arr, _lib.c_char_pp)
            o.ninputs = len(inputs)
        if output is not None:
            b = _b(os.fspath(output))
            keep.append(b)
            o.output = b
        progress, log, errors = _callbacks(self.settings)
        if progress:
            o.progress = progress
            keep.append(progress)
        if log:
            o.log = log
            keep.append(log)
        return o, keep, errors


def _expand(inputs):
    """Files as given; directories become their sorted .tif/.tiff files."""
    if isinstance(inputs, (str, bytes, os.PathLike)):
        inputs = [inputs]
    out = []
    for p in inputs:
        p = os.fspath(p)
        if os.path.isdir(p):
            found = sorted(
                os.path.join(p, f)
                for f in os.listdir(p)
                if f.lower().endswith((".tif", ".tiff"))
            )
            if not found:
                raise Error(f"no .tif file in {p}")
            out.extend(found)
        else:
            out.append(p)
    return out


def _summary(info):
    i = info.contents
    return {
        "output": _s(i.output) or None,
        "simplified": _s(i.simplified) or None,
        "fields": i.fields,
        "simplified_fields": i.simplified_fields if i.simplified else 0,
        "area_m2": i.area_m2,
        "mean_area_m2": i.mean_area_m2,
        "tiles": i.tiles,
        "regions": i.regions,
        "scale": i.scale,
        "seconds": {
            "total": i.t_total,
            "normalisation": i.t_normalisation,
            "tiles": i.t_tiles,
            "network": i.t_network,
            "waiting_workers": i.t_wait_workers,
            "regions": i.t_region,
            "polygonisation": i.t_polygonisation,
            "merge": i.t_merge,
            "simplification": i.t_simplification,
        },
    }


def _geotransform(gt):
    if hasattr(gt, "to_gdal"):  # affine.Affine (rasterio).
        gt = gt.to_gdal()
    gt = [float(v) for v in gt]
    if len(gt) != 6:
        raise Error("the geotransform needs six numbers (GDAL order)")
    return (ctypes.c_double * 6)(*gt)


def _crs_text(crs):
    if hasattr(crs, "to_wkt"):  # pyproj.CRS, rasterio.crs.CRS.
        return crs.to_wkt()
    if hasattr(crs, "ExportToWkt"):  # osr.SpatialReference.
        return crs.ExportToWkt()
    if isinstance(crs, int):
        return f"EPSG:{crs}"
    return str(crs)


class Context:
    """An OpenCL device and loaded models, kept across calls.

    :param device: device name substring or ``"P:D"`` (default: the first GPU)
    :param profile: auto, cpu, igpu, dgpu or egpu
    :param models: models to load now (default: loaded by the first call)
    :param verbose: 0 quiet, 1 messages, 2 timing
    :param log: callable ``log(level, message)`` receiving the messages
        instead of stderr
    :raises Error: when the device or a model cannot be opened

    One context runs one call at a time; use one per thread.
    """

    def __init__(self, device=None, profile=None, models=None, verbose=0, log=None):
        settings = {"verbose": verbose}
        if device is not None:
            settings["device"] = device
        if profile is not None:
            settings["profile"] = profile
        if models is not None:
            settings["models"] = models
        if log is not None:
            settings["log"] = log
        self._models = models
        o, keep, errors = Options(**settings)._struct()
        err = _errbuf()
        self._ptr = _LIB.delineatecl_ctx_create(ctypes.byref(o), err, len(err))
        # The log callback lives as long as the context.
        self._keep = keep
        if not self._ptr:
            raise Error(_s(err.value))
        if errors:
            raise errors[0]

    def close(self):
        """Release the device and the models."""
        if getattr(self, "_ptr", None):
            _LIB.delineatecl_ctx_destroy(self._ptr)
            self._ptr = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()

    def _check(self):
        if not self._ptr:
            raise Error("the context is closed")

    @property
    def device(self):
        """OpenCL device name."""
        self._check()
        return _s(_LIB.delineatecl_ctx_device_name(self._ptr))

    @property
    def platform(self):
        """OpenCL platform name."""
        self._check()
        return _s(_LIB.delineatecl_ctx_platform_name(self._ptr))

    @property
    def profile(self):
        """Device profile in use (cpu, igpu, dgpu, egpu)."""
        self._check()
        return _s(_LIB.delineatecl_ctx_profile(self._ptr))

    @property
    def profile_reason(self):
        """Why that profile was chosen."""
        self._check()
        return _s(_LIB.delineatecl_ctx_profile_reason(self._ptr))

    @property
    def model_paths(self):
        """Files of the models loaded now."""
        self._check()
        n = _LIB.delineatecl_ctx_num_models(self._ptr)
        return [_s(_LIB.delineatecl_ctx_model_path(self._ptr, i)) for i in range(n)]

    def _options(self, opts):
        if "models" not in opts:
            opts = dict(opts, models=self._models or ["large_v2"])
        return opts.pop("options", None) or Options(), opts

    def run(self, inputs, output, **opts):
        """Delineate raster files into a GeoPackage.

        :param inputs: a raster, a directory of .tif files, or a list of them
        :param output: output GeoPackage (the simplified copy goes to
            ``<output stem>.simp.gpkg``)
        :param opts: settings (see :class:`Options`); ``options=`` takes an
            :class:`Options` to start from
        :return: summary dict: output paths, field counts, areas, tiles,
            timings, device
        :raises Error: on failure
        """
        self._check()
        base, opts = self._options(dict(opts))
        o, keep, errors = base.updated(**opts)._struct(_expand(inputs), output)
        err = _errbuf()
        rc = _LIB.delineatecl_run_ctx(self._ptr, ctypes.byref(o), err, len(err))
        if errors:
            raise errors[0]
        if rc < 0:
            raise Error(_s(err.value))
        del keep
        out = _summary(_LIB.delineatecl_ctx_last_run(self._ptr))
        out["device"] = {
            "name": self.device,
            "platform": self.platform,
            "profile": self.profile,
            "profile_reason": self.profile_reason,
        }
        out["models"] = self.model_paths
        return out

    def fields(self, array, geotransform, crs, **opts):
        """Delineate an image held in memory.

        :param array: numpy array of shape (bands, rows, cols), or (rows,
            cols) for one band; uint8, uint16, int16, uint32, int32, float32
            or float64. A C-contiguous array in native byte order is read in
            place; others are copied once.
        :param geotransform: GDAL geotransform (six numbers) or an
            affine.Affine
        :param crs: WKT, PROJ string, ``"EPSG:n"``, an EPSG code, or a
            pyproj / rasterio / osr CRS object
        :param opts: settings (see :class:`Options`); with ``simplify=True``
            (the default) the simplified fields are returned
        :return: dict of numpy arrays ``geometry`` (WKB bytes, object
            array), ``id`` (int64), ``bg`` (bool), ``area`` (float64, m2),
            plus ``simplified`` (bool), ``crs`` (WKT text as given) and
            ``summary``
        :raises Error: on failure
        """
        self._check()
        a = np.asarray(array)
        if a.ndim == 2:
            a = a[np.newaxis]
            opts.setdefault("bands", [1, 1, 1])
        if a.ndim != 3:
            raise Error("expected an array of shape (bands, rows, cols)")
        name = a.dtype.newbyteorder("=").name
        if name not in _lib.DTYPES:
            raise Error(f"unsupported data type {a.dtype}")
        a = np.ascontiguousarray(a, dtype=a.dtype.newbyteorder("="))
        crs_text = _crs_text(crs)
        base, opts = self._options(dict(opts))
        o, keep, errors = base.updated(**opts)._struct()
        res = ctypes.c_void_p()
        err = _errbuf()
        rc = _LIB.delineatecl_fields_from_array(
            self._ptr,
            a.ctypes.data_as(ctypes.c_void_p),
            a.shape[0],
            a.shape[1],
            a.shape[2],
            _lib.DTYPES[name],
            _geotransform(geotransform),
            _b(crs_text),
            ctypes.byref(o),
            ctypes.byref(res),
            err,
            len(err),
        )
        if errors:
            if res:
                _LIB.delineatecl_result_free(res)
            raise errors[0]
        if rc < 0:
            raise Error(_s(err.value))
        del keep
        try:
            n = _LIB.delineatecl_result_count(res)
            geom = np.empty(n, dtype=object)
            ids = np.empty(n, dtype=np.int64)
            bg = np.empty(n, dtype=bool)
            area = np.empty(n, dtype=np.float64)
            size = ctypes.c_size_t()
            for i in range(n):
                p = _LIB.delineatecl_result_polygon_wkb(res, i, ctypes.byref(size))
                geom[i] = ctypes.string_at(p, size.value) if p else b""
                ids[i] = _LIB.delineatecl_result_id(res, i)
                bg[i] = bool(_LIB.delineatecl_result_bg(res, i))
                area[i] = _LIB.delineatecl_result_area(res, i)
            simplified = bool(_LIB.delineatecl_result_simplified(res))
        finally:
            _LIB.delineatecl_result_free(res)
        return {
            "geometry": geom,
            "id": ids,
            "bg": bg,
            "area": area,
            "simplified": simplified,
            "crs": crs_text,
            "summary": _summary(_LIB.delineatecl_ctx_last_run(self._ptr)),
        }


def _context_for(opts):
    """A one-shot context from the device settings of opts."""
    return Context(
        device=opts.pop("device", None),
        profile=opts.pop("profile", None),
        verbose=opts.get("verbose", 0),
        log=opts.get("log"),
    )


def run(inputs, output, **opts):
    """Delineate raster files into a GeoPackage on a one-shot context.

    See :meth:`Context.run`; ``device`` and ``profile`` select the device.
    """
    with _context_for(opts) as ctx:
        return ctx.run(inputs, output, **opts)


def fields(array, geotransform, crs, **opts):
    """Delineate a numpy array on a one-shot context.

    See :meth:`Context.fields`; ``device`` and ``profile`` select the device.
    """
    with _context_for(opts) as ctx:
        return ctx.fields(array, geotransform, crs, **opts)


def simplify(
    src, dst, scale=2, epsilon_scale=2.0, layer="fields", threads=0, verbose=0
):
    """Simplify an existing delineation GeoPackage (the reference's simplify.py).

    :param src: delineation GeoPackage
    :param dst: simplified GeoPackage to write
    :param scale: super-resolution the delineation was made with (1 or 2)
    :param epsilon_scale: simplification tolerance scale
    :param layer: layer name
    :param threads: worker threads (0: all CPUs)
    :param verbose: messages on stderr
    :raises Error: on failure
    """
    err = _errbuf()
    res = (ctypes.c_int * 2)(0, 0)
    rc = _LIB.delineatecl_simplify(
        _b(os.fspath(src)),
        _b(os.fspath(dst)),
        _b(layer),
        int(scale),
        float(epsilon_scale),
        res,
        int(threads),
        int(verbose),
        err,
        len(err),
    )
    if rc < 0:
        raise Error(_s(err.value))
