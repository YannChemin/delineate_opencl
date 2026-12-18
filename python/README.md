# delineatecl (Python)

Python interface to `libdelineatecl`: agricultural field delineation with the
Delineate-Anything models on any OpenCL device, from raster files or numpy
arrays. It loads `libdelineatecl.so.0` with ctypes (or the file named by
`DELINEATECL_LIBRARY`) and needs only numpy: no PyTorch, no Ultralytics.

```python
import delineatecl

summary = delineatecl.run("scene.tif", "fields.gpkg", models=["small"])

with delineatecl.Context(device="Iris", models=["large_v2"]) as ctx:
    out = ctx.fields(array, geotransform, "EPSG:32636", merge_iou=0.75)
    # out["geometry"]: WKB; out["id"], out["bg"], out["area"]: numpy arrays
```

Errors of the library raise `delineatecl.Error`. Models are installed once with
`delineatecl-fetch`; see `man delineatecl` and `man libdelineatecl`.
