# Cerberus — TODO

Status as of 2026-11-29. This file is the single source of truth for **what is being done now and in what order**. The how is in `docs/`:

| Folder | Contents |
|---|---|
| `docs/architecture/` | How the engine works and why: stable design, updated when a task changes it |
| `docs/tasks/` | One file per task (spec + progress log + result). `docs/tasks/done/` = closed tasks |
| `docs/benchmarks/` | One file per measured topic, with methodology, tables and interpretation |

## Now

1. **Docs restructure** — `docs/tasks/chore-docs-restructure.md` (Claude Code: moves and merges; does not touch code).
2. **T7 step 0 (blocking)** — finish validating T6 before meshlets:
   - [ ] "Debug: sphere sanity stats" on Bistro (only confirmed in a 30-instance scene).
   - [ ] `tools/screenshot-diff/diff.py` on the 3 cameras × Off / ZeroInstance / Compact (only Street view × ZeroInstance done: pixel-identical).
   - [ ] With "Debug: visualize culling" in Street view, check whether the **cascade 0** frustum covers visible geometry. If it is 100 % culled and the image doesn't change, the problem is the cascade splits, not the culling.
   - [ ] Explain the 0 % culling of the main view in "Close-up (foliage)".
   - [ ] Update `docs/benchmarks/instance-culling.md` with the final results.

## Roadmap

| ID | Task | Status | Doc |
|---|---|---|---|
| T1 | Repo hygiene | Closed | `docs/tasks/done/T1-repo-hygiene.md` |
| T2 | Benchmark capture | Absorbed by T5 | `docs/tasks/done/T2-benchmark-capture.md` |
| T3 | GeometryPool + vertex pulling via BDA | Done | `docs/tasks/done/T3-geometry-pool.md` |
| T4 | GPU instance data + DrawIndexedIndirect | Done | `docs/tasks/done/T4-instances-indirect.md` |
| T5 | Bistro, alpha mask, buckets, benchmark, Forward baseline | Done | `docs/tasks/done/T5-bistro-baseline.md` |
| T6 | Hybrid skeleton + RenderGraph buffers + GPU instance culling | Done; re-validation in T7 step 0 | `docs/tasks/done/T6-gpu-instance-culling.md` |
| T7 | Meshlets (meshoptimizer) + two-stage culling (frustum + cone) | **In progress: step 0** | `docs/tasks/T7-meshlets.md` |
| T8 | Two-phase HZB occlusion culling | Planned | — |
| T9 | Visibility buffer + material resolve + thin GBuffer + deferred lighting | Planned | — |
| T10 | RT shadows with ray query from the GBuffer + alpha test | Planned | — |
| T11 | TLAS culling by caster volume + per-frame rebuild + metrics | Planned (may go inside T10) | — |
| T12 | Mesh shaders vs VS + MDI | Optional — first to be cut | — |
| T13 | *Not defined* | — | — |
| T14 | *Not defined* | — | — |
| T15 | ORCA sparse paths | Not defined; do not implement without an authorised task | `docs/architecture/orca.md` |

Cut order if the schedule tightens: T12 → RTAO → T7's cone culling. T8, T9 and T10–T11 are never cut.

## Out of scope (v2)

Cluster LOD DAG (with meshoptimizer's `clusterlod`), software raster, geometry streaming and compression, clustered lighting for local lights, RT reflections / RTGI / ReSTIR, FSR, VSM, skinning. The path tracer's A-SVGF denoiser stays as it is.

## Open questions

- ORCA: reference (paper/talk), scope and dependencies → `docs/architecture/orca.md`.
- T13 and T14: content.
- Cascade 0: whether its split covers visible geometry (T7 step 0).
