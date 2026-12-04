# Cerberus — TODO

Status as of 2026-12-03. This file is the single source of truth for **what is being done now and in what order**. The how is in `docs/`:

| Folder | Contents |
|---|---|
| `docs/architecture/` | How the engine works and why: stable design, updated when a task changes it |
| `docs/tasks/` | One file per task (spec + progress log + result). `docs/tasks/done/` = closed tasks |
| `docs/benchmarks/` | One file per measured topic, with methodology, tables and interpretation |
| `docs/reference/` | External papers and talks (PDF), e.g. `ORCA_SIGGRAPH_2026.pdf` |

## Now

**Priority (Adrian, 2026-12-03): back to the original plan.** T13 recovery R1 (revert the cluster-instanced draw, code) → R2 (docs) → T7 steps 3-6 → T8 → T9 → … One step at a time: plan → diff → Adrian tests and approves → next step. Claude Code never commits and never runs benchmarks (CLAUDE.md §1). Read **Scope rules** below before proposing any design change.

0. **T13 recovery** — revert `673ee0f1` (non-indexed cluster-instanced draw) and keep everything else. See Progress → Recovery in `docs/tasks/done/T13-gpu-instancing.md`.
   - [ ] **R1 (code):** `git revert --no-commit 673ee0f1` limited to `Cerberus/`; re-add only the `VisibleMeshlet` type (C++ + GLSL, no buffers). Acceptance: `git diff 9a83555d -- Cerberus/` shows only those lines. Adrian: build, image identical to the T6 baseline in Compact with "Draw by meshlet" off and on, Vulkan validation clean.
   - [ ] **R2 (docs):** T7 §4 + steps 3-6 restored (indexed, one command per meshlet); `git mv` T13 to `docs/tasks/done/`; `git rm docs/architecture/gpu-instancing.md` (summarised in `gpu-driven-pipeline.md` → Draw submission); benchmark doc closed without numbers.
1. **T7 steps 3-6** (after R1/R2 and T7 step 0) — work items + `DispatchIndirect` + `MeshletCull` writing `VisibleMeshlet` + one indexed command per meshlet → frustum per meshlet + subgroup compaction → cone → benchmark (Adrian). See `docs/tasks/T7-meshlets.md`.
2. **T14 — `Render()` readability (Hybrid)** — committed (`9a83555d`); Adrian ran the editor on top of it. Image check across Off / ZeroInstance / Compact is covered by R1's validation.
3. **Docs restructure** — `docs/tasks/chore-docs-restructure.md` (Claude Code: moves and merges; does not touch code).
4. **T7 step 0 (blocking)** — finish validating T6 before meshlets. Re-checked 2026-12-01 by code/docs review only (no engine run that pass — see `docs/tasks/T7-meshlets.md` Progress for the full write-up):
   - [x] "Debug: visualize culling" confirmed working (two bugs found and fixed: missing bind-group `Update()`, missing `vkCmdSetLineWidth`).
   - [ ] "Debug: sphere sanity stats" on Bistro (only confirmed in a 30-instance scene) — still needs a manual run; no new code touches this.
   - [ ] `tools/screenshot-diff/diff.py` on the 3 cameras × Off / ZeroInstance / Compact (only Street view × ZeroInstance done: pixel-identical) — still needs a manual run.
   - [ ] With "Debug: visualize culling" in Street view, check whether the **cascade 0** frustum covers visible geometry — still needs a manual run.
   - [x] Explain the 0 % culling of the main view in "Close-up (foliage)" — already answered in `docs/benchmarks/instance-culling.md`'s existing Interpretation section (lines 58-59, pre-existing from T6, not from this pass): Bistro's exterior+interior bounds fit inside every saved camera's frustum regardless of position, so pure frustum culling has nothing to remove there. Holds independently of the Near-plane fix (that fix only changes the near plane); doc itself still unconfirmed end-to-end (next item).
   - [ ] Update `docs/benchmarks/instance-culling.md` with the final results — still pending; needs the 3 unchecked items above first.
5. **T7 step 1** — meshoptimizer vendored (fork, submodule) + meshlets built and index-reordered per submesh, confirmed on Bistro (52124 + 15497 meshlets, sane stats; see `docs/tasks/T7-meshlets.md`). Pending: confirm image in Forward and the path tracer (only Hybrid checked), and the full camera sweep (only Street view checked) — unchanged, no new code addresses this.
6. **T7 step 2** — GPUMeshlet table in GeometryPool (32B bounds + parallel 8B range table) + GPUInstanceData at 176B + "Debug: visualize meshlets". Two real bugs found and fixed: `gl_PrimitiveID` needs the SPIR-V Geometry capability (worked around with a `flat` `gl_VertexIndex` varying instead), and the new meshlet buffers were missing `VK_BUFFER_USAGE_TRANSFER_DST_BIT` (`StorageBufferUsage` case in `GPUBuffer.cpp`). Headless Bistro smoke test clean (no validation errors). Pending: manual visual confirmation of the debug view and GeometryPool stats in the editor (see `docs/tasks/T7-meshlets.md`). A further commit (`0a31036`, Adrian) added an optional "Draw by meshlet" per-meshlet indirect-draw path on top of step 2's table — code-reviewed 2026-12-01, consistent with step 2's data (reuses `MeshletRange`, keeps push-constant/static_assert pairs in lockstep, off by default); not run or visually confirmed either.
7. **Mesh binary cache** (new, split out of T7 step 1's original scope) — not started. `MeshSource` fully re-imports via Assimp *and* rebuilds meshlets on every load; no binary cache of vertex/index/meshlet data exists today (`AssetSerializer`'s `.meta` only stores import settings). Needed so Bistro's cold-load time doesn't keep growing as more per-load work (meshlets, eventually more) gets added. Design not started.

## Roadmap

| ID | Task | Status | Doc |
|---|---|---|---|
| T1 | Repo hygiene | Closed | `docs/tasks/done/T1-repo-hygiene.md` |
| T2 | Benchmark capture | Absorbed by T5 | `docs/tasks/done/T2-benchmark-capture.md` |
| T3 | GeometryPool + vertex pulling via BDA | Done | `docs/tasks/done/T3-geometry-pool.md` |
| T4 | GPU instance data + DrawIndexedIndirect | Done | `docs/tasks/done/T4-instances-indirect.md` |
| T5 | Bistro, alpha mask, buckets, benchmark, Forward baseline | Done | `docs/tasks/done/T5-bistro-baseline.md` |
| T6 | Hybrid skeleton + RenderGraph buffers + GPU instance culling | Done; re-validation in T7 step 0 | `docs/tasks/done/T6-gpu-instance-culling.md` |
| T7 | Meshlets (meshoptimizer) + two-stage culling (frustum + cone), indexed draw per meshlet | **In progress: steps 1-2 done; steps 3-6 after T13 recovery** | `docs/tasks/T7-meshlets.md` |
| T8 | Two-phase HZB occlusion culling | Planned | — |
| T9 | Visibility buffer + material resolve + thin GBuffer + deferred lighting | Planned | — |
| T10 | RT shadows with ray query from the GBuffer + alpha test | Planned | — |
| T11 | TLAS culling by caster volume + per-frame rebuild + metrics | Planned (may go inside T10) | — |
| T12 | Mesh shaders: the natural evolution of meshlet processing, against VS + MDI | Planned; priority re-evaluated after T7's benchmark (step 6) | — |
| T13 | GPU instancing: submesh-merge removed, `Render()` build-skip; cluster-instanced draw tried and reverted | **Closing: recovery R1/R2** | `docs/tasks/done/T13-gpu-instancing.md` |
| T14 | `Render()` readability (Hybrid): split the ~470-line function into small private helpers, zero behavior change | Committed (`9a83555d`); mode-by-mode image check in R1 | `docs/tasks/T14-render-readability.md` |
| T15 | ORCA: sparse paths + world-space radiance cache (indirect lighting) | Design reference ready; breakdown proposed, not authorised. Depends on T9, T10 and a TLAS policy for indirect | `docs/architecture/orca.md` |

Cut order if the schedule tightens: RTAO → T7's cone culling. T12's place is decided after T7 step 6. T8, T9 and T10–T11 are never cut.

## Scope rules (Adrian, 2026-12-03)

- Each task delivers what its Spec says. A new design point (submission path, instancing, bucketing, index compaction, anything not in the Spec) needs its own task and Adrian's explicit approval first. This applies to proposals from Claude (chat) and Claude Code alike.
- No change to the raster submission path without a profile that shows a submission problem. The baseline for any raster comparison is the T6 indexed per-instance path.
- The visible-meshlet list (`VisibleMeshlet { InstanceIndex, MeshletIndex }`) is the visibility contract; raster paths consume it and do not change its meaning.
- Do not optimise a stage before the stage that feeds it exists (e.g. submission before meshlet culling).

## Out of scope (v2)

Cluster LOD DAG (with meshoptimizer's `clusterlod`), software raster, geometry streaming and compression, clustered lighting for local lights, RT reflections / RTGI / ReSTIR, FSR, VSM, skinning. The path tracer's A-SVGF denoiser stays as it is.

## Open questions

- ORCA: denoiser (own A-SVGF extracted into a shared module vs NRD, licence incompatible with Apache 2.0) and TLAS policy for indirect lighting → `docs/architecture/orca.md`. Proposal: a "shared denoiser + Hybrid inputs" task before T15.
- Scope: ORCA (path-traced GI) contradicts "RTGI out of scope" in v2; decide whether T15 goes into v2.
- Cascade 0: whether its split covers visible geometry (T7 step 0).
- `GLSLIncludeProcessor`: a relative `#include` reached through another relative include (two levels deep) resolves against the wrong base and silently returns empty content (found in T13 Step 4b). Until fixed in its own task, keep shader includes one level deep from the stage file (relevant to T7 step 4's shared cull include).
