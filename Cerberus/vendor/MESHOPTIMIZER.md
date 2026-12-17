# meshoptimizer

Mesh optimization library (meshlet building, vertex cache/fetch optimization, simplification).

| | |
|---|---|
| Version | 1.3 (`MESHOPTIMIZER_VERSION 1030`) |
| Source | git submodule `Cerberus/vendor/meshoptimizer` -> `https://github.com/adrianrodriguesm/meshoptimizer` (fork of `zeux/meshoptimizer` v1.3) |
| Cerberus additions | `premake5.lua` (static lib project) and ignore rules for build output, committed in the fork |
| Pinned by | the submodule commit recorded in this repository |

## Build

No separate step. After `git submodule update --init --recursive`, regenerate the solution:

```
./vendor/premake/bin/premake5.exe vs2022
```

The root `premake5.lua` includes the project (`include "Cerberus/vendor/meshoptimizer"`) and
`Cerberus` links `meshoptimizer` and adds `Cerberus/vendor/meshoptimizer/src` to its include
path. Building `Cerberus` builds the library (C++17, `/MD`-style runtime per configuration).

## Output layout

```
Cerberus/vendor/meshoptimizer/bin/<Config>-windows-x86_64/meshoptimizer/meshoptimizer.lib
Cerberus/vendor/meshoptimizer/bin-int/<Config>-windows-x86_64/meshoptimizer/   (objects)
Cerberus/vendor/meshoptimizer/meshoptimizer.vcxproj*                            (generated)
```

All of the above is generated and gitignored (in the fork); do not commit it.
