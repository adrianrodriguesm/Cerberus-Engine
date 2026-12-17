# OpenEXR + Imath — local static libs

OpenEXR v3.4.4 and Imath v3.2.1 are built locally by `tools/openexr-build/setup_openexr.py`. The output is not tracked by Git. Keep this README and the setup scripts in the repository.

Run `scripts/Setup.bat` for the full dependency setup (OpenUSD, libtiff, OpenEXR) and project generation — it invokes this script automatically and is idempotent, so re-running it after cloning or pulling only rebuilds what actually changed. For OpenEXR-only maintenance, from the repository root:

```powershell
py -3 tools/openexr-build/setup_openexr.py
```

See [build instructions](../../../tools/openexr-build/README.md) for prerequisites, options and troubleshooting. The pinned releases are defined in `tools/openexr-build/openexr_build_config.py`.

Actual local layout, confirmed against a real build (file names below are what's really on disk, not assumed from CMake project names):

```text
include/
  OpenEXR/                OpenEXR + Iex + IlmThread public headers (e.g. ImfRgbaFile.h, Iex.h) -- #include "OpenEXR/ImfXxx.h"
  Imath/                  Imath public headers (e.g. ImathBox.h) -- #include "Imath/ImathXxx.h"
  openjph/                OpenJPH public headers (transitive, see below) -- #include "openjph/ojph_xxx.h"
lib/Debug/                Iex-3_4_d.lib, IlmThread-3_4_d.lib, Imath-3_2_d.lib, OpenEXR-3_4_d.lib,
                          OpenEXRCore-3_4_d.lib, OpenEXRUtil-3_4_d.lib, openjph.0.24_d.lib
lib/Release/              same set, without the _d/d suffix: Iex-3_4.lib, IlmThread-3_4.lib, Imath-3_2.lib,
                          OpenEXR-3_4.lib, OpenEXRCore-3_4.lib, OpenEXRUtil-3_4.lib, openjph.0.24.lib
licenses/                 OpenEXR, Imath and OpenJPH license files, copied from their pinned source checkouts
.build-stamp-debug.json
.build-stamp-release.json
```

Chosen over tinyexr specifically because tinyexr does not implement DWAA/DWAB decompression, and the real Jungle Ruins EXR files (`palm_bark_nor_gl_4k.exr`, `palm_bark_rough_4k.exr`) use DWAA — confirmed directly from their headers. OpenEXR needs no external zlib: it bundles its own internal libdeflate for the plain Deflate-family codecs, and implements DWAA/DWAB itself. This is a separate, independent choice from the zlib vendored for `Cerberus/vendor/libtiff/` — the two dependency sets never share a zlib.

Imath is built and pinned explicitly (not left to OpenEXR's own CMake `FetchContent` default) so its version stays visible and reviewable in this repository rather than implicit inside OpenEXR's own `CMakeLists.txt`.

## OpenJPH — a transitive dependency discovered only by actually building this, not assumed upfront

OpenEXR v3.4.4 unconditionally `FetchContent`s and statically links **OpenJPH v0.24.5** (`github.com/aous72/OpenJPH`, BSD-2-Clause) for its HTJ2K compression codec — confirmed directly from the real build output (`intermediate/openexr-build/openexr-build-<config>/_deps/openjph-src/`), not from documentation. There is no CMake flag in this OpenEXR version to disable HTJ2K/OpenJPH entirely; `OPENEXR_FORCE_INTERNAL_OPENJPH` only chooses internal-vendored vs. externally-found OpenJPH, not whether it's used at all. Its static lib and headers are vendored alongside OpenEXR's own (the existing non-recursive copy from `openexr_install/lib/` already picked it up correctly — no code change needed there — only `setup_openexr.py`'s `copy_licenses()` needed to learn where its license file actually lives, under the build directory's `_deps/`, not a top-level checkout this script controls).

**Known, accepted attack-surface note**: HTJ2K decoding has at least one public CVE for a crafted-file denial-of-service (CVE-2026-53532). This is the same trust model as any other asset-content decoder already in this engine (libtiff, Assimp, stb_image have all had their own historical CVEs) — Cerberus decodes local, developer-supplied asset files, not untrusted network input. Not a blocker for Stage 1; noted here so it's a visible, reviewed decision rather than a silent side effect of pinning OpenEXR v3.4.4.

## Licenses

- OpenEXR: [BSD-3-Clause](https://github.com/AcademySoftwareFoundation/openexr/blob/main/LICENSE.md) (Academy Software Foundation).
- Imath: [BSD-3-Clause](https://github.com/AcademySoftwareFoundation/Imath/blob/main/LICENSE.md) (Academy Software Foundation).
- OpenJPH: [BSD-2-Clause](https://github.com/aous72/OpenJPH/blob/master/LICENSE) (Aous Naman / Kakadu Software / UNSW).

All three permit static linking and redistribution with the engine; no attribution requirement beyond retaining the license text. `setup_openexr.py` copies each project's license file into `licenses/` automatically as part of organizing the vendor tree; if it warns that a license file wasn't found at the expected path, copy it in by hand from the source checkout before distributing a build that includes EXR support.
