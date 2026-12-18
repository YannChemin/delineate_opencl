"""ctypes declarations of libdelineatecl.

MODULE:     delineatecl (Python)
AUTHOR(S):  Yann Chemin
PURPOSE:    Load libdelineatecl.so.0, check its binary interface, and declare
            the argument and return types of the C API and the layout of its
            structures (mirrors include/delineatecl.h).

SPDX-License-Identifier: Unlicense
"""

import ctypes
import ctypes.util
import os

#: The binary interface this module was written for (DELINEATECL_ABI_VERSION).
ABI_VERSION = 0
MAX_CLASSES = 256

c_char_pp = ctypes.POINTER(ctypes.c_char_p)

PROGRESS_FN = ctypes.CFUNCTYPE(
    None, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_double, ctypes.c_char_p
)
LOG_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p)


class Options(ctypes.Structure):
    """delineatecl_options, field by field."""

    _fields_ = [
        ("inputs", c_char_pp),
        ("ninputs", ctypes.c_int),
        ("treat_as_vrt", ctypes.c_int),
        ("mask", ctypes.c_char_p),
        ("output", ctypes.c_char_p),
        ("layer_name", ctypes.c_char_p),
        ("overwrite", ctypes.c_int),
        ("temp_dir", ctypes.c_char_p),
        ("keep_temp", ctypes.c_int),
        ("models", c_char_pp),
        ("nmodels", ctypes.c_int),
        ("conf", ctypes.c_float),
        ("iou", ctypes.c_float),
        ("max_det", ctypes.c_int),
        ("device", ctypes.c_char_p),
        ("profile", ctypes.c_char_p),
        ("verbose", ctypes.c_int),
        ("super_resolution", ctypes.c_int),
        ("bands", ctypes.c_int * 3),
        ("nodata_band", ctypes.c_int),
        ("has_nodata", ctypes.c_int),
        ("nodata_value", ctypes.c_double * 3),
        ("has_minmax", ctypes.c_int),
        ("min", ctypes.c_double * 3),
        ("max", ctypes.c_double * 3),
        ("region_width", ctypes.c_int),
        ("region_height", ctypes.c_int),
        ("pixel_offset", ctypes.c_int * 2),
        ("workers_grid", ctypes.c_int * 2),
        ("threads", ctypes.c_int),
        ("max_tiles_inflight", ctypes.c_int),
        ("tile_size", ctypes.c_int),
        ("tile_step", ctypes.c_double),
        ("pixel_area_threshold", ctypes.c_int),
        ("remaining_area_threshold", ctypes.c_double),
        ("compose_merge_iou", ctypes.c_double),
        ("merge_iou", ctypes.c_double),
        ("merge_relative_area_threshold", ctypes.c_double),
        ("merge_asymetric_pixel_area_threshold", ctypes.c_int),
        ("merge_asymetric_relative_area_threshold", ctypes.c_double),
        ("merging_edge_width", ctypes.c_int),
        ("merge_edge_iou", ctypes.c_double),
        ("merge_edge_pixels", ctypes.c_int),
        ("mask_range", ctypes.c_int),
        ("filter_classes", ctypes.c_int * MAX_CLASSES),
        ("nfilter_classes", ctypes.c_int),
        ("clip_classes", ctypes.c_int * MAX_CLASSES),
        ("nclip_classes", ctypes.c_int),
        ("background_classes", ctypes.c_int * MAX_CLASSES),
        ("nbackground_classes", ctypes.c_int),
        ("additional_source", ctypes.c_char_p),
        ("additional_layer", ctypes.c_char_p),
        ("automatic_area_scale", ctypes.c_int),
        ("minimum_area_m2", ctypes.c_double),
        ("minimum_part_area_m2", ctypes.c_double),
        ("minimum_hole_area_m2", ctypes.c_double),
        ("minimum_background_field_area_m2", ctypes.c_double),
        ("minimum_background_field_hole_area_m2", ctypes.c_double),
        ("minimum_middleground_field_area_m2", ctypes.c_double),
        ("minimum_middleground_field_hole_area_m2", ctypes.c_double),
        ("simplify", ctypes.c_int),
        ("epsilon_scale", ctypes.c_double),
        ("simplify_resolution", ctypes.c_int * 2),
        ("progress", PROGRESS_FN),
        ("progress_user", ctypes.c_void_p),
        ("log", LOG_FN),
        ("log_user", ctypes.c_void_p),
        ("metamonitor", ctypes.c_int),
    ]


class RunInfo(ctypes.Structure):
    """delineatecl_run_info."""

    _fields_ = [
        ("output", ctypes.c_char * 4096),
        ("simplified", ctypes.c_char * 4096),
        ("fields", ctypes.c_longlong),
        ("simplified_fields", ctypes.c_longlong),
        ("area_m2", ctypes.c_double),
        ("mean_area_m2", ctypes.c_double),
        ("tiles", ctypes.c_longlong),
        ("regions", ctypes.c_int),
        ("scale", ctypes.c_int),
        ("t_total", ctypes.c_double),
        ("t_normalisation", ctypes.c_double),
        ("t_tiles", ctypes.c_double),
        ("t_network", ctypes.c_double),
        ("t_wait_workers", ctypes.c_double),
        ("t_region", ctypes.c_double),
        ("t_polygonisation", ctypes.c_double),
        ("t_merge", ctypes.c_double),
        ("t_simplification", ctypes.c_double),
    ]


#: delineatecl_dtype codes of the numpy types the library reads.
DTYPES = {
    "uint8": 0,
    "uint16": 1,
    "int16": 2,
    "uint32": 3,
    "int32": 4,
    "float32": 5,
    "float64": 6,
}


class LibraryError(ImportError):
    """The library is missing or does not match this module."""


def _find():
    path = os.environ.get("DELINEATECL_LIBRARY")
    if path:
        return path
    return ctypes.util.find_library("delineatecl") or "libdelineatecl.so.0"


def _declare(lib):
    P, I, D, S = ctypes.c_void_p, ctypes.c_int, ctypes.c_double, ctypes.c_size_t
    LL, CP = ctypes.c_longlong, ctypes.c_char_p
    O = ctypes.POINTER(Options)
    sigs = {
        "delineatecl_version": (CP, []),
        "delineatecl_abi_version": (I, []),
        "delineatecl_options_size": (S, []),
        "delineatecl_options_default": (None, [O]),
        "delineatecl_options_set": (I, [O, CP, CP, CP, S]),
        "delineatecl_find_model": (P, [CP]),
        "delineatecl_model_dir": (I, [I, CP, S]),
        "delineatecl_list_devices_text": (P, []),
        "delineatecl_free": (None, [P]),
        "delineatecl_ctx_create": (P, [O, CP, S]),
        "delineatecl_ctx_destroy": (None, [P]),
        "delineatecl_ctx_device_name": (CP, [P]),
        "delineatecl_ctx_platform_name": (CP, [P]),
        "delineatecl_ctx_profile": (CP, [P]),
        "delineatecl_ctx_profile_reason": (CP, [P]),
        "delineatecl_ctx_num_models": (I, [P]),
        "delineatecl_ctx_model_path": (CP, [P, I]),
        "delineatecl_ctx_last_run": (ctypes.POINTER(RunInfo), [P]),
        "delineatecl_run_ctx": (I, [P, O, CP, S]),
        "delineatecl_run": (I, [O, CP, S]),
        "delineatecl_fields_from_array": (
            I,
            [P, P, I, I, I, I, ctypes.POINTER(D), CP, O, ctypes.POINTER(P), CP, S],
        ),
        "delineatecl_result_count": (LL, [P]),
        "delineatecl_result_polygon_wkb": (
            ctypes.POINTER(ctypes.c_ubyte),
            [P, LL, ctypes.POINTER(S)],
        ),
        "delineatecl_result_id": (LL, [P, LL]),
        "delineatecl_result_bg": (I, [P, LL]),
        "delineatecl_result_area": (D, [P, LL]),
        "delineatecl_result_simplified": (I, [P]),
        "delineatecl_result_free": (None, [P]),
        "delineatecl_simplify": (
            I,
            [CP, CP, CP, I, D, ctypes.POINTER(I), I, I, CP, S],
        ),
    }
    for name, (res, args) in sigs.items():
        try:
            fn = getattr(lib, name)
        except AttributeError as e:
            raise LibraryError(
                f"libdelineatecl lacks {name}: too old for this module"
            ) from e
        fn.restype = res
        fn.argtypes = args


def load():
    """Load and check the library; raise LibraryError on a mismatch."""
    path = _find()
    try:
        lib = ctypes.CDLL(path)
    except OSError as e:
        raise LibraryError(
            f"cannot load libdelineatecl ({e}): install libdelineatecl0, or set "
            "DELINEATECL_LIBRARY to the library file"
        ) from e
    try:
        abi = lib.delineatecl_abi_version
    except AttributeError as e:
        raise LibraryError(f"{path} has no delineatecl_abi_version: too old") from e
    abi.restype = ctypes.c_int
    if abi() != ABI_VERSION:
        raise LibraryError(
            f"libdelineatecl ABI {abi()} does not match this module (ABI {ABI_VERSION}); "
            "install matching versions of libdelineatecl0 and "
            "python3-delineatecl"
        )
    _declare(lib)
    size = lib.delineatecl_options_size()
    if size != ctypes.sizeof(Options):
        raise LibraryError(
            f"delineatecl_options is {size} bytes in the library and {ctypes.sizeof(Options)} here"
        )
    return lib
