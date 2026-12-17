# libtiff + zlib — local static libs

libtiff v4.7.1 and zlib v1.4 are built locally by `tools/libtiff-build/setup_libtiff.py`. The output is not tracked by Git. Keep this README and the setup scripts in the repository.

Run `scripts/Setup.bat` for the full dependency setup (OpenUSD, libtiff, OpenEXR) and project generation — it invokes this script automatically and is idempotent, so re-running it after cloning or pulling only rebuilds what actually changed. For libtiff-only maintenance, from the repository root:

```powershell
py -3 tools/libtiff-build/setup_libtiff.py
```

See [build instructions](../../../tools/libtiff-build/README.md) for prerequisites, options and troubleshooting. The pinned releases are defined in `tools/libtiff-build/libtiff_build_config.py`.

Expected local layout:

```text
include/                libtiff public headers (tiff.h, tiffio.h, tiffvers.h, ...)
lib/Debug/               Debug static libs: libtiff + zlib
lib/Release/             Release static libs: libtiff + zlib
licenses/                libtiff and zlib license files, copied from their pinned source checkouts
.build-stamp-debug.json
.build-stamp-release.json
```

Both libtiff's and zlib's static libraries are vendored side by side and must both be linked explicitly by the Cerberus Premake project — a static library does not pull in its own dependencies the way a DLL would. zlib here is private to libtiff; it is not shared with the separately-vendored OpenEXR (see `Cerberus/vendor/openexr/README.md`), which needs no zlib of its own at all.

Codec scope: only Deflate/ZIP and LZW are enabled. JPEG-in-TIFF, WebP, Zstd, LZMA, JBIG and LERC are disabled at build time — see `tools/libtiff-build/README.md` for why. A TIFF using a disabled codec is expected to fail gracefully at decode time, not to be silently misread.

## Licenses

- libtiff: [libtiff License](https://gitlab.com/libtiff/libtiff/-/blob/master/LICENSE.md) (BSD-like, permissive).
- zlib: [zlib License](https://zlib.net/zlib_license.html) (permissive).

Both permit static linking and redistribution with the engine; no attribution requirement beyond retaining the license text. `setup_libtiff.py` copies each project's license file into `licenses/` automatically as part of organizing the vendor tree; if it warns that a license file wasn't found at the expected path (project license filenames can change between releases), copy it in by hand from the source checkout before distributing a build that includes TIFF support.
