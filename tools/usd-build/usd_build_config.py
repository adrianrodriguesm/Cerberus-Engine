"""Pinned OpenUSD version and paths for T16's vendored OpenUSD dependency build.

See Cerberus/vendor/usd/README.md for the full rationale (why this is vendored
rather than built by Premake, why dynamic linking, etc.) and
docs/tasks/done/T16-usd-import.md SS3/SS7 for the task context. This module holds no
logic, only the constants setup_usd.py drives off -- mirrors scripts/Vulkan.py's
"pinned version + local path constants at the top of the file" convention.
"""

from pathlib import Path

# Pin a specific tagged OpenUSD release. Verify this tag still exists and is
# still a reasonable choice before trusting it blindly:
# https://github.com/PixarAnimationStudios/OpenUSD/releases -- never point
# this at a branch (main/release) instead of a tag. Bumping this value and
# re-running setup_usd.py triggers a rebuild automatically (see BuildStamp in
# setup_usd.py); an unchanged version is never silently rebuilt.
USD_GIT_URL = "https://github.com/PixarAnimationStudios/OpenUSD.git"
USD_VERSION = "v25.08"

# Repo root is two levels up from this file (tools/usd-build/this_file.py).
REPO_ROOT = Path(__file__).resolve().parents[2]

# Scratch space: source checkout, per-config build/install trees, logs. Never
# vendored, never committed -- Adrian's instruction to keep temporary
# directories separate from the final vendored distribution.
SCRATCH_ROOT = REPO_ROOT / "intermediate" / "usd-build"
SRC_DIR = SCRATCH_ROOT / "src"
LOG_DIR = SCRATCH_ROOT / "logs"

# Where build_usd.py downloads/extracts THIRD-PARTY dependency packages (TBB,
# etc.) via its own --src flag -- deliberately outside install_dir. Left at
# build_usd.py's own default (<install_dir>/src) this one time, a TBB package
# that itself bundles multiple prebuilt variants (desktop + UWP, x86 + x64)
# ended up nested inside the install tree, and organize_vendor_tree's old
# recursive glob picked up the wrong ones (see Progress log / T16 doc for the
# incident). Shared across both configs: the same downloaded packages are
# config-independent, only what gets built from them differs.
THIRD_PARTY_SRC_DIR = SCRATCH_ROOT / "third-party-src"

def build_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"build-{config.lower()}"

def install_dir(config: str) -> Path:
    return SCRATCH_ROOT / f"install-{config.lower()}"

# Final vendored distribution -- what Premake will eventually be wired against.
VENDOR_DIR = REPO_ROOT / "Cerberus" / "vendor" / "usd"
VENDOR_INCLUDE_DIR = VENDOR_DIR / "include"
VENDOR_RESOURCES_DIR = VENDOR_DIR / "resources"

def vendor_lib_dir(config: str) -> Path:
    return VENDOR_DIR / "lib" / config

def vendor_bin_dir(config: str) -> Path:
    # Runtime DLLs: dynamic linking was chosen over static (see README) --
    # these have to sit somewhere Cerberus's build can copy them next to the
    # executable from. Premake wiring (next step, not this script) decides
    # the actual post-build copy; this is just where setup_usd.py puts them.
    return VENDOR_DIR / "bin" / config

CONFIGS = ("Debug", "Release")

# One stamp file per config, recording what version was last successfully
# built there. Checked before deciding to skip a config's build -- see
# setup_usd.py's BuildStamp class. Lives in the vendor dir (not scratch) so it
# travels with the vendored output it describes.
def build_stamp_path(config: str) -> Path:
    return VENDOR_DIR / f".build-stamp-{config.lower()}.json"
