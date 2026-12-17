#!/usr/bin/env python3
"""Fetch, build and vendor OpenEXR (+ Imath) for Cerberus's Stage 1 EXR
texture import support.

Adrian runs this script and performs the actual compilation himself, per
CLAUDE.md's Manual Implementation Workflow -- this file only automates what
would otherwise be repeated manual steps (clone x2, configure+build Imath,
configure+build OpenEXR against that Imath, copy outputs into
Cerberus/vendor/openexr/, sanity-check the result). It does not touch
premake5.lua or any Cerberus source file; that is a deliberately separate
later step, once this has produced real files to wire Premake against (see
Cerberus/vendor/openexr/README.md), and once Cerberus/src/Asset/Assets/
TextureAsset.cpp's own EXR decode branch is reviewed independently (Adrian's
explicit request to keep dependency setup separate from decoder changes).

Nothing in this script has been executed -- I (Claude) wrote it but did not
run it; CLAUDE.md reserves compiling/running expensive tools for Adrian. Read
it before running it, same as any script from outside your own hands.

Why OpenEXR and not tinyexr: tinyexr does not support DWAA/DWAB compression,
and the actual Jungle Ruins EXR files (palm_bark_nor_gl_4k.exr,
palm_bark_rough_4k.exr) use DWAA -- confirmed directly from their headers,
not assumed. OpenEXR 3.4+ also bundles its own internal libdeflate for the
Deflate-family codecs, so (unlike libtiff) it needs no external zlib -- see
openexr_build_config.py's module docstring.

IMPORTANT -- CMake option names below were verified against OpenEXR's
published install docs and CHANGES file, NOT against a real `cmake -LH` run
(I was not able to run CMake myself). Run with --dry-run first (configure
only, no build) and check the printed output for a "Manually-specified
variables were not used by the project" warning -- that means an option name
below is wrong for the pinned version and needs fixing against the project's
actual CMakeLists.txt before a real build.

Usage (from the repository root, PowerShell):

    py -3 tools/openexr-build/setup_openexr.py
    py -3 tools/openexr-build/setup_openexr.py --config Release
    py -3 tools/openexr-build/setup_openexr.py --dry-run
    py -3 tools/openexr-build/setup_openexr.py --force
"""

import argparse
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path

import openexr_build_config as cfg

# setup_common.py lives one directory up (tools/), shared by all three
# dependency scripts (usd-build, libtiff-build, openexr-build). This
# script's own directory is already on sys.path (how `openexr_build_config`
# above resolves when run as `py -3 tools/openexr-build/setup_openexr.py`),
# but the parent is not, by default.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import setup_common


# ---------------------------------------------------------------------------
# Logging / subprocess helpers (mirrors tools/libtiff-build/setup_libtiff.py)
# ---------------------------------------------------------------------------

def _log_path(name: str) -> Path:
    cfg.LOG_DIR.mkdir(parents=True, exist_ok=True)
    timestamp = time.strftime("%Y%m%d-%H%M%S")
    return cfg.LOG_DIR / f"{timestamp}-{name}.log"


def run_logged(command, log_name: str, cwd: Path = None) -> str:
    log_file = _log_path(log_name)
    print(f"  -> {' '.join(str(c) for c in command)}")
    print(f"     (full output: {log_file})")

    captured = []
    with open(log_file, "w", encoding="utf-8", errors="replace") as handle:
        process = subprocess.Popen(
            command, cwd=str(cwd) if cwd else None,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        for line in process.stdout:
            handle.write(line)
            captured.append(line)
            if any(marker in line for marker in ("error", "Error", "ERROR", "fatal", "Manually-specified")):
                print(f"     {line.rstrip()}")
        process.wait()

    if process.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {process.returncode}): {' '.join(str(c) for c in command)}\n"
            f"Full output: {log_file}"
        )
    return "".join(captured)


def _check_for_unused_cmake_variables(output: str, context: str) -> None:
    if "Manually-specified variables were not used by the project" in output:
        print(f"\n  *** WARNING ({context}): CMake reported unused -D variables -- "
              f"one of this script's option names likely does not match the pinned "
              f"version's actual CMakeLists.txt. Check the log above/the full log file "
              f"for which variable(s), then fix setup_openexr.py before trusting this build. ***\n")


# ---------------------------------------------------------------------------
# Prerequisite checks
# ---------------------------------------------------------------------------

def check_prerequisites() -> None:
    print("Checking build prerequisites...")

    if sys.version_info < (3, 8):
        raise RuntimeError(f"Python 3.8+ required; running {sys.version}.")
    print(f"  Python {sys.version.split()[0]} - OK")

    git_path = shutil.which("git")
    if not git_path:
        raise RuntimeError("git not found on PATH. Install Git for Windows and re-run.")
    print(f"  git: {git_path} - OK")

    cmake_path = shutil.which("cmake")
    if not cmake_path:
        raise RuntimeError("cmake not found on PATH. Install CMake and re-run.")
    print(f"  cmake: {cmake_path} - OK")

    import os
    if not shutil.which("cl") or not os.environ.get("VCToolsVersion"):
        print("  WARNING: no active Visual Studio compiler environment detected "
              "(cl.exe on PATH and VCToolsVersion both expected). If configure fails "
              "to find a compiler, run this from an \"x64 Native Tools Command Prompt "
              "for VS 2022\" instead, same convention tools/usd-build/ already uses.")
    else:
        print(f"  MSVC toolchain: cl.exe on PATH, VCToolsVersion={os.environ['VCToolsVersion']} - OK")

    print("Prerequisites OK.\n")


# ---------------------------------------------------------------------------
# Source fetch (idempotent: skip if already at the pinned tag)
# ---------------------------------------------------------------------------

def fetch_source(url: str, tag: str, dest: Path, label: str, force: bool) -> None:
    marker = setup_common.CheckoutMarker(dest)

    if dest.exists() and not force and marker.matches(tag):
        print(f"{label} source already checked out at {tag} ({dest}) - skipping clone.\n")
        return

    if dest.exists():
        print(f"{label} source at {dest} is missing its checkout marker, or not at the pinned "
              f"{tag} (or --force was passed). Re-fetching.")
        marker.clear()
        setup_common.robust_rmtree(dest)

    dest.parent.mkdir(parents=True, exist_ok=True)
    print(f"Cloning {label} {tag} into {dest} ...")
    run_logged(["git", "clone", "--branch", tag, "--depth", "1", url, str(dest)],
               f"clone-{label.lower()}")
    marker.record(tag)
    print(f"{label} clone complete.\n")


# ---------------------------------------------------------------------------
# Build-stamp bookkeeping (idempotency across runs)
# ---------------------------------------------------------------------------

class BuildStamp:
    def __init__(self, config: str):
        self.path = cfg.build_stamp_path(config)

    def matches_pinned_versions(self) -> bool:
        if not self.path.exists():
            return False
        try:
            data = json.loads(self.path.read_text())
        except (OSError, json.JSONDecodeError):
            return False
        return (data.get("openexr_version") == cfg.OPENEXR_VERSION
                and data.get("imath_version") == cfg.IMATH_VERSION)

    def write(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(
            {
                "openexr_version": cfg.OPENEXR_VERSION,
                "imath_version": cfg.IMATH_VERSION,
                "built_at": time.strftime("%Y-%m-%dT%H:%M:%S"),
            },
            indent=2,
        ))


# ---------------------------------------------------------------------------
# Generic CMake configure+build+install helper
# ---------------------------------------------------------------------------

def _runtime_library(config: str) -> str:
    # Matches Cerberus's own dynamic-CRT linkage, same reasoning as
    # tools/usd-build/setup_usd.py and tools/libtiff-build/setup_libtiff.py.
    return "MultiThreadedDebugDLL" if config == "Debug" else "MultiThreadedDLL"


def cmake_configure_and_build(source_dir: Path, build_dir: Path, install_dir: Path,
                               config: str, extra_args: list, dry_run: bool, log_label: str) -> None:
    build_dir.mkdir(parents=True, exist_ok=True)
    command = [
        "cmake", "-S", str(source_dir), "-B", str(build_dir),
        f"-DCMAKE_INSTALL_PREFIX={install_dir}",
        f"-DCMAKE_BUILD_TYPE={config}",
        f"-DCMAKE_MSVC_RUNTIME_LIBRARY={_runtime_library(config)}",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DBUILD_TESTING=OFF",
    ] + extra_args

    output = run_logged(command, f"{log_label}-configure-{config.lower()}")
    _check_for_unused_cmake_variables(output, f"{log_label} configure ({config})")

    if dry_run:
        print(f"  Dry run: configure only for {log_label} ({config}); not building.\n")
        return

    run_logged(["cmake", "--build", str(build_dir), "--config", config, "--parallel"],
                f"{log_label}-build-{config.lower()}")
    run_logged(["cmake", "--install", str(build_dir), "--config", config],
                f"{log_label}-install-{config.lower()}")
    print(f"  {log_label} ({config}): built and installed to {install_dir}\n")


# ---------------------------------------------------------------------------
# Imath
# ---------------------------------------------------------------------------

def build_imath(config: str, dry_run: bool) -> None:
    print(f"Building Imath {cfg.IMATH_VERSION} ({config})...")
    # Confirmed against the real v3.2.1 CMakeLists.txt: Python bindings are
    # gated behind `if (PYTHON) add_subdirectory(src/python)`, and PYTHON
    # defaults OFF with no flag passed at all -- so they are never built
    # here regardless. An earlier version of this script passed a
    # nonexistent IMATH_BUILD_PYTHON=OFF (harmless no-op, removed).
    extra_args = [
        "-DIMATH_INSTALL_PKG_CONFIG=OFF",
        "-DBUILD_SHARED_LIBS=OFF",
    ]
    cmake_configure_and_build(
        cfg.IMATH_SRC_DIR, cfg.imath_build_dir(config), cfg.imath_install_dir(config),
        config, extra_args, dry_run, "imath")


# ---------------------------------------------------------------------------
# OpenEXR
# ---------------------------------------------------------------------------

def build_openexr(config: str, dry_run: bool) -> None:
    print(f"Building OpenEXR {cfg.OPENEXR_VERSION} ({config})...")
    imath_install = cfg.imath_install_dir(config)

    # Point OpenEXR's CMake at the Imath we just built, rather than letting
    # it FetchContent its own copy -- keeps the pinned Imath version explicit
    # and reviewable in this repo instead of implicit in OpenEXR's own
    # CMakeLists.txt, and avoids a mid-build network fetch.
    #
    # OPENEXR_USE_INTERNAL_DEFLATE=ON: use OpenEXR's own bundled libdeflate
    # for Deflate-family compression (ZIP/ZIPS/PXR24) instead of linking an
    # external zlib. DWAA/DWAB are implemented directly in OpenEXR's own
    # ImfDwaCompressor, not via this flag -- this flag only concerns the
    # plain Deflate codecs. This is the reason OpenEXR needs no zlib here,
    # unlike libtiff.
    #
    # OPENEXR_BUILD_TOOLS/OPENEXR_BUILD_EXAMPLES: no command-line tools or
    # example programs -- TextureAsset.cpp only needs the library + headers.
    # OPENEXR_BUILD_EXAMPLES is the real name, confirmed against the actual
    # v3.4.4 cmake/OpenEXRSetup.cmake; an earlier version of this script
    # passed the nonexistent OPENEXR_INSTALL_EXAMPLES (harmless no-op).
    extra_args = [
        f"-DImath_DIR={imath_install / 'lib' / 'cmake' / 'Imath'}",
        "-DOPENEXR_USE_INTERNAL_DEFLATE=ON",
        "-DOPENEXR_BUILD_TOOLS=OFF",
        "-DOPENEXR_INSTALL_TOOLS=OFF",
        "-DOPENEXR_BUILD_EXAMPLES=OFF",
        "-DOPENEXR_INSTALL_PKG_CONFIG=OFF",
    ]
    cmake_configure_and_build(
        cfg.OPENEXR_SRC_DIR, cfg.openexr_build_dir(config), cfg.openexr_install_dir(config),
        config, extra_args, dry_run, "openexr")


# ---------------------------------------------------------------------------
# Organize the build output into Cerberus/vendor/openexr/
# ---------------------------------------------------------------------------

def copy_licenses(config: str) -> None:
    """Copies each dependency's license file into the vendor tree, verbatim
    from its pinned source checkout. Adrian's explicit requirement: pinned
    dependencies must carry their license alongside the vendored binaries,
    not rely on someone remembering to do this by hand later.

    Takes `config` because OpenJPH isn't a checkout this script controls --
    OpenEXR 3.4.4's own CMakeLists.txt unconditionally FetchContents it
    (there is no disable flag in this OpenEXR version; OPENEXR_FORCE_INTERNAL_OPENJPH
    only picks internal vs. external, not whether OpenJPH is used at all),
    landing it under the per-config build directory's own _deps/, not under
    a path this script's own config constants know about independent of config.
    """
    licenses_dir = cfg.VENDOR_DIR / "licenses"
    licenses_dir.mkdir(parents=True, exist_ok=True)
    openjph_src = cfg.openexr_build_dir(config) / "_deps" / "openjph-src"
    candidates = {
        "openexr": [cfg.OPENEXR_SRC_DIR / "LICENSE.md", cfg.OPENEXR_SRC_DIR / "LICENSE"],
        "imath": [cfg.IMATH_SRC_DIR / "LICENSE.md", cfg.IMATH_SRC_DIR / "LICENSE"],
        "openjph": [openjph_src / "LICENSE", openjph_src / "LICENSE.md"],
    }
    for name, paths in candidates.items():
        found = next((p for p in paths if p.exists()), None)
        if found is None:
            print(f"  WARNING: no license file found for {name} (checked {[str(p) for p in paths]}) -- "
                  f"copy it in manually before distributing a build that includes {name}.")
            continue
        shutil.copy2(found, licenses_dir / f"{name}-{found.name}")
    print(f"  License files copied to {licenses_dir}")


def organize_vendor_tree(config: str) -> None:
    openexr_install = cfg.openexr_install_dir(config)
    imath_install = cfg.imath_install_dir(config)
    print(f"Organizing {config} output into {cfg.VENDOR_DIR} ...")
    copy_licenses(config)

    # Headers: OpenEXR's own public headers AND Imath's (OpenEXR's headers
    # include Imath headers directly, e.g. ImfHeader.h uses Imath::Box2i).
    # Identical across configs, copy once.
    setup_common.robust_rmtree(cfg.VENDOR_INCLUDE_DIR)
    cfg.VENDOR_INCLUDE_DIR.mkdir(parents=True, exist_ok=True)
    copied_any_headers = False
    for install_dir in (openexr_install, imath_install):
        install_include = install_dir / "include"
        if install_include.exists():
            shutil.copytree(install_include, cfg.VENDOR_INCLUDE_DIR, dirs_exist_ok=True)
            copied_any_headers = True
    if not copied_any_headers:
        print(f"  WARNING: no include/ directory found under either install tree for {config}.")

    # Libraries: OpenEXR's static libs (Iex, IlmThread, OpenEXR, OpenEXRCore,
    # OpenEXRUtil -- exact set depends on the pinned version, copy whatever
    # is actually produced rather than hardcoding names) AND Imath's static
    # lib. Non-recursive glob from each install's own top-level lib/, same
    # precedent as tools/usd-build/ and tools/libtiff-build/.
    lib_dir = cfg.vendor_lib_dir(config)
    lib_dir.mkdir(parents=True, exist_ok=True)
    copied = []
    for install_dir in (openexr_install, imath_install):
        source_lib = install_dir / "lib"
        if not source_lib.exists():
            continue
        for found in source_lib.glob("*.lib"):
            shutil.copy2(found, lib_dir / found.name)
            copied.append(found.name)

    print(f"  Copied {len(copied)} .lib file(s) to {lib_dir}: {copied}")
    print(f"Organize ({config}) complete.\n")


# ---------------------------------------------------------------------------
# Post-build sanity checks
# ---------------------------------------------------------------------------

def validate_installation(config: str) -> None:
    print(f"Validating {config} vendored output...")
    problems = []

    if not any(cfg.VENDOR_INCLUDE_DIR.glob("OpenEXR/ImfHeader.h")) and not any(cfg.VENDOR_INCLUDE_DIR.rglob("ImfHeader.h")):
        problems.append(f"ImfHeader.h not found anywhere under {cfg.VENDOR_INCLUDE_DIR} -- OpenEXR headers missing or wrong layout.")
    if not any(cfg.VENDOR_INCLUDE_DIR.rglob("ImathBox.h")):
        problems.append(f"ImathBox.h not found anywhere under {cfg.VENDOR_INCLUDE_DIR} -- Imath headers missing or wrong layout.")

    lib_dir = cfg.vendor_lib_dir(config)
    lib_names = [p.name.lower() for p in lib_dir.glob("*.lib")] if lib_dir.exists() else []
    if not any("exr" in name for name in lib_names):
        problems.append(f"No *exr*.lib found under {lib_dir} -- OpenEXR build may have failed or used an unexpected output name.")
    if not any("imath" in name for name in lib_names):
        problems.append(f"No *imath*.lib found under {lib_dir} -- Imath build may have failed or used an unexpected output name.")

    if problems:
        print(f"  Validation FAILED for {config}:")
        for problem in problems:
            print(f"    - {problem}")
        raise RuntimeError(f"{config} vendored output failed validation -- see above. Not marking it built.")

    print(f"  {config}: headers present, library files found: {lib_names}. Looks sane.")
    print("  NOTE: this still does not compile or link anything against the vendored output, and does "
          "not confirm DWAA decoding actually works. Premake wiring and TextureAsset.cpp's EXR decode "
          "branch are separate, later steps.\n")


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", choices=("Debug", "Release", "both"), default="both",
                         help="Which configuration(s) to build. Default: both.")
    parser.add_argument("--force", action="store_true",
                         help="Rebuild even if a config's build stamp already matches the pinned versions.")
    parser.add_argument("--dry-run", action="store_true",
                         help="Run CMake configure only (Imath then OpenEXR) for each requested config, "
                              "without building, installing, or touching the vendor directory. Check the "
                              "printed output for a 'Manually-specified variables were not used' warning "
                              "before trusting any option name in this script.")
    args = parser.parse_args()

    configs = cfg.CONFIGS if args.config == "both" else (args.config,)

    print(f"OpenEXR setup for Cerberus -- pinned OpenEXR {cfg.OPENEXR_VERSION}, Imath {cfg.IMATH_VERSION}")
    print(f"Scratch directory: {cfg.SCRATCH_ROOT}")
    print(f"Vendor directory:  {cfg.VENDOR_DIR}\n")

    try:
        check_prerequisites()
        fetch_source(cfg.IMATH_GIT_URL, cfg.IMATH_VERSION, cfg.IMATH_SRC_DIR, "Imath", force=args.force)
        fetch_source(cfg.OPENEXR_GIT_URL, cfg.OPENEXR_VERSION, cfg.OPENEXR_SRC_DIR, "OpenEXR", force=args.force)

        for config in configs:
            stamp = BuildStamp(config)
            if not args.dry_run and stamp.matches_pinned_versions() and not args.force:
                print(f"{config}: build stamp already matches OpenEXR {cfg.OPENEXR_VERSION} / "
                      f"Imath {cfg.IMATH_VERSION} -- skipping (use --force to rebuild anyway).\n")
                continue

            build_imath(config, dry_run=args.dry_run)
            build_openexr(config, dry_run=args.dry_run)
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
        print("Dry run passed for all requested configurations (configure step only) -- check the logs "
              "for any 'Manually-specified variables were not used' warning before a real build.")
        return 0

    print("All requested configurations are built and vendored.")
    print(f"Local libs ready at {cfg.VENDOR_DIR}. Premake wiring and TextureAsset.cpp's EXR decode "
          "branch are separate, later steps.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
