# usd-build: fetch, build and vendor OpenUSD

For normal engine setup, run `scripts/Setup.bat`. The commands below are for USD-only maintenance.

Automates `T16`'s OpenUSD dependency setup (`docs/tasks/done/T16-usd-import.md` §3/§7, Step 1a): clones a pinned OpenUSD release, builds it twice (Debug and Release) via OpenUSD's own `build_usd.py`, and copies the result into `Cerberus/vendor/usd/` in the layout that `Cerberus/vendor/usd/README.md` documents. The generated SDK is local and ignored by Git. The existing Premake configuration consumes it; the script does not modify engine source or build configuration.

Read the prerequisites and usage below before running the script.

## Files

| Path | Purpose |
|---|---|
| `setup_usd.py` | The script. Run it; see Usage below. |
| `usd_build_config.py` | Pinned version + all paths, imported by `setup_usd.py`. Bump `USD_VERSION` here to rebuild against a newer release. |
| `../setup_common.py` | Shared with `tools/libtiff-build/` and `tools/openexr-build/`: `robust_rmtree` (Windows-safe recursive delete) and `CheckoutMarker` (tracks which tag a scratch checkout is actually at). One directory up because all three scripts use it. |

## Prerequisites

The script checks these itself and fails fast with a clear message if one is missing, but for reference:

- Python 3.8+ (you're already running it under one)
- `git` on PATH
- **CMake 3.26 or later** on PATH — confirmed as a hard requirement by `build_usd.py` itself on the pinned `v25.08` tag (`cmake version 3.24.0-rc2` was tried against it directly and rejected: *"CMake version 3.26 or later required to build USD, but version found was 3.24.0"*). Check with `cmake --version`; upgrade via `pip install --upgrade cmake` (gets a current binary without touching the system install) or from cmake.org if you're below this.
- **Run this from inside an "x64 Native Tools Command Prompt for VS 2022"** (Start menu), not a plain PowerShell/cmd window — same convention `tools/gpu-stress/build_validator.cmd` already uses. This was verified directly: `build_usd.py`'s own generator/architecture detection needs `cl.exe` on PATH *and* the `VCToolsVersion` environment variable, both of which only exist inside that prompt (set by `vcvarsall.bat`). Outside it, the build fails immediately with `"C++ compiler not found"` before anything else happens — a plain shell is not enough even though CMake can usually find MSVC on its own in other projects.

## Usage

From inside an **x64 Native Tools Command Prompt for VS 2022**, at the repository root:

```powershell
py -3 tools/usd-build/setup_usd.py
```

Builds both Debug and Release. Other options:

```powershell
py -3 tools/usd-build/setup_usd.py --config Release
py -3 tools/usd-build/setup_usd.py --force
py -3 tools/usd-build/setup_usd.py --dry-run
py -3 tools/usd-build/setup_usd.py --reorganize-only
```

`--force` rebuilds even if a config's build stamp already matches the pinned version (see Idempotency below). `--dry-run` validates prerequisites, the source checkout, and every argument passed to `build_usd.py` (via its own `-n` flag) **without compiling anything or touching the vendor directory** — use this first, or any time after changing `USD_VERSION` or the flags in `setup_usd.py`, before committing to a real build. `--reorganize-only` re-runs just the organize+validate steps against the existing `install-<config>/` output **without invoking `build_usd.py` at all** — use this to pick up a fix to `organize_vendor_tree`/`validate_installation` itself (see the UWP-DLL incident in Troubleshooting) without rebuilding anything that already compiled successfully; it fails per-config if that config's `install-<config>/` directory doesn't exist yet. Expect **well over an hour per configuration** for a real build the first time — OpenUSD and its dependencies (TBB at minimum) are not small, even with `--no-imaging --no-python --no-materialx`.

## What it does, step by step

1. **Checks prerequisites**: Python version, `git`, `cmake` (existence *and* version — see above), and the MSVC compiler environment (`cl.exe` + `VCToolsVersion`). Fails fast with an actionable message if any is missing, before touching the filesystem.
2. **Fetches source**: clones `USD_VERSION` (pinned in `usd_build_config.py`) with `--depth 1` into `intermediate/usd-build/src/`. If that directory already exists and is already at the pinned tag, this is skipped — re-running the script doesn't re-clone every time.
3. **Builds each requested config** by invoking OpenUSD's own `build_scripts/build_usd.py` with a minimal component selection (`--no-python --no-imaging --no-materialx --no-examples --no-tutorials --no-tools --no-usdview --build-monolithic`) and the CRT-matching flag, passed as `--cmake-build-args=-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL`/`MultiThreadedDebugDLL` so it applies to TBB's build too, not just USD's own (matching Cerberus's dynamic-CRT linkage). **Dynamic linking is used deliberately, not static** — it's `build_usd.py`'s default, better-tested on Windows, and static USD builds have documented plugin-discovery failures of their own; see `Cerberus/vendor/usd/README.md` for the trade-off. Output goes to `intermediate/usd-build/build-<config>/` and `install-<config>/` — scratch, never committed, kept separate from the vendored result per Adrian's instruction.
4. **Organizes the result** into `Cerberus/vendor/usd/`: headers to `include/` (copied once — identical across configs, whole-directory copy), `.lib`/`.dll` files from `install_dir`'s own top-level `bin/`/`lib/` (non-recursive — see the UWP-DLL incident below for why this matters) to `lib/<Config>/`/`bin/<Config>/`, and every `plugInfo.json`'s containing directory (searched for, not assumed at one fixed path — this varies by USD version/layout) to `resources/`, preserving their relative layout so in-plugin relative references still resolve.
5. **Validates** the result: headers present, at least one `usd*.lib` found, at least one `plugInfo.json` copied, and (via `dumpbin /dependents`) that no vendored DLL imports a UWP/"app" CRT DLL. This is still a file/dependency sanity check only — it does **not** compile or link anything. After this passes, regenerate the Premake workspace, build the engine/editor/runtime and validate USD import in the editor. The standalone smoke-test target has been removed.
6. **Writes a build stamp** (`Cerberus/vendor/usd/.build-stamp-<config>.json`) recording the version just built, so a second run with the same pinned version skips straight past that config.

## Idempotency

- Re-running with no changes: skips the clone (a marker file next to `intermediate/usd-build/src/`, written right after a successful clone, already records the pinned tag) and skips any config whose build stamp already matches `USD_VERSION`. Safe to re-run after an interrupted build or an interrupted clone — a clone that never finished never wrote its marker, so the next run cleanly re-clones instead of trusting a partial checkout.
- Bumping `USD_VERSION` in `usd_build_config.py`: the next run re-clones (the marker no longer matches the newly pinned tag) and rebuilds every config (stamps won't match the new version either).
- Deleting an existing checkout to re-clone it uses `tools/setup_common.py`'s `robust_rmtree`, not a plain `shutil.rmtree` — see Troubleshooting below for why this matters on Windows.
- `--force`: ignores stamps and rebuilds the requested config(s) regardless.
- `--dry-run`: never checked against or recorded in the build stamp either way — it's pure validation, repeatable any time.

## Logs

Every external command (`git clone`, each `build_usd.py` invocation) is logged in full to `intermediate/usd-build/logs/<timestamp>-<step>.log`. On failure, the script prints the exact log path — check that file first; the console only echoes lines that look like errors while the build runs.

## Troubleshooting

- **"cmake ... requires cmake 3.26+"**: see Prerequisites above — this was hit for real while validating this script (installed version was 3.24.0-rc2) and is a hard `build_usd.py` requirement on the pinned tag, not a guess. `pip install --upgrade cmake` is the quickest fix and doesn't touch anything system-wide.
- **"No active Visual Studio compiler environment detected"**: you're not running from an x64 Native Tools Command Prompt for VS 2022. Open that from the Start menu and re-run `py -3 tools/usd-build/setup_usd.py` from there — confirmed necessary directly (see Prerequisites above).
- **"git not found"**: install it and make sure it's on PATH for the shell you're running this in (a shell opened before installing won't see an updated PATH — open a new one).
- **Build fails partway through**: check the logged file the failure message points at. Re-running the script resumes from source fetch (which will skip, since the tag is already checked out) and re-attempts the build — `build_usd.py` has its own partial-build resumption for dependencies, but a from-scratch retry after a real failure is the safer default; delete `intermediate/usd-build/build-<config>/` first if you want a clean build directory.
- **Validation step fails after a build that looked like it succeeded**: this usually means `--build-monolithic`'s output library name, or the `plugInfo.json` location, don't match what `setup_usd.py` searches for. The CLI flags themselves are now verified against the pinned tag (see above), but the exact output filenames/layout past that point were not — they come from the general audit in `docs/tasks/done/T16-usd-import.md`, not a completed real build (blocked on the CMake version prerequisite above at the time of writing). Open an issue in your own notes about what the actual layout was and adjust `organize_vendor_tree`/`validate_installation` in `setup_usd.py` accordingly.
- **Link errors**: double-check the `CMAKE_MSVC_RUNTIME_LIBRARY` flag actually took effect (search the build log for `CMAKE_MSVC_RUNTIME_LIBRARY`, or check `intermediate/usd-build/build-<config>/**/CMakeCache.txt`) — a CRT mismatch between Cerberus and OpenUSD is the most likely cause of a build that compiles but fails to link or crashes at runtime.
- **"The code execution cannot proceed because MSVCP140_APP.dll was not found" (or any other `_APP.dll`) at runtime, after a clean compile and link.** This happened for real: classic Intel TBB's Windows redistributable bundles four prebuilt variants per library (`bin/{ia32,intel64}/{vc14,vc14_uwp}/`, all same filenames — `vc14_uwp` is the UWP/"Windows App" CRT, which a normal desktop machine doesn't have installed). An older version of `organize_vendor_tree` recursively globbed the whole install tree and could silently vendor the wrong variant if `build_usd.py`'s third-party download landed inside `install_dir` (the old default). Both are fixed now (`organize_vendor_tree` only looks at `install_dir`'s own top-level `bin/`/`lib/`; `--src` is redirected outside `install_dir`), and `validate_installation` now checks for this directly via `dumpbin`. If you still hit it: run `py -3 tools/usd-build/setup_usd.py --reorganize-only` first — if the affected config was already built correctly, this fixes it with **no rebuild**. Only investigate a real OpenUSD/TBB rebuild if `--reorganize-only` still fails validation afterward.
- **`PermissionError: [WinError 5] Access is denied` deleting a `.git/objects/pack/...` file during a re-fetch.** This happened for real in `tools/libtiff-build/setup_libtiff.py` (same deletion code path exists here too): git marks object files read-only on Windows, and a plain `shutil.rmtree` cannot remove a read-only file. Fixed by routing every checkout/vendor-tree deletion through `tools/setup_common.py`'s `robust_rmtree`, which clears the read-only attribute on whatever file fails and retries. If you still hit a permission error after pulling this fix, something external (another process, an open `Explorer` window, antivirus) likely has a handle on a file inside `intermediate/usd-build/` — close it and re-run.
