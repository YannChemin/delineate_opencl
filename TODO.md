# delineate_opencl: TODO

Requirements for `delineatecl` (Delineate Anything on OpenCL), the same as
for the other OpenCL tools (`yolocl`, `sam3cl`, and the plans in
`~/dev/flairhub_opencl/TODO.md`, `~/dev/earthdial_opencl/TODO.md` and
`~/dev/hypersigma_opencl/TODO.md`). Written on 18 December 2026 from the
state of the tree at commit 6f675c4 (17 December 2026). Do not commit or
push: the user commits.

## 0. State on 18 December 2026

Already meets the requirements:

| Requirement | Where |
|---|---|
| Library first: all work in `libdelineatecl.so.0` (SOVERSION 0), command `delineatecl` is a thin layer | `CMakeLists.txt`, `src/`, `cli/delineatecl.c` |
| Public C header | `include/delineatecl.h`: `delineatecl_options_default/set/print`, `delineatecl_find_model`, `delineatecl_run`, `delineatecl_simplify`, `delineatecl_version` |
| Errors as return codes with a message buffer, no `exit()` in the library | `char *err, size_t errlen` on every call; no `exit`/`abort` in `src/` |
| Progress callback, and MetaMonitor reporting | `delineatecl_progress_fn`; `src/util.c` |
| Device adaptation | `options.device`, `options.profile` (`auto|cpu|igpu|dgpu|egpu`, through libyolocl) |
| pkg-config | `delineatecl.pc.in` |
| Debian packages (partly: see Section 6) | `libdelineatecl0`, `libdelineatecl-dev`, `delineatecl` (with `delineatecl-fetch`) |
| Man pages | `doc/delineatecl.1`, `doc/delineatecl-fetch.1` |
| Reference tests | `tests/` (PyTorch only there) |

Missing, in the order below: the Python module and its package, a few API
pieces Python and other C callers need, the CMake config, symbol
visibility, the weights folder and offline behaviour, the `info`/`selftest`/
`--json` command parts, and a full Debian package construct (Section 6:
Python package, symbols file, autopkgtest, lintian-clean, install test).

## 1. Python module `delineatecl` (package `python3-delineatecl`)

- `python/delineatecl/__init__.py`, `_lib.py` (argtypes/restype),
  `python/pyproject.toml`, `python/tests/delineatecl_test.py` (pytest).
- ctypes over `libdelineatecl.so.0` (`ctypes.util.find_library`, or
  `DELINEATECL_LIBRARY`); checks `delineatecl_abi_version()` (Section 2)
  and fails loudly on a mismatch; no PyTorch, no Ultralytics.
- Pythonic layer:
  - `delineatecl.Options(**settings)` over `delineatecl_options_set`
    (every key of `--list-options`), with `models=["large_v2"]`,
    `device=`, `profile=`, `conf=`, `iou=`, `bands=`, `mask=`;
  - `delineatecl.run(inputs, output, **opts) -> dict` (paths of the
    GeoPackage and the simplified copy, field count, timings);
  - `delineatecl.fields(array, geotransform, crs, **opts)` on a numpy
    array (Section 2, in-memory API) returning polygons as WKB plus
    `id`, `bg`, `area` columns (numpy arrays), so a caller needs no
    GeoPackage;
  - `delineatecl.simplify(src, dst, scale=2)`;
  - `delineatecl.find_model(name)`, `delineatecl.version()`;
  - the progress callback can be a Python callable; C errors become
    `delineatecl.Error` with the library message.
- Debian package `python3-delineatecl`: Depends `libdelineatecl0 (=
  ${binary:Version})`, `python3-numpy`.

## 2. C API additions (`include/delineatecl.h`)

Follow the shape of `~/dev/sam3_opencl/include/sam3cl.h`.

- `int delineatecl_abi_version(void)`, bumped together with `SOVERSION`
  on any incompatible change; `DELINEATECL_ABI_VERSION` macro in the
  header for compile-time checks.
- A context that keeps the OpenCL device and the loaded models across runs
  (today every `delineatecl_run` sets them up again):
  `delineatecl_ctx_create(opts, err, errlen)`, `delineatecl_ctx_destroy`,
  device / profile / reason getters, `delineatecl_list_devices`;
  `delineatecl_run_ctx(ctx, opts, err, errlen)`. Keep `delineatecl_run`
  as the one-shot wrapper.
- In-memory input and output for Python and other programs:
  `delineatecl_fields_from_array(ctx, data, bands, rows, cols, dtype,
  geotransform, crs_wkt, opts, &result, err, errlen)` with no copy when
  the caller's buffer is suitable; `delineatecl_result_count`,
  `_polygon_wkb(i)`, `_id(i)`, `_bg(i)`, `_area(i)`,
  `delineatecl_result_free`.
- `delineatecl_log_fn(void *user, int level, const char *msg)`, set per
  context. Today `msg()` (`src/util.c`) writes to stderr under a global
  `g_verbose`: route it through the log callback (default sink: stderr, as
  now, so the command is unchanged) and make the verbosity a context
  setting. MetaMonitor stays a default progress sink that callers can turn
  off (`opts.metamonitor = 0`).
- No global state: two contexts in one process work; document thread
  safety across contexts.
- Symbol visibility: `-fvisibility=hidden` and an export macro on the
  `delineatecl_*` functions only. Today 60 symbols are exported, among
  them internals such as `cache_load`, `cache_tile`,
  `cv_approx_poly_dp` and `cv_resize_cubic_u8` (`nm -D build/libdelineatecl.so`).
- `doc/libdelineatecl.3`: API overview with a C example.

## 3. Build: CMake config

- Install a CMake package config (`find_package(delineatecl)`, target
  `delineatecl::delineatecl`) next to `delineatecl.pc`, as yolocl.

## 4. Weights: folder, first run, offline

- The user's default folder for weights is `$HOME/models`. Search
  `$HOME/models/delineate` (where the checkpoints already are) besides
  `$DELINEATECL_MODEL_PATH`, `~/.local/share/delineatecl/models` and
  `/usr/share/delineatecl/models`, and make `delineatecl-fetch` write the
  converted `.yolocl` files there by default.
- `delineatecl-fetch`: resume (`curl -C -`) and retry on dropped
  connections, sha256 checked against the Hugging Face LFS oid, `.part`
  file then rename, MetaMonitor slot `delineatecl-fetch-<model>`.
- Offline at run time: `delineatecl` never touches the network.
  `delineatecl-fetch` is the only download, run on purpose once by the
  user who installs the tool; `DELINEATECL_OFFLINE=1` makes it fail
  loudly instead of downloading. Say in the README that the conversion
  step needs `yolocl-export` (PyTorch) once, at install time only.
- Weights licence (Delineate-Anything) recorded in the README and
  `debian/copyright`; no weights in any package.

## 5. Command additions

- `delineatecl info [--json]`: version, ABI, OpenCL device and profile,
  models found and where.
- `delineatecl selftest`: runs the golden tests shipped in
  `/usr/share/delineatecl/selftest` (a small georeferenced tile and the
  expected fields).
- `--json`: print a summary of the run (outputs, field count, areas,
  timings, device) on stdout, for programs and language models (geovision
  reads it instead of opening the GeoPackage).

## 6. Full Debian package construct

A complete `debian/` that builds clean, lintian-clean binary packages from
the source tree with `dpkg-buildpackage -us -uc -b`, as yolocl and sam3cl,
plus what those two do not have yet (symbols file, autopkgtest, Python
package).

Today `debian/` has `control`, `rules` (dh + cmake, hardening), `changelog`
(0.1.0), `copyright`, `source/format` (3.0 native) and `.install` files
for `libdelineatecl0`, `libdelineatecl-dev` and `delineatecl`. To do:

| File | Change |
|---|---|
| `control` | Add `python3-delineatecl` (Section python, `Architecture: all`, Depends `libdelineatecl0 (= ${binary:Version})`, `python3-numpy`, `${python3:Depends}`); Build-Depends add `dh-python`, `python3-all`, `pybuild-plugin-pyproject`, `python3-setuptools`, `python3-pytest`, `python3-numpy`, `python3-gdal` (tests); `Rules-Requires-Root: no`; `Standards-Version: 4.7.2`; `Homepage:` and `Vcs-Git:`/`Vcs-Browser:` (https://github.com/YannChemin/delineate_opencl); `Multi-Arch: same` for the library and `-dev`, `foreign` for the command |
| `changelog` | Replace the placeholder `<MAINTAINER_EMAIL>` (the user fills it in); new entry for the version that adds the Python module and the API of Section 2 |
| `copyright` | `Source:` the GitHub URL instead of `local`; stanzas for `debian/*` and `python/*`; keep AGPL-3.0-only for the port and Apache-2.0 for `src/cvport.*`; note the licence of the Delineate-Anything weights (not shipped) |
| `rules` | `dh $@ --buildsystem=cmake --with python3`; `override_dh_auto_build` / `_install` also run pybuild on `python/`; `override_dh_auto_test` runs the C tests and `pytest python/tests` against the freshly built library (`LD_LIBRARY_PATH=obj-*`), skipped under `nocheck`; `DEB_BUILD_MAINT_OPTIONS = hardening=+all` (kept) |
| `libdelineatecl0.symbols` | Generated with `dpkg-gensymbols` once the visibility is fixed (Section 2), so only `delineatecl_*` appear, each with the version that introduced it |
| `libdelineatecl-dev.install` | Add the CMake config (`usr/lib/*/cmake/delineatecl/`) and `libdelineatecl.3` |
| `delineatecl.install` | Add the selftest data (`usr/share/delineatecl/selftest/`) |
| `python3-delineatecl.install` | The module under `usr/lib/python3/dist-packages/delineatecl/` |
| `delineatecl.manpages` / `libdelineatecl-dev.manpages` | Man pages through `dh_installman` instead of the CMake install, so they are compressed and checked |
| `tests/control` (autopkgtest) | `delineatecl --version`, `delineatecl info --json`, `delineatecl selftest` (Restrictions: `allow-stderr`; a CPU device through `pocl-opencl-icd` in the test Depends), and `python3 -c "import delineatecl; delineatecl.version()"` |
| `watch` | Not needed while the source format is native; switch to `3.0 (quilt)` with a `watch` file on GitHub tags only if the package is ever uploaded to Debian |
| `source/lintian-overrides` | Only if a justified override remains; the goal is a clean `lintian -I` |

Checks before calling it done:

- `dpkg-buildpackage -us -uc -b` builds the four packages (plus
  `-dbgsym`) with no warnings from `dpkg-gensymbols` or `dh_shlibdeps`;
- `lintian -I --pedantic ../delineatecl_*.changes` is clean;
- `autopkgtest . -- null` passes;
- install test in a clean schroot (or `podman run debian:trixie`):
  `apt install ./*.deb`, `delineatecl info`, `delineatecl-fetch --from
  ~/models/delineate`, a run with no network, `delineatecl selftest`, and
  the Python module on the same tile;
- `apt remove` leaves no file behind (`dpkg -L` before and after).

`yolocl` and `sam3cl` 0.2.0 (18 December 2026) have this construct and are
the models to copy: `python/<name>/{__init__,_lib}.py` with an ABI check,
`debian/python3-<name>.install`, `debian/lib<name>0.symbols`,
`debian/tests/{control,...}`, `cmake/<name>Config.cmake.in`,
`doc/lib<name>.3`, and `override_dh_auto_test` importing the module against
the freshly built library.

## 7. Geovision side (geovision TODO item 14, not in this repository)

Done on 18 December 2026 against a fake `delineatecl`: geovision's
`delineate.py` runs the command and reads the `fields` layer. Once the
Python module exists, geovision may call `import delineatecl` instead of
the command; once `--json` exists, it reads the summary from stdout. It
never installs `delineatecl` or fetches its models.
