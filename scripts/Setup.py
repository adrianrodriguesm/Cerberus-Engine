import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import sysconfig

ROOT = Path(__file__).resolve().parents[1]


def run(command):
    subprocess.run(command, cwd=str(ROOT), check=True)


def supported_cmake(executable):
    if not executable:
        return False
    try:
        output = subprocess.check_output([str(executable), "--version"], text=True)
    except (OSError, subprocess.CalledProcessError):
        return False
    match = re.search(r"cmake version (\d+)\.(\d+)", output)
    return bool(match and tuple(map(int, match.groups())) >= (3, 26))


def ensure_vulkan_debug_libraries():
    sdk_path = os.environ.get("VULKAN_SDK")
    if not sdk_path:
        raise RuntimeError("VULKAN_SDK is not set after SDK validation.")

    sdk = Path(sdk_path)
    required = [sdk / "Lib" / name for name in (
        "shaderc_sharedd.lib", "shaderc_utild.lib",
    )]
    missing = [path for path in required if not path.is_file()]
    if not missing:
        print("Vulkan SDK debug libraries already installed.")
        return

    maintenance = sdk / "maintenancetool.exe"
    if not maintenance.is_file():
        raise RuntimeError(f"Missing Vulkan SDK maintenance tool: {maintenance}")

    print("Missing Vulkan SDK debug libraries: " + ", ".join(p.name for p in missing))
    print("Installing the LunarG debug shader component (approve UAC if prompted)...", flush=True)
    arguments = "--accept-licenses --default-answer --confirm-command install com.lunarg.vulkan.debug"
    executable = str(maintenance).replace("'", "''")
    directory = str(sdk).replace("'", "''")
    # Elevate only the SDK installer, then wait for its exit code.
    command = (
        "$ErrorActionPreference = 'Stop'; "
        f"$process = Start-Process -FilePath '{executable}' "
        f"-WorkingDirectory '{directory}' -ArgumentList '{arguments}' "
        "-Verb RunAs -Wait -PassThru; exit $process.ExitCode"
    )
    run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", command])

    missing = [path for path in required if not path.is_file()]
    if missing:
        raise RuntimeError("Vulkan SDK maintenance finished but these libraries are still missing:\n  " +
                           "\n  ".join(str(path) for path in missing))
    print("Vulkan SDK debug libraries installed successfully.")


def ensure_cmake():
    private_install = ROOT / "intermediate" / "setup" / "cmake"
    private_bin = private_install / "cmake" / "data" / "bin"
    candidates = [shutil.which("cmake"), Path(sysconfig.get_path("scripts")) / "cmake.exe"]
    if os.name == "nt":
        candidates.append(Path(sysconfig.get_path("scripts", scheme="nt_user")) / "cmake.exe")
        for variable in ("ProgramFiles", "ProgramFiles(x86)"):
            directory = os.environ.get(variable)
            if directory:
                candidates.append(Path(directory) / "CMake" / "bin" / "cmake.exe")
    candidates.append(private_bin / "cmake.exe")

    for executable in candidates:
        if supported_cmake(executable):
            directory = str(Path(executable).parent)
            os.environ["PATH"] = directory + os.pathsep + os.environ.get("PATH", "")
            print(f"Using existing CMake: {executable}")
            return

    # Keep the fallback toolchain local; do not replace the user's Python packages.
    print("Installing a local CMake for the OpenUSD build...")
    run([sys.executable, "-m", "pip", "install", "--upgrade", "--target",
         str(private_install), "cmake>=3.26,<4"])
    executable = private_bin / "cmake.exe"
    if not supported_cmake(executable):
        raise RuntimeError(f"CMake installation failed validation: {executable}")
    os.environ["PATH"] = str(private_bin) + os.pathsep + os.environ.get("PATH", "")
    print(f"Using local CMake: {executable}")


def verify_usd():
    usd = ROOT / "Cerberus" / "vendor" / "usd"
    required = [usd / "include" / "pxr" / "usd" / "usd" / "stage.h"]
    for config, tbb in (("Debug", "tbb_debug"), ("Release", "tbb")):
        required.extend([
            usd / "lib" / config / "usd_ms.lib",
            usd / "lib" / config / (tbb + ".lib"),
            usd / "bin" / config / "usd_ms.dll",
            usd / "bin" / config / (tbb + ".dll"),
        ])
    missing = [str(path.relative_to(ROOT)) for path in required if not path.is_file()]
    if not (usd / "resources" / "lib" / "usd" / "plugInfo.json").is_file():
        missing.append("Cerberus/vendor/usd/resources/lib/usd/plugInfo.json")
    if missing:
        raise RuntimeError("Incomplete OpenUSD SDK:\n  " + "\n  ".join(missing) +
                           "\nRun tools/usd-build/setup_usd.py --force in an x64 VS 2022 prompt.")


def verify_libtiff():
    vendor = ROOT / "Cerberus" / "vendor" / "libtiff"
    missing = [str((vendor / "include" / header).relative_to(ROOT))
               for header in ("tiff.h", "tiffio.h")
               if not (vendor / "include" / header).is_file()]
    for config in ("Debug", "Release"):
        lib_dir = vendor / "lib" / config
        names = [path.name.lower() for path in lib_dir.glob("*.lib")] if lib_dir.is_dir() else []
        if not any("tiff" in name for name in names):
            missing.append(f"{lib_dir.relative_to(ROOT)}: no *tiff*.lib")
        if not any("z" in name for name in names):
            missing.append(f"{lib_dir.relative_to(ROOT)}: no zlib *.lib")
    if missing:
        raise RuntimeError("Incomplete libtiff/zlib vendor tree:\n  " + "\n  ".join(missing) +
                           "\nRun tools/libtiff-build/setup_libtiff.py --force.")


def verify_openexr():
    vendor = ROOT / "Cerberus" / "vendor" / "openexr"
    include = vendor / "include"
    missing = []
    if not any(include.rglob("ImfHeader.h")):
        missing.append(f"{include.relative_to(ROOT)}: ImfHeader.h not found")
    if not any(include.rglob("ImathBox.h")):
        missing.append(f"{include.relative_to(ROOT)}: ImathBox.h not found")
    for config in ("Debug", "Release"):
        lib_dir = vendor / "lib" / config
        names = [path.name.lower() for path in lib_dir.glob("*.lib")] if lib_dir.is_dir() else []
        if not any("exr" in name for name in names):
            missing.append(f"{lib_dir.relative_to(ROOT)}: no *exr*.lib")
        if not any("imath" in name for name in names):
            missing.append(f"{lib_dir.relative_to(ROOT)}: no *imath*.lib")
    if missing:
        raise RuntimeError("Incomplete OpenEXR/Imath vendor tree:\n  " + "\n  ".join(missing) +
                           "\nRun tools/openexr-build/setup_openexr.py --force.")


def main():
    if sys.version_info < (3, 8):
        raise RuntimeError("Python 3.8 or newer is required.")
    if not shutil.which("git"):
        raise RuntimeError("Git for Windows (including Git LFS) is required on PATH.")
    if not shutil.which("cl") or not os.environ.get("VCToolsVersion"):
        raise RuntimeError("Run scripts/Setup.bat to initialize the x64 MSVC environment.")

    import CheckPython
    CheckPython.ValidatePackages()
    import Vulkan

    os.chdir(ROOT)
    run(["git", "submodule", "update", "--init", "--recursive"])
    run(["git", "lfs", "pull"])

    if not Vulkan.CheckVulkanSDK():
        raise RuntimeError("Vulkan SDK not ready. Complete installation and rerun Setup.bat.")
    ensure_vulkan_debug_libraries()
    if not Vulkan.CheckVulkanSDKDebugLibs():
        raise RuntimeError("Vulkan SDK debug libraries failed final validation.")

    ensure_cmake()

    # Each dependency's own script resolves its transitive deps and their
    # build order internally (zlib before libtiff, Imath before OpenEXR, TBB
    # as part of build_usd.py). The three dependencies below don't depend on
    # each other, so their relative order here doesn't affect correctness --
    # kept stable (USD, libtiff, OpenEXR) for deterministic setup output.
    # Each script is idempotent on its own (per-config build stamps checked
    # against the pinned version); Setup.py always invokes them and lets
    # them decide whether a rebuild is actually needed, rather than
    # duplicating that version/staleness check here.
    print("Setting up OpenUSD SDK...")
    run([sys.executable, str(ROOT / "tools" / "usd-build" / "setup_usd.py")])
    verify_usd()

    print("Setting up libtiff/zlib (TIFF texture import)...")
    run([sys.executable, str(ROOT / "tools" / "libtiff-build" / "setup_libtiff.py")])
    verify_libtiff()

    print("Setting up OpenEXR/Imath (EXR texture import)...")
    run([sys.executable, str(ROOT / "tools" / "openexr-build" / "setup_openexr.py")])
    verify_openexr()

    print("Generating Visual Studio 2022 projects...")
    run([str(ROOT / "vendor" / "premake" / "bin" / "premake5.exe"), "vs2022"])
    print("Setup complete. Build Cerberus.sln in Visual Studio.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"Setup failed: {error}", file=sys.stderr)
        sys.exit(1)
