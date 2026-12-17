# delineatecl

Agricultural field delineation with the
[Delineate-Anything](https://github.com/Lavreniuk/Delineate-Anything) models on
any OpenCL device: integrated, discrete or external GPUs, and CPUs through PoCL.

`libdelineatecl` is a C port of the reference pipeline. The YOLO11-seg network
runs through [libyolocl](../yolo_opencl), and everything around it is ported
from the Python code: mosaic and normalisation, tiling and resampling, mask
decoding, field composition and merging across tiles, land-cover clipping and
filtering, the opening of the id raster, background classes, polygonisation,
merging of fields cut by regions, and topology-preserving simplification.
`delineatecl` is its command-line tool.

## Build

Needs CMake, GDAL, OpenMP and `libyolocl-dev` (0.1.0 or later).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build      # or: dpkg-buildpackage -us -uc -b
```

## Models

```sh
delineatecl-fetch                       # small, large and large_v2
delineatecl-fetch --from ~/models/delineate large_v2   # local .pt files
```

`delineatecl-fetch` downloads the checkpoints from Hugging Face
(`MykolaL/DelineateAnything`) and converts them with `yolocl-export` (PyTorch and
the Ultralytics sources needed) into `~/.local/share/delineatecl/models`.
`delineatecl -m NAME` searches `$DELINEATECL_MODEL_PATH`, then that directory,
then `/usr/share/delineatecl/models`.

## Use

```sh
delineatecl -v --mask lclu.tif -o fields.gpkg scenes/
delineatecl -m small -d PoCL -o fields.gpkg a.tif b.tif
delineatecl -O merge_iou=0.75 -O filter_classes=1,10 -o f.gpkg scene.tif
delineatecl --list-options      # every setting of the reference configuration
delineatecl --list-devices      # devices and their detected profile
```

The output has a layer `fields` (`id`, `bg`, `area` in square metres) and a
simplified copy `fields.simp.gpkg`. See `man delineatecl` for all options.

### Device profiles

`-p auto|cpu|igpu|dgpu|egpu` (default `auto`) selects libyolocl's kernels and
buffer strategy for the device: mapped transfers on unified memory, copies on a
discrete card, CPU kernels for PoCL. `-v` prints the profile chosen and why. A
forced profile that the device cannot run is an error.

### Profiling and progress

`-vv` or `DELINEATECL_PROFILE=1` prints the time of each stage and libyolocl's
per-kernel time, GB/s and GFLOP/s. Progress goes to a
[MetaMonitor](https://github.com/YannChemin/MetaMonitor) slot
(`delineatecl-<pid>`); `DELINEATECL_NO_METAMONITOR=1` turns it off.

## Agreement with the reference

On the reference's sample (three 10 m RGB rasters, 1572 x 1540, and its
land-cover mask):

| Check | Result |
|---|---|
| Reference fed with this port's detections (`tests/reference_with_dumps.py`) | region raster bit-identical; all 425 fields and 419 simplified fields identical in geometry, vertices, ids and areas |
| Masks per tile vs Ultralytics (`tests/detect_test.py`) | median IoU 1.0, all above 0.95 |
| small model, whole run vs PyTorch on the CPU | 425 vs 423 fields, 96 % matched at IoU > 0.9, median IoU 0.9994, area ratio 0.9998 |
| large_v2 model, whole run vs PyTorch on the CPU | 676 vs 671 fields, 98.7 % matched at IoU > 0.9, median IoU 0.9995, area ratio 1.0000 |
| Iris Xe vs PoCL (CPU) | identical fields |

The remaining differences come from the network alone: FP32 on another device
gives slightly different scores, so a few detections near the 0.15 threshold
come and go. The reference was run with Ultralytics 8.3.148's `predict`
defaults (IoU 0.7, 300 detections), which its requirements pin.

Times on the sample (Iris Xe, Intel compute-runtime, mains power, fully
charged, "balanced" profile): small model 9.5 s, large_v2 105 s (411 ms per
tile; the Python reference on the CPU of the same laptop took 69 s and 407 s).
PoCL on the CPU: small model 42 s.

### Deliberate differences

- Ids of fields merged across regions continue after every existing id, so they
  are unique. The reference starts after the largest id among the merged parts
  only; a repeated id makes its simplification dissolve two unrelated fields.
- `bg` is a boolean column, kept on fields that the simplification dissolves
  (the reference writes a string and leaves it empty there).
- Coordinates use the traditional GIS axis order.
- An existing output is only replaced with `--overwrite`.

## Tests

```sh
export DELINEATECL_MODEL_PATH=...   # with DelineateAnything-S.yolocl
python3 -m pytest tests             # skips what is not configured
```

- `tests/cvport_test.py`: the OpenCV ports against `cv2`
  (`DELINEATECL_CVPORT_LIB=build/libcvport.so`).
- `tests/detect_test.py`: detections and masks against Ultralytics
  (`DELINEATECL_TILE_DUMP`, `DELINEATECL_PT`, `DELINEATECL_YOLOCL`).
- `tests/e2e_test.py`: whole runs on the sample; with `DELINEATECL_REFERENCE`
  set to the reference's output, the agreement too.
- `tests/reference_with_dumps.py`: runs the Python reference on this port's
  detections, to check the post-processing alone; `tests/compare.py` compares
  two outputs. `DELINEATECL_DUMP_REGION=PREFIX` makes `delineatecl` write each
  region's id raster (`PREFIX.region<k>.tif`) just before polygonisation.

## Licence

AGPL-3.0, as Delineate-Anything (`LICENSE`). `src/cvport.c` ports OpenCV
functions and is Apache-2.0; `src/util.c`, the tests and
`tools/delineatecl-fetch` are released into the public domain (Unlicense).
