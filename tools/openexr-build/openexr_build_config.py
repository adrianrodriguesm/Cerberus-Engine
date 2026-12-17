"""Pinned OpenEXR/Imath versions and paths for Stage 1's EXR texture import support.

See Cerberus/vendor/openexr/README.md for the vendoring rationale (DWAA/DWAB
compression support, why no external zlib is needed) and
docs/tasks/done/T16-usd-import.md's Stage 1 plan for the task context. This module
holds no logic, only the constants setup_openexr.py drives off -- mirrors
tools/usd-build/usd_build_config.py's own convention.

OpenEXR 3.4+ bundles its own internal libdeflate for Deflate-family
compression (ZIP/ZIPS/PXR24) and implements DWAA/DWAB itself (unlike
tinyexr, which explicitly does not -- this is the reason OpenEXR was chosen
over tinyexr for this task; see the Stage 1 plan). It does NOT link against
the Cerberus-wide zlib built for libtiff (tools/libtiff-build/) -- the two
dependencies are independent, avoiding any duplicate-static-zlib collision.
"""

from pathlib import Path

# Pin specific tagged releases. Verify these tags still exist and are still
# reasonable choices before trusting them blindly:
#   https://github.com/AcademySoftwareFoundation/openexr/tags
#   https://github.com/AcademySoftwareFoundation/Imath/tags
# Never point either at a branch (main) instead of a tag. OpenEXR's own
# install docs pair v3.4+ with Imath v3.2 -- confirmed from OpenEXR's
# published install guide, not assumed. Bumping a version here and
# re-running setup_openexr.py triggers a rebuild automatically (see
# BuildStamp in setup_openexr.py); an unchanged version is never silently
# rebuilt.
OPENEXR_GIT_URL = "https://github.com/AcademySoftwareFoundation/openexr.git"
OPENEXR_VERSION = "v3.4.4"

IMATH_GIT_URL = "https://github.com/AcademySoftwareFoundation/Imath.git"
IMATH_VERSION = "v3.2.1"

# Repo root is two levels up from this file (tools/openexr-build/this_file.py).
REPO_ROOT = Path(__file__).resolve().parents[2]

# Scratch space: source checkouts, per-config build/install trees, logs. Never
# vendored, never committed -- same convention as intermediate/usd-build/.
SCRATCH_ROOT = REPO_ROOT / "intermediate" / "openexr-build"
OPENEXR_SRC_DIR = SCRATCH_ROOT / "openexr-src"
IMATH_SRC_DIR = SCRATCH_ROOT / "imath-src"
LOG_DIR = SCRATCH_ROOT / "logs"

def imath_build_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"imath-build-{config.lower()}"

def imath_install_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"imath-install-{config.lower()}"

def openexr_build_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"openexr-build-{config.lower()}"

def openexr_install_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"openexr-install-{config.lower()}"

# Final vendored distribution -- what Premake will eventually be wired
# against, once this script has produced real files (Premake wiring is a
# deliberately separate, later step -- see Cerberus/vendor/openexr/README.md).
VENDOR_DIR = REPO_ROOT / "Cerberus" / "vendor" / "openexr"
VENDOR_INCLUDE_DIR = VENDOR_DIR / "include"

def vendor_lib_dir(config: str) -> Path:
    return VENDOR_DIR / "lib" / config

CONFIGS = ("Debug", "Release")

# One stamp file per config, recording what OpenEXR+Imath versions were last
# successfully built there. Checked before deciding to skip a config's build.
def build_stamp_path(config: str) -> Path:
    return VENDOR_DIR / f".build-stamp-{config.lower()}.json"
