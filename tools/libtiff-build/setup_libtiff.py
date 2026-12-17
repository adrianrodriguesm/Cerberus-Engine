#!/usr/bin/env python3
"""Fetch, build and vendor libtiff (+ a private static zlib) for Cerberus's
Stage 1 TIFF texture import support.

Adrian runs this script and performs the actual compilation himself, per
CLAUDE.md's Manual Implementation Workflow -- this file only automates what
would otherwise be repeated manual steps (clone x2, configure+build zlib,
configure+build libtiff against that zlib, copy outputs into
Cerberus/vendor/libtiff/, sanity-check the result). It does not touch
premake5.lua or any Cerberus source file; that is a deliberately separate
later step, once this has produced real files to wire Premake against (see
Cerberus/vendor/libtiff/README.md), and once Cerberus/src/Asset/Assets/
TextureAsset.cpp's own TIFF decode branch is reviewed independently (Adrian's
explicit request to keep dependency setup separate from decoder changes).

Nothing in this script has been executed -- I (Claude) wrote it but did not
run it; CLAUDE.md reserves compiling/running expensive tools for Adrian. Read
it before running it, same as any script from outside your own hands.

Codec scope (see Cerberus/vendor/libtiff/README.md for the full rationale):
libtiff is built with only Deflate/ZIP (via the private zlib below) and LZW
(built into libtiff itself, no external dependency, patent-free) enabled.
JPEG-in-TIFF, WebP, Zstd, LZMA, JBIG and LERC codecs are explicitly disabled --
not because they can never be needed, but because enabling them would pull in
further third-party dependencies nothing in this repository currently
requires. A TIFF using a disabled codec fails loudly at decode time (see
TextureAsset.cpp's TIFF branch), not silently.

IMPORTANT -- CMake option names below were verified against each project's
published documentation and CHANGES/README files, NOT against a real
`cmake -LH` run (I was not able to run CMake myself). Run with --dry-run
first (configure only, no build) and check the printed CMake output for a
"Manually-specified variables were not used by the project" warning -- that
means an option name below is wrong for the pinned version and needs fixing
against that project's actual CMakeLists.txt before a real build.

Usage (from the repository root, PowerShell):

    py -3 tools/libtiff-build/setup_libtiff.py
    py -3 tools/libtiff-build/setup_libtiff.py --config Release
    py -3 tools/libtiff-build/setup_libtiff.py --dry-run
    py -3 tools/libtiff-build/setup_libtiff.py --force
"""

import argparse
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path

import libtiff_build_config as cfg

# setup_common.py lives one directory up (tools/), shared by all three
# dependency scripts (usd-build, libtiff-build, openexr-build). This
# script's own directory is already on sys.path (how `libtiff_build_config`
# above resolves when run as `py -3 tools/libtiff-build/setup_libtiff.py`),
# but the parent is not, by default.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import setup_common


# ---------------------------------------------------------------------------
# Logging / subprocess helpers (mirrors tools/usd-build/setup_usd.py)
# ---------------------------------------------------------------------------

def _log_path(name: str) -> Path:
    cfg.LOG_DIR.mkdir(parents=True, exist_ok=True)
    timestamp = time.strftime("%Y%m%d-%H%M%S")
    return cfg.LOG_DIR / f"{timestamp}-{name}.log"


def run_logged(command, log_name: str, cwd: Path = None) -> str:
    """Runs `command`, streaming output to the console AND a log file.

    Returns the full captured output (so callers can scan it for CMake
    warnings, e.g. the "variables were not used" check in configure_cmake).
    Raises RuntimeError with the log path on a nonzero exit.
    """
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
    """CMake prints this verbatim when a -D option name doesn't match any
    variable the project actually declares -- the single most useful signal
    that one of this script's option names is wrong for the pinned version.
    Not fatal by itself (unused-variable warnings can be noise in some
    projects), but always surfaced loudly so it isn't missed in a long log.
    """
    if "Manually-specified variables were not used by the project" in output:
        print(f"\n  *** WARNING ({context}): CMake reported unused -D variables -- "
              f"one of this script's option names likely does not match the pinned "
              f"version's actual CMakeLists.txt. Check the log above/the full log file "
              f"for which variable(s), then fix setup_libtiff.py before trusting this build. ***\n")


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

    # Same reasoning as tools/usd-build/setup_usd.py's check: CMake's Visual
    # Studio generator can usually find MSVC on its own without an active
    # Developer Command Prompt, but running from inside one removes any doubt
    # and matches this repository's established convention for these scripts.
    import os
    if not shutil.which("cl") or not os.environ.get("VCToolsVersion"):
        print("  WARNING: no active Visual Studio compiler environment detected "
              "(cl.exe on PATH and VCToolsVersion both expected). This has worked "
              "for plain CMake+Ninja/VS-generator projects without it, unlike "
              "build_usd.py which hard-requires it -- but if configure fails to find "
              "a compiler, run this from an \"x64 Native Tools Command Prompt for "
              "VS 2022\" instead, same convention tools/usd-build/ already uses.")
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
        return (data.get("libtiff_version") == cfg.LIBTIFF_VERSION
                and data.get("zlib_version") == cfg.ZLIB_VERSION)

    def write(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(
            {
                "libtiff_version": cfg.LIBTIFF_VERSION,
                "zlib_version": cfg.ZLIB_VERSION,
                "built_at": time.strftime("%Y-%m-%dT%H:%M:%S"),
            },
            indent=2,
        ))


# ---------------------------------------------------------------------------
# Generic CMake configure+build+install helper
# ---------------------------------------------------------------------------

def _runtime_library(config: str) -> str:
    # Matches Cerberus's own dynamic-CRT linkage (premake5.lua's
    # staticruntime "off") -- same reasoning as tools/usd-build/setup_usd.py.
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
# zlib (private dependency of libtiff only -- see module docstring / README)
# ---------------------------------------------------------------------------

def build_zlib(config: str, dry_run: bool) -> None:
    print(f"Building zlib {cfg.ZLIB_VERSION} ({config}) as a private libtiff dependency...")
    # ZLIB_BUILD_SHARED/ZLIB_BUILD_STATIC/ZLIB_BUILD_TESTING confirmed
    # against the real v1.4 CMakeLists.txt. There is no separate
    # ZLIB_BUILD_EXAMPLES in this version -- ZLIB_BUILD_TESTING's own
    # description is "Enable Zlib Examples as tests", i.e. it already
    # covers both; an earlier version of this script passed a nonexistent
    # ZLIB_BUILD_EXAMPLES=OFF (harmless no-op, removed).
    extra_args = [
        "-DZLIB_BUILD_SHARED=OFF",
        "-DZLIB_BUILD_STATIC=ON",
        "-DZLIB_BUILD_TESTING=OFF",
    ]
    cmake_configure_and_build(
        cfg.ZLIB_SRC_DIR, cfg.zlib_build_dir(config), cfg.zlib_install_dir(config),
        config, extra_args, dry_run, "zlib")


# ---------------------------------------------------------------------------
# libtiff
# ---------------------------------------------------------------------------

def build_libtiff(config: str, dry_run: bool) -> None:
    print(f"Building libtiff {cfg.LIBTIFF_VERSION} ({config})...")
    zlib_install = cfg.zlib_install_dir(config)
    zlib_include = zlib_install / "include"
    # zlib v1.4's actual static-lib output is "libzs[d].lib" (confirmed
    # against a real build, not "zlibstatic[d].lib" as zlib's own docs
    # elsewhere suggest for some other version) -- kept as the first
    # candidate, with older-documented names as fallbacks, then a glob as a
    # last resort, rather than hardcoding one guess silently.
    zlib_lib_dir = zlib_install / "lib"
    candidate_names = (
        ["libzsd.lib", "zlibstaticd.lib", "zlibstatic.lib"] if config == "Debug"
        else ["libzs.lib", "zlibstatic.lib", "zlib.lib"]
    )
    zlib_lib = next((zlib_lib_dir / name for name in candidate_names if (zlib_lib_dir / name).exists()), None)
    if zlib_lib is None and not dry_run:
        found = list(zlib_lib_dir.glob("*.lib")) if zlib_lib_dir.exists() else []
        if len(found) == 1:
            zlib_lib = found[0]
            print(f"  NOTE: expected zlib lib name not found; using the only .lib present: {zlib_lib.name}")
        else:
            raise RuntimeError(
                f"Could not locate the zlib static library under {zlib_lib_dir} "
                f"(looked for {candidate_names}, found {[f.name for f in found]}). "
                f"Build zlib first (this script does that automatically unless --libtiff-only "
                f"was passed), or inspect {zlib_lib_dir} directly and fix the candidate list above."
            )

    # Codec scope: only Deflate (via the zlib above) and LZW (built into
    # libtiff itself) stay enabled. See module docstring for why. Every
    # option name below was confirmed against the real v4.7.1 source tree's
    # own CMakeLists.txt/cmake/*.cmake -- "cxx" (no hyphen) was wrong in an
    # earlier version of this script and built tiffxx[d].lib anyway; fixed
    # to "tiff-cxx", the name libtiff's cmake/CXXLibrary.cmake actually
    # declares.
    extra_args = [
        f"-DZLIB_INCLUDE_DIR={zlib_include}",
    ] + ([f"-DZLIB_LIBRARY={zlib_lib}"] if zlib_lib else []) + [
        "-Dzlib=ON",
        "-Djpeg=OFF",
        "-Dold-jpeg=OFF",
        "-Djpeg12=OFF",
        "-Dlzma=OFF",
        "-Dzstd=OFF",
        "-Dwebp=OFF",
        "-Djbig=OFF",
        "-Dlerc=OFF",
        "-Dlibdeflate=OFF",  # Keep the dependency surface to classic zlib only, not a second deflate implementation.
        "-Dtiff-cxx=OFF",    # libtiff's optional C++ stream wrapper (tiffio.hxx) -- not used by TextureAsset.cpp.
        "-Dtiff-tools=OFF",
        "-Dtiff-tests=OFF",
        "-Dtiff-contrib=OFF",
        "-Dtiff-docs=OFF",
    ]
    cmake_configure_and_build(
        cfg.LIBTIFF_SRC_DIR, cfg.libtiff_build_dir(config), cfg.libtiff_install_dir(config),
        config, extra_args, dry_run, "libtiff")


# ---------------------------------------------------------------------------
# Organize the build output into Cerberus/vendor/libtiff/
# ---------------------------------------------------------------------------

def copy_licenses() -> None:
    """Copies each dependency's license file into the vendor tree, verbatim
    from its pinned source checkout. Adrian's explicit requirement: pinned
    dependencies must carry their license alongside the vendored binaries,
    not rely on someone remembering to do this by hand later.
    """
    licenses_dir = cfg.VENDOR_DIR / "licenses"
    licenses_dir.mkdir(parents=True, exist_ok=True)
    candidates = {
        "libtiff": [cfg.LIBTIFF_SRC_DIR / "LICENSE.md", cfg.LIBTIFF_SRC_DIR / "COPYRIGHT"],
        "zlib": [cfg.ZLIB_SRC_DIR / "LICENSE", cfg.ZLIB_SRC_DIR / "README"],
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
    libtiff_install = cfg.libtiff_install_dir(config)
    zlib_install = cfg.zlib_install_dir(config)
    print(f"Organizing {config} output into {cfg.VENDOR_DIR} ...")
    copy_licenses()

    # Headers: libtiff's own public headers only. Identical across configs,
    # copy once (same reasoning as tools/usd-build/setup_usd.py).
    libtiff_include = libtiff_install / "include"
    if libtiff_include.exists():
        setup_common.robust_rmtree(cfg.VENDOR_INCLUDE_DIR)
        shutil.copytree(libtiff_include, cfg.VENDOR_INCLUDE_DIR)
    else:
        print(f"  WARNING: {libtiff_include} not found -- headers not copied for {config}.")

    # Libraries: both libtiff's own static lib AND zlib's static lib are
    # vendored side by side -- Cerberus's own premake5.lua links both
    # explicitly (static libs don't pull in their own dependencies the way a
    # DLL would). Non-recursive glob from each install's own top-level lib/,
    # same precedent as tools/usd-build/ (avoids picking up an unrelated
    # same-named file from deeper in a dependency's own build tree).
    lib_dir = cfg.vendor_lib_dir(config)
    lib_dir.mkdir(parents=True, exist_ok=True)
    copied = []
    for install_dir in (libtiff_install, zlib_install):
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

    if not (cfg.VENDOR_INCLUDE_DIR / "tiff.h").exists():
        problems.append(f"{cfg.VENDOR_INCLUDE_DIR / 'tiff.h'} not found -- libtiff headers missing or wrong layout.")
    if not (cfg.VENDOR_INCLUDE_DIR / "tiffio.h").exists():
        problems.append(f"{cfg.VENDOR_INCLUDE_DIR / 'tiffio.h'} not found -- libtiff headers missing or wrong layout.")

    lib_dir = cfg.vendor_lib_dir(config)
    lib_names = [p.name.lower() for p in lib_dir.glob("*.lib")] if lib_dir.exists() else []
    if not any("tiff" in name for name in lib_names):
        problems.append(f"No *tiff*.lib found under {lib_dir} -- libtiff build may have failed or used an unexpected output name.")
    if not any("z" in name for name in lib_names):
        problems.append(f"No zlib *.lib found under {lib_dir} -- zlib build may have failed or used an unexpected output name.")

    if problems:
        print(f"  Validation FAILED for {config}:")
        for problem in problems:
            print(f"    - {problem}")
        raise RuntimeError(f"{config} vendored output failed validation -- see above. Not marking it built.")

    print(f"  {config}: headers present, library files found: {lib_names}. Looks sane.")
    print("  NOTE: this still does not compile or link anything against the vendored output. "
          "Premake wiring and TextureAsset.cpp's TIFF decode branch are separate, later steps.\n")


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
                         help="Run CMake configure only (zlib then libtiff) for each requested config, "
                              "without building, installing, or touching the vendor directory. Check the "
                              "printed output for a 'Manually-specified variables were not used' warning "
                              "before trusting any option name in this script.")
    args = parser.parse_args()

    configs = cfg.CONFIGS if args.config == "both" else (args.config,)

    print(f"libtiff setup for Cerberus -- pinned libtiff {cfg.LIBTIFF_VERSION}, zlib {cfg.ZLIB_VERSION}")
    print(f"Scratch directory: {cfg.SCRATCH_ROOT}")
    print(f"Vendor directory:  {cfg.VENDOR_DIR}\n")

    try:
        check_prerequisites()
        fetch_source(cfg.ZLIB_GIT_URL, cfg.ZLIB_VERSION, cfg.ZLIB_SRC_DIR, "zlib", force=args.force)
        fetch_source(cfg.LIBTIFF_GIT_URL, cfg.LIBTIFF_VERSION, cfg.LIBTIFF_SRC_DIR, "libtiff", force=args.force)

        for config in configs:
            stamp = BuildStamp(config)
            if not args.dry_run and stamp.matches_pinned_versions() and not args.force:
                print(f"{config}: build stamp already matches libtiff {cfg.LIBTIFF_VERSION} / "
                      f"zlib {cfg.ZLIB_VERSION} -- skipping (use --force to rebuild anyway).\n")
                continue

            build_zlib(config, dry_run=args.dry_run)
            build_libtiff(config, dry_run=args.dry_run)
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
    print(f"Local libs ready at {cfg.VENDOR_DIR}. Premake wiring and TextureAsset.cpp's TIFF decode "
          "branch are separate, later steps.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
