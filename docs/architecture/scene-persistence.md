# Scene persistence

A saved `.cscene` references assets only by handle. Everything it needs must be reachable from the registry after a restart without repeating an import.

| Reference | Persisted as | Reloads from |
|---|---|---|
| `MeshComponent.AssetHandle` | `.cmesh` (`MeshSource` handle) | registry row + `.cmesh` |
| `.cmesh` -> `MeshSource` | `.usdmesh` native geometry + `.usdmesh.meta` (material slot handles, `OptimizeMeshes`) | `NativeMeshFile` (`Asset/Geometry/NativeMeshFile.*`) |
| `InstancedMeshComponent.InstanceBatchHandle` | `.cinstances` (header holds the prototype `Mesh` handle, then transforms) | registry row + `.cinstances` |
| Material slots | `.cmaterial` | registry row |

## Native mesh cache

USD scene import persists one CMSH v2 file per mesh source. It stores original triangles, vertices, submesh records and typed hierarchy pages. The asset serializer writes material references to the separate `.meta` file. Missing slots fall back to the default material.

Fresh imports build one CPU cluster hierarchy per nonempty submesh. The original index order is retained temporarily for writing. Warm reads verify independent header, base and hierarchy checksums, builder and meshoptimizer versions, settings and geometry hashes. `PrepareGeometryFromHierarchies` validates decoded DAGs and BVHs against the base triangles. Both paths fill the five flat meshlet tables and reorder disjoint index ranges only after validation.

Loading v1 verifies its payload and discards its flat tables. Its stored triangle order becomes the input to a one-time rebuild. An obsolete or damaged v2 hierarchy can be rebuilt from a verified base without the USD stage. Invalid base geometry blocks offline recovery. Unknown formats and newer hierarchy schemas are protected from automatic replacement.

Every native write closes and strictly reloads a sibling temporary file. The base fields, hierarchy hashes, reordered indices, offsets and meshlet arrays must match before a single filesystem rename replaces the destination. A failed write aborts publication and leaves the previous geometry file in place. This guarantee applies to each geometry file independently. Sidecars, materials and the scene registry are separate writes.

## Re-import keeps handles

Reimport checks incoming base fields, including names, transforms, shading attributes and material indices. Matching inputs reuse the stored hierarchy with freshly resolved material references. After the binary exists, `ImportAsset` finds or registers its exact path and `OverrideAsset` publishes the mesh source under that handle. Meshes and instance batches continue to use `CreateOrReplaceAsset`.

## Why scenes saved before this change cannot reload

`.usdmesh` MeshSources used to write only a `.meta`; their geometry existed only in memory from the import. After a restart the `MeshSource` had no indices, the `Mesh` failed to load and every `MeshComponent` and instance batch was silently skipped. Those scenes (and the thousands of `.cmesh`/`.usdmesh.meta` files from earlier imports) must be re-imported once; the imported scene then saves and reloads on its own.

## Not covered

Material and texture handles inside a scene that was saved with orphaned handles are not repaired automatically (see `tools/asset-identity-migrate`).

## Load failures are contained

`AssetImporter::TryLoadData` checks that the registered file exists, then runs the serializer inside a `try`/`catch` for `YAML::Exception` and `std::exception`. A missing or malformed file logs one error with the handle and path and returns false; the asset stays registered and unresolved. Material re-import regenerates such a material under its existing handle (`OverrideAsset`) instead of creating a new asset, so references stay valid.

## Generated names stay under the path limit

`MakeBoundedAssetName` (`Asset/AssetNaming.h`) keeps generated names within a budget (mesh sources, meshes and instance batches 100 characters, material directories 64, material files 80). A longer name keeps its prefix and ends with `_<8 hex FNV-1a digits of the full name>`, so it is deterministic across re-imports and two different long names cannot collide. Names within the budget are unchanged, so their handles survive. Imports from before this change that exceeded the budget get a new path (and handle) once on the next import.

## Writes are verified

`AssetImporter::Serialize` checks that the asset's file exists afterwards and counts failures (`GetSerializeFailureCount`, first five described). `UsdSceneImporter::ImportScene` reports `Succeeded = false` with the failure count when any generated file did not reach disk. `SceneSerializer::Serialize` writes to `<scene>.cscene.tmp` and renames, so a failed save never destroys the previous file, and it checks every mesh and instance batch component: the mesh, mesh source and batch must resolve and their files must exist. Unresolvable references are counted as a serialization failure with example entity names, and the success line reports component and instance totals.

## Regression test

Two processes, run from the repository root:

```powershell
.\bin\Debug-windows-x86_64\Cerberus-Editor\Cerberus-Editor.exe --scene-roundtrip save "<path>\JungleRuins_Karma.usda" JungleRuinsRoundTrip
.\bin\Debug-windows-x86_64\Cerberus-Editor\Cerberus-Editor.exe --scene-roundtrip verify JungleRuinsRoundTrip
```

`save` imports the stage, imports it again and requires an identical asset-registry digest (no new, removed or re-pathed handles) and an identical fingerprint, saves `Resources/Scenes/<name>.cscene` and writes `Logs/roundtrip-<name>.fingerprint`. `verify` starts cold, loads only the saved scene, resolves every mesh, mesh source, material and batch, and compares mesh/instanced component counts, total instances, unique meshes/sources/materials, vertex/triangle/submesh/meshlet totals and hashes of handle references, geometry sizes, material parameters and instance transforms. Exit code 0 means pass; failures are logged as `[RoundTrip] ...`.

## Warning volume

Registry entries pointing at missing files are reported as one aggregate line with examples on startup. Each registered-but-missing asset logs once per session (three in detail, then running totals at 10, 100 and every 1000).

## Root cause of "saved scene reopens empty" (verified against files, 2026-12-16)

| Evidence | Finding |
|---|---|
| `Resources/Scenes/JungleRuins.cscene` mtime 16:47:06; log of the 16:44 session line "Serialized scene 'JungleRuins'" | The file is the legacy scene, re-saved unchanged after being opened with unresolvable handles. No later session saved it. |
| Handles inside it | 0 of 85 mesh handles are in the registry; 58 of 58 batch handles are registered, but their `... (NN).cinstances` files no longer exist. Nothing on disk can rebuild that geometry. |
| Session 17:39-17:42 (the only import since) | Import finished, 84 meshes / 58 batches / 722,396 instances registered, then the session ended with no "Serialized scene" line and no `.cscene` modified anywhere. The imported scene was never persisted. |
| Chain of the 17:41 import on disk | 138/138 `.cmesh` registered, each pointing at a registered `.usdmesh` with valid magic; 75/75 `.cinstances` registered with their mesh handle registered; 272 of 274 material slots resolve (the other 2 belong to a leftover pre-fix mesh). Persistence of generated assets works. |
| `FileDialogs::SaveFile` flags | `OFN_FILEMUSTEXIST` on a save dialog: Windows rejects any new file name, so "Save Scene As" could not create a new scene. |
| `EditorLayer::SaveSceneAs`, existing file | Serialized `m_Scene` under `m_Scene->Handle`, i.e. into the scene that was open, not the chosen file. |

The 2918 missing registry entries are 2855 ` (NN)` copies from earlier imports plus long-name materials; their files were removed outside the engine (no engine code deletes them, and no delete appears in any log), and their geometry was never persisted, so they cannot be restored. They are inert; remove them only after backing up `AssetRegistry.cregistry`.

Fixes: save dialog accepts new names and prompts before overwrite; Save As goes through `AssetManager::StoreAsset` (existing file keeps its handle, new file registers once); Ctrl+S on a scene without a registered file falls back to Save As.
