# libtiff-build: fetch, build and vendor libtiff (+ a private zlib)

Automates Stage 1 (TIFF texture import support, see `docs/tasks/done/T16-usd-import.md`'s Stage 1 plan) dependency setup: clones pinned libtiff and zlib releases, builds zlib first (static, private to libtiff only), then builds libtiff against that zlib (static, matching Cerberus's dynamic CRT, with only Deflate/LZW codecs enabled), and copies the result into `Cerberus/vendor/libtiff/` in the layout `Cerberus/vendor/libtiff/README.md` documents. The generated libs are local and ignored by Git. This script does not modify engine source or Premake configuration — that is a separate, later step, done once these files actually exist on disk.

Read the prerequisites and usage below before running the script.

## Files

| Path | Purpose |
|---|---|
| `setup_libtiff.py` | The script. Run it; see Usage below. |
| `libtiff_build_config.py` | Pinned versions + all paths, imported by `setup_libtiff.py`. Bump `LIBTIFF_VERSION`/`ZLIB_VERSION` here to rebuild against a newer release. |
| `../setup_common.py` | Shared with `tools/usd-build/` and `tools/openexr-build/`: `robust_rmtree` (Windows-safe recursive delete) and `CheckoutMarker` (tracks which tag a scratch checkout is actually at). One directory up because all three scripts use it. |

## Why libtiff, and why static

Adrian's explicit preference: a general-purpose, standards-conformant TIFF decoder rather than a small custom one tailored to the Jungle Ruins asset pack specifically — Cerberus is meant to handle arbitrary future TIFF content correctly, not just these ten files. libtiff is the de facto reference implementation.

Static linking (unlike OpenUSD's own dynamic linking, see `tools/usd-build/README.md`) is used here because libtiff and zlib have no plugin-discovery mechanism to break under static linking — the complication that made static linking a bad trade-off for USD doesn't apply. Static keeps the vendored output to a handful of `.lib` files with no extra runtime DLLs to deploy.

## Codec scope

Only **Deflate/ZIP** (via the private zlib below) and **LZW** (built into libtiff itself, no external dependency, patent-free) are enabled. JPEG-in-TIFF, WebP, Zstd, LZMA, JBIG and LERC are explicitly disabled at configure time (`-Djpeg=OFF -Dold-jpeg=OFF -Dlzma=OFF -Dzstd=OFF -Dwebp=OFF -Djbig=OFF -Dlerc=OFF`), and libtiff's own bundled libdeflate codepath is disabled too (`-Dlibdeflate=OFF`) to keep the dependency surface to one Deflate implementation. This covers the actual Jungle Ruins TIFF files, which are all uncompressed (`Compression=1`) — the enabled codecs are headroom for other uncompressed/LZW/Deflate TIFFs, not something exercised by the current asset pack. A TIFF using a disabled codec fails loudly and gracefully at decode time (`TextureAsset.cpp`'s TIFF branch, a later step) with an actionable message, not a silent fallback or a crash.

## zlib: private to libtiff, not shared with OpenEXR

OpenEXR 3.4+ bundles its own internal libdeflate and needs no external zlib (see `tools/openexr-build/`). So there is exactly one zlib build in this repository, with exactly one consumer (libtiff), vendored into `Cerberus/vendor/libtiff/lib/<Config>/` alongside libtiff's own static lib. No risk of two independently-built static zlib copies colliding at Cerberus's final link step.

## Prerequisites

The script checks these itself and fails fast with a clear message if one is missing:

- Python 3.8+
- `git` on PATH
- `cmake` on PATH (both libtiff and zlib build via CMake, unlike OpenUSD's custom `build_usd.py` driver)
- An MSVC compiler available to CMake. Unlike `tools/usd-build/setup_usd.py`, this is a warning, not a hard failure, here — CMake's own Visual Studio generator usually finds `cl.exe` without an active Developer Command Prompt. If configure fails to find a compiler, run from an "x64 Native Tools Command Prompt for VS 2022" instead.

## Usage

From the repository root:

```powershell
py -3 tools/libtiff-build/setup_libtiff.py
```

Builds both Debug and Release. Other options:

```powershell
py -3 tools/libtiff-build/setup_libtiff.py --config Release
py -3 tools/libtiff-build/setup_libtiff.py --dry-run
py -3 tools/libtiff-build/setup_libtiff.py --force
```

**Run `--dry-run` first.** It runs CMake's configure step for zlib and libtiff (no build, no install, no vendor-directory changes) and prints the full configure output. The CMake option names in `setup_libtiff.py` were checked against each project's documentation, **not against a real `cmake -LH` run** — I was not able to run CMake myself (see `CLAUDE.md`'s no-build restriction). If an option name is wrong for the pinned version, CMake prints `Manually-specified variables were not used by the project` and names the variable; the script highlights this line if it appears. Fix the option name in `setup_libtiff.py` against that project's actual `CMakeLists.txt` before doing a real build.

## What it does, step by step

1. **Checks prerequisites.**
2. **Fetches source**: clones `ZLIB_VERSION` and `LIBTIFF_VERSION` (pinned in `libtiff_build_config.py`) with `--depth 1`. Skipped if already at the pinned tag.
3. **Builds zlib** per requested config: static only (`-DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_STATIC=ON`), no tests/examples, CRT-matched.
4. **Builds libtiff** per requested config against that zlib (`-DZLIB_INCLUDE_DIR=...`/`-DZLIB_LIBRARY=...` pointed explicitly at the just-built zlib, not a system search), with the disabled-codec flags above, no tools/tests/contrib/docs, CRT-matched. If the expected zlib library filename isn't found, falls back to using the sole `.lib` present in that install's `lib/` directory and says so, rather than guessing silently with a wrong name or failing outright.
5. **Organizes the result** into `Cerberus/vendor/libtiff/`: headers from libtiff's own install (`tiff.h`, `tiffio.h`, etc., copied once — identical across configs) to `include/`, and **both** libtiff's and zlib's `.lib` files (non-recursive glob from each install's own top-level `lib/`, same precedent as `tools/usd-build/`) to `lib/<Config>/`. Both are vendored because Premake will need to link both explicitly — a static library doesn't pull in its own dependencies the way a DLL does.
6. **Validates**: `tiff.h`/`tiffio.h` present, at least one library name containing "tiff" and one containing "z" found under `lib/<Config>/`. File-presence only — does not compile or link anything.
7. **Writes a build stamp** (`Cerberus/vendor/libtiff/.build-stamp-<config>.json`) recording both versions just built.

## Idempotency

Same model as `tools/usd-build/setup_usd.py`: re-running with no changes skips the clone and any config whose stamp already matches both pinned versions. Bumping either version in `libtiff_build_config.py` forces a re-clone and rebuild of every config. `--force` ignores stamps. `--dry-run` never touches stamps either way.

## Logs

Every `git`/`cmake` invocation is logged in full to `intermediate/libtiff-build/logs/<timestamp>-<step>.log`. On failure, the script prints the exact log path.

## Troubleshooting

- **`PermissionError: [WinError 5] Access is denied` deleting a `.git/objects/pack/...` file during a re-fetch.** Happened for real on a first run of this script. git marks object files read-only on Windows, and a plain `shutil.rmtree` cannot remove a read-only file — it raises exactly this error on the first one it hits. Fixed by routing every checkout/vendor-tree deletion through `../setup_common.py`'s `robust_rmtree`, which clears the read-only attribute on whatever file fails and retries. If you still hit a permission error after this fix, something external (another process, an open Explorer window, antivirus) likely has a handle on a file inside `intermediate/libtiff-build/` — close it and re-run. No administrator elevation is needed either way.
- **A valid existing checkout kept getting deleted and re-cloned on every run.** The original idempotency check ran `git describe --tags --exact-match` against the checkout and re-cloned on any mismatch, including when that command simply failed (e.g. against an interrupted/partial clone) or behaved unexpectedly against a shallow `--depth 1` clone. Fixed by tracking the cloned tag in a small marker file (`../setup_common.py`'s `CheckoutMarker`) written only after a clone fully succeeds, instead of re-deriving it from git state. An interrupted clone now correctly has no marker and is cleanly re-cloned next run; a genuinely valid checkout is never second-guessed.

## Confirmed against a real build

A real run (2026-12-15) built both configs successfully. What that run corrected from the original guesses (see the `--dry-run` warning check in Troubleshooting, which is exactly how these were caught — every configure step was run with wrong flags at least once, and `Manually-specified variables were not used by the project` named every one of them):

- **zlib's real CMake options**: `ZLIB_BUILD_SHARED`, `ZLIB_BUILD_STATIC`, `ZLIB_BUILD_TESTING` are real in v1.4; `ZLIB_BUILD_EXAMPLES` does **not** exist as a separate option — `ZLIB_BUILD_TESTING`'s own description is "Enable Zlib Examples as tests", so it already covers both. The nonexistent flag was harmless (CMake ignores an unused `-D`) and has been removed.
- **zlib's real static output filename** is `libzs.lib` (Release) / `libzsd.lib` (Debug) — not `zlibstatic.lib`/`zlibstaticd.lib` as zlib's own documentation suggests for other versions. Added as the first candidate in `build_libtiff()`'s lookup; the glob-fallback logic that was already there (for exactly this kind of uncertainty) is what let the first real run succeed despite the wrong guess.
- **libtiff's real CMake options**: every codec-disable flag (`zlib`/`jpeg`/`old-jpeg`/`jpeg12`/`lzma`/`zstd`/`webp`/`jbig`/`lerc`/`libdeflate`) and every tooling-disable flag (`tiff-tools`/`tiff-tests`/`tiff-contrib`/`tiff-docs`) were all correct as originally written. Only the C++-wrapper-disable flag was wrong: `cxx` does not exist; the real option, declared in `cmake/CXXLibrary.cmake`, is `tiff-cxx`. The wrong name meant `tiffxx[d].lib` got built anyway on that first run (harmless — Premake just doesn't link it) and is fixed now.
- libtiff's own output library name really does contain "tiff" (`tiff.lib`/`tiffd.lib`), confirming the substring-match validation in `validate_installation()` was the right level of certainty to rely on rather than a hardcoded exact name.

## Known still-unverified detail

- A `Manually-specified variables were not used by the project` warning naming `CMAKE_BUILD_TYPE` appeared in zlib's configure log specifically (not libtiff's). This is expected and harmless for a multi-config generator (Visual Studio) — config is chosen at build time via `--config`, so `CMAKE_BUILD_TYPE` is simply ignored by projects that don't reference it directly. It is kept in the shared `cmake_configure_and_build()` helper regardless, because it is still meaningful for a single-config generator (e.g. Ninja); not a bug to fix.
