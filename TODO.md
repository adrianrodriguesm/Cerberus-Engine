# Cerberus — TODO

Status as of 2026-12-09. This file is the single source of truth for **what is being done now and in what order**. The how is in `docs/`:

| Folder | Contents |
|---|---|
| `docs/architecture/` | How the engine works and why: stable design, updated when a task changes it |
| `docs/tasks/` | One file per task (spec + progress log + result). `docs/tasks/done/` = closed tasks |
| `docs/benchmarks/` | One file per measured topic, with methodology, tables and interpretation |
| `docs/reference/` | External papers and talks (PDF), e.g. `ORCA_SIGGRAPH_2026.pdf` |

## Now

**Priority (Adrian, 2026-12-09): T9 closed → T10 (mesh shaders) → T11/T12 (ray tracing).** One step at a time: plan → diff → Adrian tests and approves → next step. Claude Code never commits and never runs benchmarks (CLAUDE.md §1). Read **Scope rules** below before proposing any design change.

0. **T10 — mesh shaders** — Steps 1-2 closed (Adrian, 2026-12-09): Vulkan SDK bumped to 1.4.357.0, `VK_EXT_mesh_shader` device/RHI plumbing (now optional, see `Device::SupportsMeshShaders()`), GeometryPool meshlet local data (vertex references + local triangles). Step 3 (mesh-task indirect args) and Step 4 (mesh-shader PreDepth rasterization, toggleable alternative to the indexed path) implemented; build/runtime validation pending. See `docs/tasks/T10-mesh-shaders.md`.
1. **T7, T8, T9** — closed (T7/T8 Adrian 2026-12-09; T9 steps 1-6 implemented, benchmarked and moved to `docs/tasks/done/`). Earlier task files may lag behind the code: Claude Code fills each Result from the actual state when moving a task to `docs/tasks/done/`.
2. **T13** — closed (cluster-instanced draw reverted). **T14** — committed (`9a83555d`).
3. **Mesh binary cache** — now tracked as **T18**, design document written (`docs/tasks/T18-mesh-binary-cache.md`). Not started.
4. **T17 (MeshSource/Assimp decoupling) and T16 Step 2 (USD geometry import)** — implemented and runtime-validated this round (2026-12-11, autonomous implementation authorized by Adrian): `Cerberus` builds clean in Release (zero new compile errors/warnings from the changed code); Content Browser recognizes `.usd/.usda/.usdc/.usdz`; Inspector has a Browse button + Content Browser drag-drop. A USD mesh imports correctly end-to-end through the real `AssetManager`/`MeshSourceSerializer` path (confirmed via a headless CLI harness, not just a build); a complete USD stage (PointInstancer) is correctly refused. FBX/glTF/PLY regression-checked with unchanged vertex/index/material counts. Still outstanding: visually confirming the render after a Content-Browser drag-drop (GUI step, not automatable here), and full-scene/Jungle-Ruins import. See `docs/tasks/T17-mesh-import-abstraction.md` and `docs/tasks/T16-usd-import.md`.

## Roadmap

| ID | Task | Status | Doc |
|---|---|---|---|
| T1 | Repo hygiene | Closed | `docs/tasks/done/T1-repo-hygiene.md` |
| T2 | Benchmark capture | Absorbed by T5 | `docs/tasks/done/T2-benchmark-capture.md` |
| T3 | GeometryPool + vertex pulling via BDA | Done | `docs/tasks/done/T3-geometry-pool.md` |
| T4 | GPU instance data + DrawIndexedIndirect | Done | `docs/tasks/done/T4-instances-indirect.md` |
| T5 | Bistro, alpha mask, buckets, benchmark, Forward baseline | Done | `docs/tasks/done/T5-bistro-baseline.md` |
| T6 | Hybrid skeleton + RenderGraph buffers + GPU instance culling | Done; re-validation in T7 step 0 | `docs/tasks/done/T6-gpu-instance-culling.md` |
| T7 | Meshlets (meshoptimizer) + two-stage culling (frustum + cone), indexed draw per meshlet | **Closed (Adrian, 2026-12-09)** | `docs/tasks/T7-meshlets.md` |
| T8 | Two-phase HZB occlusion culling (instances + meshlets, main view) | **Closed (Adrian, 2026-12-09)** | `docs/tasks/T8-hzb-occlusion.md` |
| T9 | Visibility buffer + material resolve + thin GBuffer + deferred lighting | **Done (steps 1-6 complete, benchmarked); Deferred correct but not a win on Bistro's cameras, see `docs/benchmarks/visibility-buffer.md`** | `docs/tasks/done/T9-visibility-buffer.md` |
| T10 | Mesh shaders (`VK_EXT_mesh_shader`): raster the visible-meshlet list, one task draw per (view, bucket, phase) | **Steps 1-2 closed; Steps 3-4 implemented, validation pending** | `docs/tasks/T10-mesh-shaders.md` |
| T11 | RT shadows with ray query from the GBuffer + alpha test | Planned, after T10 (Adrian, 2026-12-09) | — |
| T12 | TLAS culling by caster volume + per-frame rebuild + metrics | Planned (may go inside T11) | — |
| T13 | GPU instancing: submesh-merge removed, `Render()` build-skip; cluster-instanced draw tried and reverted | Closed | `docs/tasks/done/T13-gpu-instancing.md` |
| T14 | `Render()` readability (Hybrid): split the ~470-line function into small private helpers, zero behavior change | Committed (`9a83555d`) | `docs/tasks/T14-render-readability.md` |
| T15 | ORCA: sparse paths + world-space radiance cache (indirect lighting) | Design reference ready; breakdown proposed, not authorised. Depends on T9, T11 and a TLAS policy for indirect | `docs/architecture/orca.md` |
| T16 | OpenUSD scene import (Jungle Ruins validation target) | **Step 1a/1b validated (Release). Step 2 (single-mesh USD geometry import) implemented and runtime-validated 2026-12-11** (real `AssetManager`-level import confirmed via headless CLI test; scene refusal confirmed for a PointInstancer stage). Jungle Ruins (full-scene import) still needs the source file from Adrian and a scene-level importer (not started — see doc). Viewport-render visual confirmation still needs manual/GUI check. Runs independently of T10-T12/T15 | `docs/tasks/T16-usd-import.md` |
| T17 | Decouple MeshSource from Assimp (common geometry-import representation) | **Implemented and runtime-validated 2026-12-11** (autonomous authorization, Adrian). `MeshVertex`/`MeshTriangleIndices` lifted to free scope, `ImportedMeshGeometry`/`ProcessedMeshGeometry`/`GeometryImporterBackend` split, `AssimpGeometryImporterBackend` extracted, `MeshImportCommon` shared material resolution, `MeshProcessing::BuildProcessedGeometry`. Build clean in Release (90 warnings, zero new/attributable); FBX/glTF/OBJ/PLY regression-checked, vertex/index/material counts unchanged | `docs/tasks/T17-mesh-import-abstraction.md` |
| T18 | Native binary geometry cache (format-agnostic, not USD-specific) | Design document written 2026-12-11. Partially implemented 2026-12-16: `.usdmesh` MeshSources persist native geometry (`NativeMeshFile`), see `docs/architecture/scene-persistence.md`; other formats and staleness checks not started. See doc for the `Cerberus-Runtime`/OpenUSD dependency review | `docs/tasks/T18-mesh-binary-cache.md` |

Cut order if the schedule tightens: RTAO first. T8–T12 are never cut.

**Renumbered 2026-12-09 (Adrian):** mesh shaders were T12 and are now **T10**; RT shadows were T10 and are now **T11**; TLAS culling was T11 and is now **T12**. Closed task files (T7, T8, done/) keep the old numbers in their history.

## Scope rules (Adrian, 2026-12-03)

- Each task delivers what its Spec says. A new design point (submission path, instancing, bucketing, index compaction, anything not in the Spec) needs its own task and Adrian's explicit approval first. This applies to proposals from Claude (chat) and Claude Code alike.
- No change to the raster submission path without a profile that shows a submission problem. The baseline for any raster comparison is the T6 indexed per-instance path.
- The visible-meshlet list (`VisibleMeshlet { InstanceIndex, MeshletIndex }`) is the visibility contract; raster paths consume it and do not change its meaning.
- Do not optimise a stage before the stage that feeds it exists (e.g. submission before meshlet culling).

## Backlog

- **T16 USD materials (not started, Adrian 2026-12-17):** `sourceColorSpace` per-usage override (needs per-slot state in `MaterialAsset`, serialization and registry acquire/release symmetry), texture channel selection, `UsdGeomSubset`, material reimport, UDIM. Details in `docs/tasks/T16-usd-import.md`.

## Out of scope (v2)

Cluster LOD DAG (with meshoptimizer's `clusterlod`), software raster, geometry streaming and compression, clustered lighting for local lights, RT reflections / RTGI / ReSTIR, FSR, VSM, skinning. The path tracer's A-SVGF denoiser stays as it is.

## Open questions

- ORCA: denoiser (own A-SVGF extracted into a shared module vs NRD, licence incompatible with Apache 2.0) and TLAS policy for indirect lighting → `docs/architecture/orca.md`. Proposal: a "shared denoiser + Hybrid inputs" task before T15.
- Scope: ORCA (path-traced GI) contradicts "RTGI out of scope" in v2; decide whether T15 goes into v2.
- `GLSLIncludeProcessor`: a relative `#include` reached through another relative include (two levels deep) resolves against the wrong base and silently returns empty content (found in T13 Step 4b). Until fixed in its own task, keep shader includes one level deep from the stage file (relevant to T7 step 4's shared cull include).
