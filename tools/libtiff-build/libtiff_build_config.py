"""Pinned libtiff/zlib versions and paths for Stage 1's TIFF texture import support.

See Cerberus/vendor/libtiff/README.md for the vendoring rationale (why static,
why a private zlib, which codecs are enabled/disabled and why) and
docs/tasks/done/T16-usd-import.md's Stage 1 plan for the task context. This module
holds no logic, only the constants setup_libtiff.py drives off -- mirrors
tools/usd-build/usd_build_config.py's own "pinned version + local path
constants at the top of the file" convention.

zlib is built as a PRIVATE dependency of libtiff only. OpenEXR 3.4+ ships its
own bundled libdeflate and does not need this zlib at all (see
tools/openexr-build/openexr_build_config.py) -- so there is exactly one zlib
build in this repo, with exactly one consumer, and no risk of two
independently-vendored static zlib copies colliding at Cerberus link time.
"""

from pathlib import Path

# Pin specific tagged releases. Verify these tags still exist and are still
# reasonable choices before trusting them blindly:
#   https://gitlab.com/libtiff/libtiff/-/tags  (official upstream repository)
#   https://github.com/madler/zlib/tags
# Never point either at a branch (main/master) instead of a tag. Bumping a
# version here and re-running setup_libtiff.py triggers a rebuild
# automatically (see BuildStamp in setup_libtiff.py); an unchanged version is
# never silently rebuilt.
LIBTIFF_GIT_URL = "https://gitlab.com/libtiff/libtiff.git"
LIBTIFF_VERSION = "v4.7.1"

ZLIB_GIT_URL = "https://github.com/madler/zlib.git"
ZLIB_VERSION = "v1.4"

# Repo root is two levels up from this file (tools/libtiff-build/this_file.py).
REPO_ROOT = Path(__file__).resolve().parents[2]

# Scratch space: source checkouts, per-config build/install trees, logs. Never
# vendored, never committed -- same convention as intermediate/usd-build/.
SCRATCH_ROOT = REPO_ROOT / "intermediate" / "libtiff-build"
LIBTIFF_SRC_DIR = SCRATCH_ROOT / "libtiff-src"
ZLIB_SRC_DIR = SCRATCH_ROOT / "zlib-src"
LOG_DIR = SCRATCH_ROOT / "logs"

def zlib_build_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"zlib-build-{config.lower()}"

def zlib_install_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"zlib-install-{config.lower()}"

def libtiff_build_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"libtiff-build-{config.lower()}"

def libtiff_install_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"libtiff-install-{config.lower()}"

# Final vendored distribution -- what Premake will eventually be wired
# against, once this script has produced real files (Premake wiring is a
# deliberately separate, later step -- see Cerberus/vendor/libtiff/README.md).
VENDOR_DIR = REPO_ROOT / "Cerberus" / "vendor" / "libtiff"
VENDOR_INCLUDE_DIR = VENDOR_DIR / "include"

def vendor_lib_dir(config: str) -> Path:
    return VENDOR_DIR / "lib" / config

CONFIGS = ("Debug", "Release")

# One stamp file per config, recording what libtiff+zlib versions were last
# successfully built there. Checked before deciding to skip a config's build.
def build_stamp_path(config: str) -> Path:
    return VENDOR_DIR / f".build-stamp-{config.lower()}.json"
