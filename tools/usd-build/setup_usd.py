#!/usr/bin/env python3
"""Fetch, build and vendor OpenUSD for Cerberus's T16 (OpenUSD import) task.

Adrian runs this script and performs the actual compilation himself, per
CLAUDE.md's Manual Implementation Workflow -- this file only automates what
would otherwise be repeated manual steps (clone, configure, build x2 configs,
copy outputs into Cerberus/vendor/usd/, sanity-check the result). It does not
touch premake5.lua or any Cerberus source file; that is the deliberately
separate next step, once this has produced real files to wire Premake against
(see Cerberus/vendor/usd/README.md).

Usage (from the repository root, PowerShell):

    py -3 tools/usd-build/setup_usd.py
    py -3 tools/usd-build/setup_usd.py --config Release
    py -3 tools/usd-build/setup_usd.py --force

Nothing in this script has been executed -- I (Claude) wrote it but did not
run it; CLAUDE.md reserves compiling/running expensive tools for Adrian. Read
it before running it, same as any script from outside your own hands.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

import usd_build_config as cfg

# setup_common.py lives one directory up (tools/), shared by all three
# dependency scripts (usd-build, libtiff-build, openexr-build). This
# script's own directory is already on sys.path (how `usd_build_config`
# above resolves when run as `py -3 tools/usd-build/setup_usd.py`), but the
# parent is not, by default.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import setup_common


# ---------------------------------------------------------------------------
# Logging / subprocess helpers
# ---------------------------------------------------------------------------

def _log_path(name: str) -> Path:
    cfg.LOG_DIR.mkdir(parents=True, exist_ok=True)
    timestamp = time.strftime("%Y%m%d-%H%M%S")
    return cfg.LOG_DIR / f"{timestamp}-{name}.log"


def run_logged(command, log_name: str, cwd: Path = None) -> None:
    """Runs `command`, streaming output to the console AND a log file.

    Raises RuntimeError with the log path on failure -- callers never need to
    repeat "check the log" themselves; the error message already says where.
    """
    log_file = _log_path(log_name)
    print(f"  -> {' '.join(str(c) for c in command)}")
    print(f"     (full output: {log_file})")

    with open(log_file, "w", encoding="utf-8", errors="replace") as handle:
        process = subprocess.Popen(
            command, cwd=str(cwd) if cwd else None,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        for line in process.stdout:
            handle.write(line)
            # Keep the console quiet-ish; the log file has everything.
            if any(marker in line for marker in ("error", "Error", "ERROR", "fatal")):
                print(f"     {line.rstrip()}")
        process.wait()

    if process.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {process.returncode}): {' '.join(str(c) for c in command)}\n"
            f"Full output: {log_file}"
        )


# ---------------------------------------------------------------------------
# Prerequisite checks
# ---------------------------------------------------------------------------

def check_prerequisites() -> None:
    print("Checking build prerequisites...")

    if sys.version_info < (3, 8):
        raise RuntimeError(
            f"Python 3.8+ required to drive build_usd.py; running {sys.version}. "
            "Install a newer Python 3 and re-run with that interpreter (py -3 ...)."
        )
    print(f"  Python {sys.version.split()[0]} - OK")

    git_path = shutil.which("git")
    if not git_path:
        raise RuntimeError("git not found on PATH. Install Git for Windows and re-run.")
    print(f"  git: {git_path} - OK")

    cmake_path = shutil.which("cmake")
    if not cmake_path:
        raise RuntimeError(
            "cmake not found on PATH. OpenUSD's own build (build_usd.py) requires it. "
            "Install CMake (and add it to PATH during install) and re-run."
        )
    cmake_version = _get_cmake_version(cmake_path)
    # build_usd.py itself hard-requires this (checked directly against the
    # pinned v25.08 checkout's build_scripts/build_usd.py, see
    # tools/usd-build/README.md) -- caught here too so a too-old CMake fails
    # in seconds, before the clone/build work below even starts.
    required_cmake_version = (3, 26)
    if cmake_version is None:
        print(f"  WARNING: could not determine cmake version from `cmake --version` output "
              f"-- continuing, build_usd.py will check this itself.")
    elif cmake_version < required_cmake_version:
        raise RuntimeError(
            f"cmake {'.'.join(str(v) for v in cmake_version)} found at {cmake_path}, but "
            f"OpenUSD {cfg.USD_VERSION} requires cmake "
            f"{'.'.join(str(v) for v in required_cmake_version)}+. Upgrade CMake "
            f"(e.g. `pip install --upgrade cmake`, or download from cmake.org) and re-run."
        )
    print(f"  cmake: {cmake_path} ({'.'.join(str(v) for v in cmake_version) if cmake_version else '?'}) - OK")

    # build_usd.py's own generator/architecture auto-detection (RunCMake in
    # build_scripts/build_usd.py) requires `cl.exe` on PATH AND the
    # VCToolsVersion environment variable -- the latter is set only inside a
    # Visual Studio Developer/Native Tools command prompt (via vcvarsall.bat).
    # Without it, IsVisualStudio2022OrGreater() etc. all return False and no
    # generator gets selected at all. Confirmed directly against the pinned
    # checkout: running outside such a prompt fails fast with
    # "C++ compiler not found", before anything else happens.
    if not shutil.which("cl") or not os.environ.get("VCToolsVersion"):
        raise RuntimeError(
            "No active Visual Studio compiler environment detected (cl.exe on PATH and "
            "VCToolsVersion both required). Run this script from inside an \"x64 Native "
            "Tools Command Prompt for VS 2022\" (Start menu), the same convention "
            "tools/gpu-stress/build_validator.cmd already uses -- a plain PowerShell/cmd "
            "window will not have these set."
        )
    print(f"  MSVC toolchain: cl.exe on PATH, VCToolsVersion={os.environ['VCToolsVersion']} - OK")

    print("Prerequisites OK.\n")


def _get_cmake_version(cmake_path: str):
    try:
        output = subprocess.check_output([cmake_path, "--version"], text=True)
    except (OSError, subprocess.CalledProcessError):
        return None
    match = re.search(r"(\d+)\.(\d+)", output)
    if not match:
        return None
    return tuple(int(group) for group in match.groups())


# ---------------------------------------------------------------------------
# Source fetch (idempotent: skip if already at the pinned tag)
# ---------------------------------------------------------------------------

def fetch_source(force: bool) -> None:
    marker = setup_common.CheckoutMarker(cfg.SRC_DIR)

    if cfg.SRC_DIR.exists() and not force and marker.matches(cfg.USD_VERSION):
        print(f"OpenUSD source already checked out at {cfg.USD_VERSION} ({cfg.SRC_DIR}) - skipping clone.\n")
        return

    if cfg.SRC_DIR.exists():
        print(
            f"OpenUSD source at {cfg.SRC_DIR} is missing its checkout marker, or not at the "
            f"pinned {cfg.USD_VERSION} (or --force was passed). Re-fetching."
        )
        marker.clear()
        setup_common.robust_rmtree(cfg.SRC_DIR)

    cfg.SCRATCH_ROOT.mkdir(parents=True, exist_ok=True)
    print(f"Cloning OpenUSD {cfg.USD_VERSION} into {cfg.SRC_DIR} ...")
    run_logged(
        ["git", "clone", "--branch", cfg.USD_VERSION, "--depth", "1",
         cfg.USD_GIT_URL, str(cfg.SRC_DIR)],
        "clone",
    )
    marker.record(cfg.USD_VERSION)
    print("Clone complete.\n")


# ---------------------------------------------------------------------------
# Build-stamp bookkeeping (idempotency across runs)
# ---------------------------------------------------------------------------

class BuildStamp:
    def __init__(self, config: str):
        self.path = cfg.build_stamp_path(config)

    def matches_pinned_version(self) -> bool:
        if not self.path.exists():
            return False
        try:
            data = json.loads(self.path.read_text())
        except (OSError, json.JSONDecodeError):
            return False
        return data.get("version") == cfg.USD_VERSION

    def write(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(
            {"version": cfg.USD_VERSION, "built_at": time.strftime("%Y-%m-%dT%H:%M:%S")},
            indent=2,
        ))


# ---------------------------------------------------------------------------
# Build one config via OpenUSD's own build_usd.py
# ---------------------------------------------------------------------------

def build_config(config: str, dry_run: bool) -> None:
    build_usd_py = cfg.SRC_DIR / "build_scripts" / "build_usd.py"
    if not build_usd_py.exists():
        raise RuntimeError(f"Expected {build_usd_py} to exist after cloning -- checkout may be broken.")

    install = cfg.install_dir(config)
    build = cfg.build_dir(config)

    # Every flag below was verified directly against the pinned v25.08
    # checkout's build_scripts/build_usd.py (its --help output and a real
    # -n/--dry_run invocation from inside an x64 Native Tools prompt) --
    # not assumed from other OpenUSD versions' documentation. Re-verify if
    # USD_VERSION is ever bumped; flag names have moved across releases.
    #
    # Dynamic (shared) linking is used deliberately, not static: it is
    # build_usd.py's default, it is the better-tested configuration on
    # Windows, and static USD builds have documented plugin-discovery
    # failures even after getting -DBUILD_SHARED_LIBS=OFF threaded through
    # correctly (see the README's link to the AOUSD forum thread). The
    # complexity static linking would add here is not worth it for an import
    # pipeline that is not performance-sensitive at load time.
    # --build-monolithic is "build-shared"'s sibling in the same mutually
    # exclusive group (SHARED_LIBS vs MONOLITHIC_LIB) -- both are dynamic;
    # monolithic only changes "many small shared libs" to "one combined
    # shared lib", independent of the static/dynamic choice above.
    #
    # CMAKE_MSVC_RUNTIME_LIBRARY must match Cerberus's own CRT linkage
    # (dynamic -- Cerberus/premake5.lua uses staticruntime "off"), or this
    # will fail to link, or worse, link but mismatch CRT heaps at runtime.
    # MultiThreadedDLL / MultiThreadedDebugDLL are CMake's names for /MD and
    # /MDd respectively. Passed via --cmake-build-args (applies to every
    # CMake-driven dependency build, TBB included) rather than
    # --build-args USD,... (which would only affect USD's own CMake
    # invocation and leave TBB on a possibly mismatched default runtime).
    # Built as a single "--flag=value" token deliberately: argparse treats a
    # separate "-D..." token as looking like another option and rejects it
    # with "expected one argument" -- confirmed by hitting that exact error
    # against the real script before switching to this form.
    runtime_library = "MultiThreadedDebugDLL" if config == "Debug" else "MultiThreadedDLL"

    command = [
        sys.executable, str(build_usd_py), str(install),
        "--build", str(build),
        "--src", str(cfg.THIRD_PARTY_SRC_DIR),
        "--build-variant", config.lower(),
        "--no-python",
        "--no-imaging",
        "--no-materialx",
        "--no-examples", "--no-tutorials", "--no-tools", "--no-usdview",
        "--build-monolithic",
        f"--cmake-build-args=-DCMAKE_MSVC_RUNTIME_LIBRARY={runtime_library}",
    ]
    if dry_run:
        command.append("-n")

    if dry_run:
        print(f"Validating arguments for {config} (dry run, no compilation)...")
    else:
        print(f"Building OpenUSD ({config}) -- this can take well over an hour. "
              f"Log: see console output below for the path.")
    run_logged(command, f"{'dry-run' if dry_run else 'build'}-{config.lower()}", cwd=cfg.SRC_DIR)
    print(f"{'Dry run' if dry_run else 'Build'} ({config}) complete.\n")


# ---------------------------------------------------------------------------
# Organize the build output into Cerberus/vendor/usd/
# ---------------------------------------------------------------------------

def organize_vendor_tree(config: str) -> None:
    install = cfg.install_dir(config)
    print(f"Organizing {config} output into {cfg.VENDOR_DIR} ...")

    # Headers: identical across configs (USD doesn't vary its public headers
    # by build variant), so only copy once. Safe to re-copy on a second
    # config's run -- it's an overwrite of identical content, not a problem.
    install_include = install / "include"
    if install_include.exists():
        setup_common.robust_rmtree(cfg.VENDOR_INCLUDE_DIR)
        shutil.copytree(install_include, cfg.VENDOR_INCLUDE_DIR)
    else:
        print(f"  WARNING: {install_include} not found -- headers not copied for {config}.")

    # Libraries (import libs for the dynamic build) and runtime DLLs.
    lib_dir = cfg.vendor_lib_dir(config)
    bin_dir = cfg.vendor_bin_dir(config)
    lib_dir.mkdir(parents=True, exist_ok=True)
    bin_dir.mkdir(parents=True, exist_ok=True)

    # Deliberately NOT install.rglob(...): build_usd.py's own install step
    # already places everything actually meant to be used at the top level
    # of install/bin and install/lib -- that is the full, correct output.
    # rglob-ing the whole install tree used to also match same-named files
    # still sitting in third-party packages' own raw downloaded layout
    # (e.g. TBB's redistributable ships bin/{ia32,intel64}/{vc14,vc14_uwp}/
    # each with their own tbb.dll), and shutil.copy2 would silently overwrite
    # the correct top-level copy with whichever same-named file glob visited
    # last -- confirmed directly: a vc14_uwp (UWP/"_APP" CRT) tbb.dll ended
    # up vendored in place of the real desktop one, breaking every consumer
    # at load time with "MSVCP140_APP.dll was not found". --src now points
    # outside install_dir (see usd_build_config.py) so this can't recur even
    # on a from-scratch build, but this non-recursive scan is the actual fix:
    # it is correct regardless of where third-party packages get unpacked.
    for source_subdir in (install / "bin", install / "lib"):
        if not source_subdir.exists():
            continue
        for found in source_subdir.glob("*.dll"):
            shutil.copy2(found, bin_dir / found.name)
        for found in source_subdir.glob("*.lib"):
            shutil.copy2(found, lib_dir / found.name)

    lib_count = len(list(lib_dir.glob("*.lib")))
    dll_count = len(list(bin_dir.glob("*.dll")))
    print(f"  Copied {lib_count} .lib file(s) to {lib_dir}")
    print(f"  Copied {dll_count} .dll file(s) to {bin_dir}")

    # Plugin resources (plugInfo.json + schema resources) -- the runtime
    # plugin-discovery piece. Location inside the install tree varies by USD
    # version/layout (commonly lib/usd/ or share/usd/); search for it rather
    # than assuming one path. Only needs doing once (not config-specific
    # content), same as headers.
    if not cfg.VENDOR_RESOURCES_DIR.exists():
        plug_info_files = list(install.rglob("plugInfo.json"))
        if not plug_info_files:
            print(f"  WARNING: no plugInfo.json found under {install} -- plugin discovery "
                  f"will not work. Investigate the install tree layout before trusting this build.")
        else:
            # Copy each plugInfo.json's containing directory, preserving the
            # install-relative layout, so relative resource references
            # inside each plugInfo.json still resolve correctly.
            cfg.VENDOR_RESOURCES_DIR.mkdir(parents=True, exist_ok=True)
            seen_dirs = set()
            for plug_info in plug_info_files:
                plugin_dir = plug_info.parent
                if plugin_dir in seen_dirs:
                    continue
                seen_dirs.add(plugin_dir)
                relative = plugin_dir.relative_to(install)
                destination = cfg.VENDOR_RESOURCES_DIR / relative
                shutil.copytree(plugin_dir, destination, dirs_exist_ok=True)
            print(f"  Copied {len(seen_dirs)} plugin resource director{'y' if len(seen_dirs) == 1 else 'ies'} "
                  f"to {cfg.VENDOR_RESOURCES_DIR}")

    print(f"Organize ({config}) complete.\n")


# ---------------------------------------------------------------------------
# Post-build sanity checks
# ---------------------------------------------------------------------------

def validate_installation(config: str) -> None:
    print(f"Validating {config} vendored output...")
    problems = []

    if not any(cfg.VENDOR_INCLUDE_DIR.glob("pxr/*")):
        problems.append(f"{cfg.VENDOR_INCLUDE_DIR} has no pxr/ subdirectory -- headers missing or wrong layout.")

    lib_dir = cfg.vendor_lib_dir(config)
    monolithic_candidates = list(lib_dir.glob("usd_ms*")) + list(lib_dir.glob("usd*"))
    if not monolithic_candidates:
        problems.append(f"No usd*.lib found under {lib_dir} -- build may have failed silently or "
                         f"--build-monolithic produced a different name than expected.")

    if not list(cfg.VENDOR_RESOURCES_DIR.rglob("plugInfo.json")) if cfg.VENDOR_RESOURCES_DIR.exists() else True:
        problems.append("No plugInfo.json under the vendored resources directory -- plugin "
                         "discovery will fail at runtime (this is the known pitfall from the README).")

    problems.extend(_check_vendored_dlls_are_desktop_builds(cfg.vendor_bin_dir(config)))

    if problems:
        print(f"  Validation FAILED for {config}:")
        for problem in problems:
            print(f"    - {problem}")
        raise RuntimeError(f"{config} vendored output failed validation -- see above. Not marking it built.")

    print(f"  {config}: headers present, a usd*.lib found, plugin resources present, no "
          f"UWP-targeted DLL imports detected. Looks sane.")
    print("  NOTE: this still does not compile or link anything against the vendored output. "
          "Build the engine and validate USD import in the editor after setup.\n")


def _check_vendored_dlls_are_desktop_builds(bin_dir: Path) -> list:
    """Flags any vendored DLL that imports a UWP/"_APP"-suffixed CRT DLL.

    Added after a real incident: a prebuilt third-party dependency's package
    bundled both desktop and UWP variants under the same filename in
    different subdirectories, and a since-fixed bug in organize_vendor_tree
    vendored the UWP one. That one fails at load time with e.g. "MSVCP140_APP
    .dll was not found" on an ordinary desktop machine, which has no reason
    to carry the UWP CRT. Uses dumpbin (already required -- see
    check_prerequisites) rather than re-deriving import tables by hand.
    """
    dumpbin_path = shutil.which("dumpbin")
    if not dumpbin_path:
        return [f"Could not run dumpbin to check {bin_dir} for UWP-targeted imports "
                f"(dumpbin not found) -- skipped, not confirmed clean."]

    problems = []
    for dll_path in sorted(bin_dir.glob("*.dll")):
        try:
            output = subprocess.check_output([dumpbin_path, "/dependents", str(dll_path)], text=True)
        except (OSError, subprocess.CalledProcessError) as error:
            problems.append(f"dumpbin failed on {dll_path}: {error}")
            continue

        uwp_imports = [line.strip() for line in output.splitlines()
                       if "_app.dll" in line.lower() or "winrt" in line.lower()]
        if uwp_imports:
            problems.append(f"{dll_path} imports what looks like the UWP/app CRT, not the "
                             f"desktop one: {', '.join(uwp_imports)}")
    return problems


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", choices=("Debug", "Release", "both"), default="both",
                         help="Which configuration(s) to build. Default: both.")
    parser.add_argument("--force", action="store_true",
                         help="Rebuild even if a config's build stamp already matches the pinned version.")
    parser.add_argument("--dry-run", action="store_true",
                         help="Validate arguments and environment via build_usd.py's own -n flag, "
                              "without compiling anything or touching the vendor directory.")
    parser.add_argument("--reorganize-only", action="store_true",
                         help="Re-run only the organize+validate steps against the existing "
                              "intermediate/usd-build/install-<config>/ output, without invoking "
                              "build_usd.py at all. For fixing a bad copy (e.g. the wrong DLL "
                              "variant got vendored) without rebuilding anything that already "
                              "compiled successfully. Fails if a config's install directory "
                              "doesn't exist yet -- that config needs a real build first.")
    args = parser.parse_args()

    configs = cfg.CONFIGS if args.config == "both" else (args.config,)

    print(f"OpenUSD setup for Cerberus -- pinned version {cfg.USD_VERSION}")
    print(f"Scratch directory: {cfg.SCRATCH_ROOT}")
    print(f"Vendor directory:  {cfg.VENDOR_DIR}\n")

    try:
        if args.reorganize_only:
            for config in configs:
                if not cfg.install_dir(config).exists():
                    raise RuntimeError(
                        f"--reorganize-only requested for {config}, but "
                        f"{cfg.install_dir(config)} doesn't exist -- that config has never been "
                        f"built. Run without --reorganize-only first."
                    )
                organize_vendor_tree(config)
                validate_installation(config)
                BuildStamp(config).write()
                print(f"{config}: re-organized and re-validated from the existing install "
                      f"directory, nothing recompiled.\n")
        else:
            check_prerequisites()
            fetch_source(force=args.force)

            for config in configs:
                stamp = BuildStamp(config)
                if not args.dry_run and stamp.matches_pinned_version() and not args.force:
                    print(f"{config}: build stamp already matches {cfg.USD_VERSION} -- skipping "
                          f"(use --force to rebuild anyway, or --reorganize-only to just "
                          f"re-copy from the existing build).\n")
                    continue

                build_config(config, dry_run=args.dry_run)
                if args.dry_run:
                    continue
                organize_vendor_tree(config)
                validate_installation(config)
                stamp.write()
                print(f"{config}: done, build stamp written to {stamp.path}\n")

    except RuntimeError as error:
        print(f"\nFAILED: {error}", file=sys.stderr)
        return 1

    if args.dry_run:
        print("Dry run passed for all requested configurations -- arguments and environment look "
              "sane. Re-run without --dry-run to actually build.")
        return 0

    print("All requested configurations are built and vendored.")
    print(f"Local SDK ready at {cfg.VENDOR_DIR}. Regenerate the Premake workspace, "
          "build the engine and validate USD import in the editor.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
