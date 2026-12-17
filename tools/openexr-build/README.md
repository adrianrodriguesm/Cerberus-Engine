# openexr-build: fetch, build and vendor OpenEXR (+ Imath)

Automates Stage 1 (EXR texture import support, see `docs/tasks/done/T16-usd-import.md`'s Stage 1 plan) dependency setup: clones pinned OpenEXR and Imath releases, builds Imath first (static), then builds OpenEXR against that Imath (static, matching Cerberus's dynamic CRT, using OpenEXR's own bundled internal libdeflate), and copies the result into `Cerberus/vendor/openexr/` in the layout `Cerberus/vendor/openexr/README.md` documents. The generated libs are local and ignored by Git. This script does not modify engine source or Premake configuration — that is a separate, later step, done once these files actually exist on disk.

Read the prerequisites and usage below before running the script.

## Files

| Path | Purpose |
|---|---|
| `setup_openexr.py` | The script. Run it; see Usage below. |
| `openexr_build_config.py` | Pinned versions + all paths, imported by `setup_openexr.py`. Bump `OPENEXR_VERSION`/`IMATH_VERSION` here to rebuild against a newer release. |
| `../setup_common.py` | Shared with `tools/usd-build/` and `tools/libtiff-build/`: `robust_rmtree` (Windows-safe recursive delete) and `CheckoutMarker` (tracks which tag a scratch checkout is actually at). One directory up because all three scripts use it; see `tools/libtiff-build/README.md`'s Troubleshooting section for the real incident this fixed. |

## Why OpenEXR, not tinyexr

tinyexr does not implement DWAA/DWAB decompression (confirmed against tinyexr's own repository and an independent comparison, not assumed from documentation alone), and the two real EXR files in the Jungle Ruins asset pack (`palm_bark_nor_gl_4k.exr`, `palm_bark_rough_4k.exr`) use DWAA — confirmed directly from their headers (`compression=8`), not inferred from the file extension. OpenEXR is the reference implementation and supports every standard EXR compression mode, DWAA/DWAB included.

## Why no zlib here

OpenEXR 3.4+ ships its own bundled internal libdeflate (`OPENEXR_USE_INTERNAL_DEFLATE=ON`) for the plain Deflate-family codecs (ZIP/ZIPS/PXR24); DWAA/DWAB are implemented directly inside OpenEXR's own `ImfDwaCompressor`, independent of that flag. Neither needs an external zlib. This is a separate, independent choice from `tools/libtiff-build/`'s private zlib — the two dependency sets never share a zlib, so there's no duplicate-static-zlib collision risk at Cerberus's final link step.

## Imath: pinned explicitly, not auto-fetched

OpenEXR's CMake will auto-fetch a compatible Imath via `FetchContent` if none is found, controllable via `OPENEXR_IMATH_REPO`/`OPENEXR_IMATH_TAG`. This script does **not** rely on that: it clones and builds a specific, pinned Imath tag itself (same explicit-clone convention `tools/usd-build/setup_usd.py` uses for OpenUSD) and points OpenEXR's CMake at that build via `-DImath_DIR=...`. This keeps the Imath version pin visible and reviewable in this repository's own config file, rather than implicit inside OpenEXR's CMakeLists.txt, and avoids an unreviewed network fetch happening mid-build.

OpenEXR's own install documentation pairs v3.4+ with Imath v3.2 — the version pinned here (`v3.2.1`) follows that guidance, not an assumption carried over from an older OpenEXR/Imath pairing.

## Prerequisites

Same as `tools/libtiff-build/`: Python 3.8+, `git`, `cmake`, and an MSVC compiler available to CMake (a warning, not a hard failure, if no Visual Studio Developer Command Prompt is active — CMake's VS generator usually finds `cl.exe` on its own).

## Usage

From the repository root:

```powershell
py -3 tools/openexr-build/setup_openexr.py
```

Builds both Debug and Release. Other options:

```powershell
py -3 tools/openexr-build/setup_openexr.py --config Release
py -3 tools/openexr-build/setup_openexr.py --dry-run
py -3 tools/openexr-build/setup_openexr.py --force
```

**Run `--dry-run` first.** It runs CMake's configure step for Imath and OpenEXR (no build, no install, no vendor-directory changes) and prints the full configure output. As with `tools/libtiff-build/`, the CMake option names here were checked against OpenEXR's and Imath's published documentation, **not against a real `cmake -LH` run** — I was not able to run CMake myself. A `Manually-specified variables were not used by the project` warning in the output means an option name is wrong for the pinned version; the script highlights this line if it appears. Fix it against the actual `CMakeLists.txt` before a real build.

## What it does, step by step

1. **Checks prerequisites.**
2. **Fetches source**: clones `IMATH_VERSION` and `OPENEXR_VERSION` (pinned in `openexr_build_config.py`) with `--depth 1`. Skipped if already at the pinned tag.
3. **Builds Imath** per requested config: static only, no Python bindings, no pkg-config file, CRT-matched.
4. **Builds OpenEXR** per requested config against that Imath (`-DImath_DIR=<imath-install>/lib/cmake/Imath`), with `OPENEXR_USE_INTERNAL_DEFLATE=ON`, no tools/examples/pkg-config, `BUILD_TESTING=OFF`, CRT-matched.
5. **Organizes the result** into `Cerberus/vendor/openexr/`: headers from **both** OpenEXR's and Imath's installs (OpenEXR's own headers include Imath headers directly, e.g. `Imath::Box2i` in `ImfHeader.h`) to `include/`, copied once — identical across configs. Libraries: every `.lib` from each install's own top-level `lib/` (non-recursive, same precedent as `tools/usd-build/`) to `lib/<Config>/` — OpenEXR's exact library set (`Iex`, `IlmThread`, `OpenEXR`, `OpenEXRCore`, `OpenEXRUtil`, etc.) depends on the pinned version, so this copies whatever is actually produced rather than hardcoding names.
6. **Validates**: `ImfHeader.h` and `ImathBox.h` present somewhere under `include/`, at least one library name containing "exr" and one containing "imath" found under `lib/<Config>/`. File-presence only — does not compile, link, or confirm DWAA decoding actually works.
7. **Writes a build stamp** (`Cerberus/vendor/openexr/.build-stamp-<config>.json`) recording both versions just built.

## Idempotency

Same model as `tools/usd-build/setup_usd.py`: re-running with no changes skips the clone and any config whose stamp already matches both pinned versions. Bumping either version in `openexr_build_config.py` forces a re-clone and rebuild of every config. `--force` ignores stamps. `--dry-run` never touches stamps either way.

## Logs

Every `git`/`cmake` invocation is logged in full to `intermediate/openexr-build/logs/<timestamp>-<step>.log`. On failure, the script prints the exact log path.

## Confirmed against a real build

A real run (2026-12-15) built both configs successfully. `Imath_DIR` resolved correctly at `<imath-install>/lib/cmake/Imath` on the first try. What the `--dry-run`-style configure warning check caught and this script now has fixed:

- **Imath's real CMake options**: `IMATH_INSTALL_PKG_CONFIG` is real. `IMATH_BUILD_PYTHON` does **not** exist as an option in v3.2.1 — Python bindings are gated behind `if (PYTHON) add_subdirectory(src/python)`, and `PYTHON` defaults OFF with no flag needed, so they were never going to be built regardless of the wrong flag. Removed.
- **OpenEXR's real CMake options**: `OPENEXR_USE_INTERNAL_DEFLATE`, `OPENEXR_BUILD_TOOLS`, `OPENEXR_INSTALL_TOOLS`, `OPENEXR_INSTALL_PKG_CONFIG` were all correct as originally written. `OPENEXR_INSTALL_EXAMPLES` does **not** exist — the real option, declared in `cmake/OpenEXRSetup.cmake`, is `OPENEXR_BUILD_EXAMPLES`. Fixed.
- Both wrong flags were harmless no-ops (an unrecognized `-D` is ignored by CMake, not an error) — the build succeeded either way, but they're corrected now for honesty and so a future reader doesn't trust a dead flag.

## Discovered only by actually building: OpenJPH

OpenEXR v3.4.4 unconditionally `FetchContent`s **OpenJPH v0.24.5** for its HTJ2K codec — not documented anywhere in OpenEXR's own install guide at the level of "you will get this dependency", only discoverable by inspecting the real build output (`intermediate/openexr-build/openexr-build-<config>/_deps/openjph-src/`). There is no flag in this OpenEXR version to disable it. See `Cerberus/vendor/openexr/README.md`'s own section on this for the license and attack-surface notes; `copy_licenses()` here now copies its license from that `_deps/` path (not a path this script's own version constants track independently of `config`, since CMake controls where FetchContent lands it).

## Still not validated

**DWAA/DWAB decoding correctness is not validated by this script at all.** It only confirms the libraries built and installed; actually decoding the two real Jungle Ruins DWAA files is `TextureAsset.cpp`'s EXR decode branch's job (a separate, later step) and its own validation criteria.
