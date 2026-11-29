# Cerberus — TODO

Status as of 2026-11-29. This file is the single source of truth for **what is being done now and in what order**. The how is in `docs/`:

| Folder | Contents |
|---|---|
| `docs/architecture/` | How the engine works and why: stable design, updated when a task changes it |
| `docs/tasks/` | One file per task (spec + progress log + result). `docs/tasks/done/` = closed tasks |
| `docs/benchmarks/` | One file per measured topic, with methodology, tables and interpretation |
| `docs/reference/` | External papers and talks (PDF), e.g. `ORCA_SIGGRAPH_2026.pdf` |

## Now

1. **Docs restructure** — `docs/tasks/chore-docs-restructure.md` (Claude Code: moves and merges; does not touch code).
2. **T7 step 0 (blocking)** — finish validating T6 before meshlets:
   - [x] "Debug: visualize culling" confirmed working (two bugs found and fixed: missing bind-group `Update()`, missing `vkCmdSetLineWidth`).
   - [ ] "Debug: sphere sanity stats" on Bistro (only confirmed in a 30-instance scene).
   - [ ] `tools/screenshot-diff/diff.py` on the 3 cameras × Off / ZeroInstance / Compact (only Street view × ZeroInstance done: pixel-identical).
   - [ ] With "Debug: visualize culling" in Street view, check whether the **cascade 0** frustum covers visible geometry. If it is 100 % culled and the image doesn't change, the problem is the cascade splits, not the culling.
   - [ ] Explain the 0 % culling of the main view in "Close-up (foliage)".
   - [ ] Update `docs/benchmarks/instance-culling.md` with the final results.
3. **T7 step 1** — meshoptimizer vendored (fork, submodule) + meshlets built and index-reordered per submesh, confirmed on Bistro (52124 + 15497 meshlets, sane stats; see `docs/tasks/T7-meshlets.md`). Pending: confirm image in Forward and the path tracer (only Hybrid checked), and the full camera sweep (only Street view checked).
4. **T7 step 2** — GPUMeshlet table in GeometryPool (32B bounds + parallel 8B range table) + GPUInstanceData at 176B + "Debug: visualize meshlets". Two real bugs found and fixed: `gl_PrimitiveID` needs the SPIR-V Geometry capability (worked around with a `flat` `gl_VertexIndex` varying instead), and the new meshlet buffers were missing `VK_BUFFER_USAGE_TRANSFER_DST_BIT` (`StorageBufferUsage` case in `GPUBuffer.cpp`). Headless Bistro smoke test clean (no validation errors). Pending: manual visual confirmation of the debug view and GeometryPool stats in the editor (see `docs/tasks/T7-meshlets.md`).
5. **Mesh binary cache** (new, split out of T7 step 1's original scope) — not started. `MeshSource` fully re-imports via Assimp *and* rebuilds meshlets on every load; no binary cache of vertex/index/meshlet data exists today (`AssetSerializer`'s `.meta` only stores import settings). Needed so Bistro's cold-load time doesn't keep growing as more per-load work (meshlets, eventually more) gets added. Design not started.

## Roadmap

| ID | Task | Status | Doc |
|---|---|---|---|
| T1 | Repo hygiene | Closed | `docs/tasks/done/T1-repo-hygiene.md` |
| T2 | Benchmark capture | Absorbed by T5 | `docs/tasks/done/T2-benchmark-capture.md` |
| T3 | GeometryPool + vertex pulling via BDA | Done | `docs/tasks/done/T3-geometry-pool.md` |
| T4 | GPU instance data + DrawIndexedIndirect | Done | `docs/tasks/done/T4-instances-indirect.md` |
| T5 | Bistro, alpha mask, buckets, benchmark, Forward baseline | Done | `docs/tasks/done/T5-bistro-baseline.md` |
| T6 | Hybrid skeleton + RenderGraph buffers + GPU instance culling | Done; re-validation in T7 step 0 | `docs/tasks/done/T6-gpu-instance-culling.md` |
| T7 | Meshlets (meshoptimizer) + two-stage culling (frustum + cone) | **In progress: steps 1-2 done, step 3 next** | `docs/tasks/T7-meshlets.md` |
| T8 | Two-phase HZB occlusion culling | Planned | — |
| T9 | Visibility buffer + material resolve + thin GBuffer + deferred lighting | Planned | — |
| T10 | RT shadows with ray query from the GBuffer + alpha test | Planned | — |
| T11 | TLAS culling by caster volume + per-frame rebuild + metrics | Planned (may go inside T10) | — |
| T12 | Mesh shaders vs VS + MDI | Optional — first to be cut | — |
| T13 | *Not defined* | — | — |
| T14 | *Not defined* | — | — |
| T15 | ORCA: sparse paths + world-space radiance cache (indirect lighting) | Design reference ready; breakdown proposed, not authorised. Depends on T9, T10 and a TLAS policy for indirect | `docs/architecture/orca.md` |

Cut order if the schedule tightens: T12 → RTAO → T7's cone culling. T8, T9 and T10–T11 are never cut.

## Out of scope (v2)

Cluster LOD DAG (with meshoptimizer's `clusterlod`), software raster, geometry streaming and compression, clustered lighting for local lights, RT reflections / RTGI / ReSTIR, FSR, VSM, skinning. The path tracer's A-SVGF denoiser stays as it is.

## Open questions

- ORCA: denoiser (own A-SVGF extracted into a shared module vs NRD, licence incompatible with Apache 2.0) and TLAS policy for indirect lighting → `docs/architecture/orca.md`. Proposal: a "shared denoiser + Hybrid inputs" task before T15.
- Scope: ORCA (path-traced GI) contradicts "RTGI out of scope" in v2; decide whether T15 goes into v2.
- T13 and T14: content.
- Cascade 0: whether its split covers visible geometry (T7 step 0).
