# OpenUSD - local SDK

OpenUSD v25.08 is built locally by `tools/usd-build/setup_usd.py`. The SDK output is not tracked by Git. Keep this README, the setup scripts and Premake configuration in the repository.

Run `scripts/Setup.bat` for the full dependency setup (OpenUSD, libtiff, OpenEXR) and project generation. For USD-only maintenance, from the repository root in an x64 Native Tools Command Prompt for VS 2022:

```powershell
py -3 tools/usd-build/setup_usd.py
```

See [build instructions](../../../tools/usd-build/README.md) for prerequisites, options and troubleshooting. The pinned release is defined in `tools/usd-build/usd_build_config.py`.

Expected local layout:

```text
include/                 OpenUSD and dependency headers
lib/Debug/               Debug import libraries
lib/Release/             Release import libraries
bin/Debug/               Debug runtime DLLs
bin/Release/             Release runtime DLLs
resources/               Plugin registry and schema resources
.build-stamp-debug.json
.build-stamp-release.json
```

The monolithic OpenUSD DLL and TBB use the dynamic MSVC CRT. The editor and runtime Premake projects link the matching import libraries and deploy the DLLs and `usdResources` alongside their executables. Do not remove the plugin/schema resources locally: the engine uses them when registering USD plugins.

The standalone `Cerberus-UsdSmokeTest` project is no longer part of the workspace. Validate integration by building the engine/editor/runtime and opening the synthetic USD fixtures or a local test scene in the editor.
