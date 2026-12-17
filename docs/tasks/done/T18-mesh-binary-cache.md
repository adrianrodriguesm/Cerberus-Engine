# T18 — Native binary geometry cache

## Spec

### Problem

Every `MeshSource` — FBX, glTF, OBJ, PLY, and now USD — fully re-imports on
every load: the source file is re-parsed by its backend
(`GeometryImporterBackend::Import`), and `BuildProcessedGeometry()`
regenerates every meshlet from scratch (`BuildMeshletsForSubmesh`, one
`meshopt_buildMeshlets` call per submesh), every time the asset is opened.
There is no cache of the *processed* result. `AssetSerializer`'s `.meta`
file only stores import **settings** (`OptimizeMeshes`, per-slot material
handle overrides) — never geometry, indices, or meshlets.

This cost grows with scene complexity and with each future addition to
processing (more meshlet precomputation, more per-vertex derived data).
First noted as a gap while working on `T7` (meshlets); carried in
`TODO.md`'s "Mesh binary cache" line (not started) and `T16`'s brief §7
(USD-imported scenes should not need the USD SDK again after import). This
task is the generic answer: a format-agnostic binary cache keyed on
`ProcessedMeshGeometry`, the same fully-processed shape every backend
already produces via `T17`'s `BuildProcessedGeometry()` — not a
USD-specific caching system, and not a new geometry representation.

### Why `T17` makes this straightforward now

`T17` (`docs/tasks/T17-mesh-import-abstraction.md`, implemented this round)
already split mesh import into:

```text
Source file -> GeometryImporterBackend::Import -> ImportedMeshGeometry
            -> BuildProcessedGeometry() -> ProcessedMeshGeometry
            -> MeshSource(ProcessedMeshGeometry&&)   (native constructor)
```

`MeshSource::MeshSource(ProcessedMeshGeometry&&)` already exists and is
already the *only* way geometry reaches a `MeshSource` — it takes
ownership of fully-processed vertices/indices/submeshes/meshlet
bounds/ranges/vertex references/local triangles/local ranges/resolved
material list, and critically **never calls an importer backend or
`BuildProcessedGeometry()`**. This task's loader is simply the second
producer of a `ProcessedMeshGeometry` that constructor was always designed
to accept — deserialize a cache file's bytes directly into that struct's
fields, then call the same constructor `MeshProcessing.cpp`'s orchestration
path calls today. No importer backend, no OpenUSD, no Assimp, no
`meshopt_buildMeshlets` call sits anywhere on that path.

### Scope

**In scope:**
- An on-disk binary format for one `ProcessedMeshGeometry` (vertices,
  indices, submeshes, meshlet bounds/ranges/vertex references/local
  triangles/local ranges) plus the resolved material **references**
  (`MaterialAsset` handles — `MeshSourceProperties::MaterialSlots` already
  persists these as handles today; reuse that, do not invent a new
  material-reference concept).
- A format version field and a loader that rejects/migrates on mismatch.
- `MeshSourceSerializer` (or a new `MeshBinaryCacheSerializer` alongside
  it — decide during implementation, not here) writing the cache once a
  `MeshSource` is first imported, and reading it back on subsequent loads
  **instead of** re-running `GeometryImporterBackend::Import()` +
  `BuildProcessedGeometry()`, when a valid, up-to-date cache file exists.
- A staleness check: at minimum, the cache is invalidated when the source
  file's mtime (or a content hash, if mtime proves unreliable across
  tooling) is newer than the cache's recorded source mtime/hash, or when
  `MeshSourceProperties` (material overrides, `OptimizeMeshes`) changes.

**Out of scope (explicitly, per standing instructions):**
- A USD-specific cache. The cache's input type is `ProcessedMeshGeometry`;
  it has no knowledge of which `GeometryImporterBackend` produced it, and
  must not gain any.
- Any change to `GeometryPool`, `RenderScene`, `SceneVisibility`, the
  renderer, or `MaterialAsset`/`TextureAsset`'s own definitions.
- A new instance-management architecture.
- Compression, delta-encoding against a previous cache version, or any
  other optimization beyond "store the struct, read it back" — add that
  later only if a measured cold-load time justifies it.

### Design sketch (to be refined when this task is actually picked up)

1. **File layout:** one cache file per `MeshSource`, alongside its `.meta`
   (e.g. `<source>.meshcache`, exact naming TBD) — a small fixed header
   (magic, format version, source content identity for staleness checks)
   followed by length-prefixed arrays for each `ProcessedMeshGeometry`
   field, in declaration order. Plain flat binary, not YAML — this data is
   large and read on every load; a text format would defeat the point.
2. **Writer:** called once, right after `BuildProcessedGeometry()` produces
   a `ProcessedMeshGeometry` for the first time (or after the source file
   changes) — serializes every field verbatim plus the resolved
   `MaterialAsset` handles.
3. **Reader:** `MeshSourceSerializer::TryToLoadData` (or equivalent) checks
   for a valid, non-stale cache file first; on a hit, deserializes directly
   into a `ProcessedMeshGeometry` and calls `MeshSource`'s native
   constructor — no backend, no `BuildProcessedGeometry()`. On a miss (no
   cache, stale, version mismatch, or corrupt), falls back to today's full
   import path and writes a fresh cache afterward.
4. **Material references:** store `AssetHandle` per slot (exactly what
   `MeshSourceProperties::MaterialSlots` already is) — resolving a handle
   back to a `Ref<MaterialAsset>` on load is the existing
   `AssetManager::GetAsset<MaterialAsset>` call, unchanged.

### Risks / open questions for whoever picks this up

- **Staleness vs. correctness:** an mtime-only check can miss a source file
  replaced with identical mtime (rare, but possible with some asset
  pipelines/version control checkouts) — decide whether a content hash is
  worth the extra read, or whether mtime is an accepted, documented
  limitation.
- **Partial writes:** a crash mid-write must not leave a corrupt cache that
  a later load trusts — write to a temp file and rename, or checksum the
  payload, before trusting it on read.
- **Geometry pool capacity change:** none expected — the cache stores the
  same `ProcessedMeshGeometry` shape `GeometryPool` already consumes today
  via `MeshSource`; nothing about pool sizing changes.
- **Interaction with `MeshSourceProperties::OptimizeMeshes` /
  `MaterialSlots` edits:** changing either from the editor must invalidate
  (or at least be reflected in) the cache — exact mechanism TBD; simplest
  option is "cache stores the `MeshSourceProperties` it was built from and
  invalidates on any difference", mirroring the existing `.meta` round-trip.

### Dependency review: should Cerberus-Runtime keep linking OpenUSD?

Asked as part of this task's brief, since it bears directly on "load native
serialized assets without relying on external importers at runtime."

**Current state (confirmed by reading `Cerberus-Runtime/premake5.lua`):**
`Cerberus-Runtime` already links `%{Library.USD_Debug}`/`%{Library.USD_TBB_Debug}`
(and the Release equivalents) directly in its own `links{}`, and its
per-config `postbuildcommands` copy `usd_ms.dll`/`tbb[_debug].dll` and the
`usdResources` plugin directory into its own output folder. This was added
in `T16` Step 1b (`docs/tasks/done/T16-usd-import.md`'s Progress, 2026-12-11
entry) **not** because `Cerberus-Runtime` calls into USD itself — it
doesn't, today — but because `Cerberus-Runtime` statically links the
`Cerberus` engine library, and `Cerberus` itself now links `usd_ms.lib`
(for `UsdStageInspector`/`UsdGeometryImporterBackend`/
`UsdPluginRegistration`). A static library's own link dependencies
propagate through to anything that links it; `usd_ms.lib` additionally
embeds a bare `/DEFAULTLIB:tbb.lib` directive that Premake's per-project
library search path doesn't auto-propagate through a project reference,
which is why `Cerberus-Runtime` (and `Cerberus-Editor`) must re-list the
library paths explicitly even though `Cerberus` already does.

**Conclusion:** today, `Cerberus-Runtime`'s OpenUSD/TBB dependency is
*transitive and currently unavoidable* — it exists purely because
`Cerberus`'s own geometry-import code (Assimp and USD backends alike, plus
`UsdStageInspector`) links against USD, and `Cerberus-Runtime` links
`Cerberus` as a whole static library with no granularity to exclude one
translation unit's dependencies. This matches the long-term goal's actual
blocker precisely: **`Cerberus-Runtime` will stop needing OpenUSD (and
Assimp) once it stops needing `Cerberus`'s import-time code at all** — i.e.
once this cache exists and a shipped/runtime build only ever loads
pre-baked `ProcessedMeshGeometry` caches, never a raw `.fbx`/`.usd` file.
Two concrete follow-ups, neither implemented here (out of scope for this
task, listed for whoever picks up the cache or a later packaging task):
1. Split `Cerberus`'s import-time code (`Asset/Geometry/**`,
   `Asset/USD/**`, Assimp/USD linkage) into its own static library/project
   that only `Cerberus-Editor` (and any offline cooking tool) links, so
   `Cerberus-Runtime` can link a USD/Assimp-free `Cerberus-Core` instead.
   This is a Premake/project-structure change, not something to do as a
   side effect of the cache itself.
2. Once (1) exists, confirm `Cerberus-Runtime` only ever loads `MeshSource`
   assets that already have a valid binary cache (i.e. a shipped build
   never falls back to the full import path) — that is the actual
   enforcement point for "no external importers at runtime", not the
   premake `links{}` line by itself.
No change to `Cerberus-Runtime/premake5.lua` was made as part of this
review — it is a review, not an authorized change.

## Progress

- 2026-12-11 — Task document prepared per Adrian's request, alongside T16
  Step 2 (USD geometry import) and T17 (MeshSource/Assimp decoupling)
  implementation. Design sketch only; nothing implemented. The
  OpenUSD-as-Runtime-dependency review above was written as part of this
  document per the same request.
- 2026-12-16 — `NativeMeshFile` implemented for `.usdmesh` MeshSources as
  part of T16 scene persistence.

## Result

Closed 2026-12-17 (Adrian) with partial scope. `NativeMeshFile` (`Asset/Geometry/NativeMeshFile.*`) persists the processed geometry of `.usdmesh` MeshSources: versioned header, FNV-1a checksum, write to `.tmp` and rename (see `docs/architecture/scene-persistence.md`). Not done, tracked in the `TODO.md` Backlog: the other source formats (FBX, glTF, OBJ, PLY) and staleness checks against the source file. T20.3 extends this format with the hierarchical geometry.
