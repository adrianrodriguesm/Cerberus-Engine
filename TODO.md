# Cerberus — TODO

This file is the single source of truth for **what is being done now and in what order**. The how is in `docs/`:

| Folder | Contents |
|---|---|
| `docs/architecture/` | How the engine works and why: stable design, updated when a task changes it |
| `docs/tasks/` | Only open tasks: one file each (spec + progress + result) |
| `docs/tasks/done/` | Closed tasks |
| `docs/benchmarks/` | One file per measured topic, with methodology, tables and interpretation |
| `docs/reference/` | External papers and talks (PDF) |

## Next step

**T20.5 — Hierarchical culling and continuous LOD on the GPU.** T20.4 passed Bistro resident hierarchy validation. Next, connect shared raster geometry to its hierarchy descriptor. Rasterization still uses level zero. See `docs/tasks/T20-hierarchical-geometry.md`.

One step at a time: plan → diff → Adrian tests and approves → next step. Claude Code never commits and never runs benchmarks (CLAUDE.md §1).

## Order

| ID | Task | Status | Doc |
|---|---|---|---|
| T20 | Hierarchical geometry and continuous cluster LOD (subtasks T20.1–T20.7) | **In progress · T20.5** | `docs/tasks/T20-hierarchical-geometry.md` |
| T11 | RT shadows with ray query from the GBuffer + alpha test; BLAS from discrete DAG levels | Planned, after T20 | — |
| T12 | TLAS culling by caster volume + per-frame rebuild + metrics | Planned, after T11 (may go inside it) | — |
| T15 | ORCA: sparse paths + world-space radiance cache (indirect lighting) | Design reference only; depends on T9, T11 and a TLAS policy for indirect | `docs/architecture/orca.md` |

## Closed

| ID | Task | Doc |
|---|---|---|
| T1 | Repo hygiene | `docs/tasks/done/T1-repo-hygiene.md` |
| T2 | Benchmark capture (absorbed by T5) | `docs/tasks/done/T2-benchmark-capture.md` |
| T3 | GeometryPool + vertex pulling via BDA | `docs/tasks/done/T3-geometry-pool.md` |
| T4 | GPU instance data + DrawIndexedIndirect | `docs/tasks/done/T4-instances-indirect.md` |
| T5 | Bistro, alpha mask, buckets, benchmark, Forward baseline | `docs/tasks/done/T5-bistro-baseline.md` |
| T6 | Hybrid skeleton + RenderGraph buffers + GPU instance culling | `docs/tasks/done/T6-gpu-instance-culling.md` |
| T7 | Meshlets + two-stage culling (frustum + cone) | `docs/tasks/done/T7-meshlets.md` |
| T8 | Two-phase HZB occlusion culling | `docs/tasks/done/T8-hzb-occlusion.md` |
| T9 | Visibility buffer + material resolve + thin GBuffer + deferred lighting | `docs/tasks/done/T9-visibility-buffer.md` |
| T10 | Mesh shaders (`VK_EXT_mesh_shader`) | `docs/tasks/done/T10-mesh-shaders.md` |
| T13 | GPU instancing (cluster-instanced draw tried and reverted) | `docs/tasks/done/T13-gpu-instancing.md` |
| T14 | `Render()` readability (Hybrid) | `docs/tasks/done/T14-render-readability.md` |
| T16 | OpenUSD scene import (Jungle Ruins) | `docs/tasks/done/T16-usd-import.md` |
| T17 | Decouple MeshSource from Assimp | `docs/tasks/done/T17-mesh-import-abstraction.md` |
| T18 | Native binary geometry cache (partial: `.usdmesh` only) | `docs/tasks/done/T18-mesh-binary-cache.md` |
| T19 | Jungle Ruins optimization: data structures, geometry memory, GPU visibility (formerly O3 + Jungle checkpoint) | `docs/tasks/done/T19-jungle-ruins-optimization.md` |
| — | Documentation restructure | `docs/tasks/done/chore-docs-restructure.md` |

Numbering: IDs follow the order tasks were created. Renumbered 2026-12-09: mesh shaders T12 → T10, RT shadows T10 → T11, TLAS culling T11 → T12; older files keep the old numbers in their history.

## Scope rules (Adrian, 2026-12-03)

- Each task delivers what its Spec says. A new design point needs its own task (or subtask) and Adrian's explicit approval first. This applies to Claude (chat) and Claude Code alike.
- No change to the raster submission path without a profile that shows a submission problem.
- The visible-meshlet list (`VisibleMeshlet { InstanceIndex, MeshletIndex }`) is the visibility contract; raster paths consume it and do not change its meaning.
- Do not optimise a stage before the stage that feeds it exists.

## Backlog

- **USD materials (from T16):** `sourceColorSpace` per-usage override, texture channel selection, `UsdGeomSubset`, material reimport (including stable per-entity slots for `-DoubleSided` variants), UDIM. Details in `docs/tasks/done/T16-usd-import.md`.
- **T16 known limitations:** Path Tracer treats all geometry as double-sided; same-leaf-name USD materials within one mesh source share one asset.
- **Binary cache (from T18):** other source formats (FBX, glTF, OBJ, PLY) and staleness checks against the source file.

## Out of scope

Geometry streaming and compression, software rasterization, assemblies, clustered lighting for local lights, RT reflections / RTGI / ReSTIR, FSR, VSM, skinning. The path tracer's A-SVGF denoiser stays as it is. Streaming and software rasterization are future stages after T20.

## Open questions

- ORCA: denoiser (own A-SVGF extracted into a shared module vs NRD, licence incompatible with Apache 2.0) and TLAS policy for indirect lighting → `docs/architecture/orca.md`. Also decide whether T15 is in scope, since it is path-traced GI.
- `GLSLIncludeProcessor`: a relative `#include` reached through another relative include (two levels deep) resolves against the wrong base and silently returns empty content (found in T13 Step 4b). Until fixed in its own task, keep shader includes one level deep from the stage file.
