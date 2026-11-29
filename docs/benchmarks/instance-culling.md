# Week 2 — GPU instance frustum culling (T6)

Scene: Bistro (exterior + interior, 3653 mesh instances, 3,878,729 triangles). Renderer: Hybrid (`HybridDeferredSceneRenderer`). Resolution: 2560x1440, Release, present mode Immediate. GPU: NVIDIA GeForce RTX 3080. 3 cameras x 3 modes (`Off`, `GPU-ZeroInstance`, `GPU-Compact`), 300 sample frames each, 3 repeated runs (`Benchmarks/week2-instance-culling/run{1,2,3}.csv`). Only 3 benchmark cameras are currently saved for this scene (`Bistro.benchmark.yaml`), not the 4 the task doc anticipated — a 4th wasn't added since choosing that view is a content decision, not part of this task.

## Frame time (mean of 300 samples, averaged over the 3 runs)

| Camera | Off (ms) | GPU-ZeroInstance (ms) | GPU-Compact (ms) | Improvement (ZeroInstance) |
|---|---|---|---|---|
| Street view | 2.185 | 1.870 | 1.868 | 14.4% |
| Wide view (square) | 2.199 | 1.877 | 1.875 | 14.6% |
| Close-up (foliage) | 2.189 | 1.895 | 1.878 | 13.4% |

Run-to-run variance is under 1% for every cell (see the three CSVs), so these are already stable. ZeroInstance and Compact land within noise of each other for all 3 cameras — the "visible counts consistent" / "same image as ZeroInstance" acceptance check holds here too (see below).

## Visible instances / triangles (main view and per cascade)

From the real GPU readback (`submitted_instances`/`submitted_triangles`, `culling=GPU` rows), out of 3653 instances / 3,878,729 triangles total:

| Camera | View | Visible instances | Visible triangles |
|---|---|---|---|
| Street view | main (PreDepth/Forward) | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |
| Street view | cascade 0 | 0 / 3653 (100% culled) | 0 / 3,878,729 |
| Street view | cascade 1-3 | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |
| Wide view (square) | main | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |
| Wide view (square) | cascade 0 | 0 / 3653 (100% culled) | 0 / 3,878,729 |
| Wide view (square) | cascade 1-3 | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |
| Close-up (foliage) | main | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |
| Close-up (foliage) | cascade 0 | 28 / 3653 (99.2% culled) | 241,777 / 3,878,729 |
| Close-up (foliage) | cascade 1-3 | 3653 / 3653 (0% culled) | 3,878,729 / 3,878,729 |

Identical between ZeroInstance and Compact for every camera/view (e.g. Street view's main-view sum is 18265 visible instances either way, matching the FrameTotal row's `submitted_instances`).

## InstanceCull GPU time

| Camera | CullClear | InstanceCull | InstanceCullReadback |
|---|---|---|---|
| Street view | 0.0014-0.0027 ms | 0.0060-0.0074 ms | 0.0020-0.0021 ms |
| Wide view (square) | 0.0014-0.0023 ms | 0.0060-0.0065 ms | 0.0020-0.0029 ms |
| Close-up (foliage) | 0.0014 ms | 0.0060 ms | 0.0020 ms |

All three culling passes together cost ~0.01 ms/frame — negligible next to the ~0.3 ms a fully-culled shadow cascade saves.

## PreDepth/Shadow/Forward, Off vs GPU (Street view, representative of all 3 cameras)

| Pass | Off (ms) | GPU-ZeroInstance (ms) | GPU-Compact (ms) |
|---|---|---|---|
| PreDepth (main view) | 0.361 | 0.362 | 0.360 |
| Shadow[0] (cascade 0) | 0.328 | 0.0012 | 0.0000 |
| Shadow[1] (cascade 1) | 0.353 | 0.360 | 0.357 |
| Shadow[2] (cascade 2) | 0.337 | 0.335 | 0.325 |
| Shadow[3] (cascade 3) | 0.325 | 0.327 | 0.334 |
| ForwardGeometry (main view) | 0.408 | 0.400 | 0.407 |

PreDepth, cascades 1-3, and ForwardGeometry are within noise of their Off baseline (nothing there got culled, so there is nothing to save); essentially the entire frame-time win comes from cascade 0 collapsing to an early return (`RenderShadowPass` skips the draw when its indirect count is 0).

## Interpretation

- Every improvement measured here comes from shadow cascade 0, not from the main camera view: across all 3 saved cameras, the main view's PreDepth/Forward passes submit the full 3653 instances regardless of culling, because Bistro's exterior+interior bounding volume fits inside each camera's frustum at these positions/FOVs. Frustum culling has nothing to remove there.
- This matches the task doc's prediction exactly: a camera that sees the whole building (interior included) doesn't get cheaper just because the GPU can skip individual off-screen instances — the hidden interior geometry is still *inside* the frustum, just occluded. Pure frustum culling can't tell the difference; that is HZB/occlusion's job (week 3), not this task's.
- Cascade 0 is the one view small/tight enough (closest to the camera) to actually exclude geometry, so it is the only place this task's culling shows up — fully culled for Street view/Wide view (nothing near the camera casts into that slice from these positions), 99% culled for Close-up (foliage), where the camera is close enough to the geometry that cascade 0's tight slice mostly misses it too.
- Net effect: ~13-15% frame-time improvement for all 3 cameras, entirely attributable to skipping one of four shadow cascades, with the InstanceCull/CullClear/Readback overhead itself negligible (~0.01 ms/frame) and ZeroInstance vs Compact statistically indistinguishable.
- A camera that actually looks away from part of the building (so the main view's frustum excludes real geometry) would be a more informative 4th benchmark camera for week 3's HZB work, but choosing one is a content/scene decision outside this task's scope.

## Bug found and fixed during this task

Writing these numbers out (rather than only eyeballing the ImGui panel, as steps 2-3 did) surfaced two pre-existing bugs in the stats pipeline that happened to make every `submitted_instances`/`submitted_triangles` GPU-culling value read back as exactly 0, independent of camera or compaction mode:

1. **`RenderGraph::Compile()`'s pass-culling root detection** (`Cerberus/src/Renderer/RenderGraph/RenderGraph.cpp`) only ever treated a pass as a root if it wrote a tracked resource. `InstanceCullReadback` only *reads* the count buffer (its real output, the CPU-visible readback buffer, isn't itself an imported graph resource), so nothing could ever reach it by the backward-reachability walk, and it was being silently culled out of every frame's command buffer — its GPU→CPU copy never actually ran. Fixed by also treating a pass with no write access as a root (its only reason to exist is an external side effect the graph can't track).
2. **Missing cache invalidation before the CPU read** (`Cerberus/src/Renderer/Culling/InstanceCulling.cpp`, `Cerberus/src/Renderer/Memory/ResourceAllocator.{h,cpp}`): the `VMA_MEMORY_USAGE_GPU_TO_CPU` readback buffer is host-visible but not necessarily host-coherent, so a CPU read right after `MapMemory()` can see stale (all-zero) data even once the GPU's copy has completed and its fence was waited on. Fixed with a new `ResourceAllocator::InvalidateMemory()` wrapper around `vmaInvalidateAllocation`, called before the `memcpy` in `ReadVisibleCounts`.

Neither bug affected the rendered image (the indirect-args buffer that actually drives drawing was never touched by either issue) — only the readback stats used for debug display and this benchmark were wrong. Fixed at the root rather than worked around, since both are now the engine's first real users of pass-culling-with-no-write-access and of a GPU→CPU readback buffer respectively.

## Acceptance criteria

- Identical image, Culling Off vs GPU, at the 3 saved cameras: confirmed visually in step 2/3 validation and unaffected by this step's CSV/readback-only changes.
- Synchronization validation clean on Bistro: confirmed (Debug + Vulkan validation layers, full 3-camera x 3-mode sweep, zero validation messages beyond the pre-existing benign `UNASSIGNED-CoreValidation-DrawState-InvalidRenderpass` warning present before this task).
- Visible instances/triangles, GPU time of InstanceCull, and Off vs GPU pass timings: tabulated above.
- Write-up: this file.

## Addendum: T7 Step 0 validation (docs/tasks/T7-step0-resumen.md)

T7's blocking Step 0 required actual validation tooling for the "identical image"/"visible counts consistent" claims above, not just eyeballing — none of it existed yet (no CPU-reference check, no screenshot diff, no debug-line draw of the frustums/bounds). Building a temporary CPU-reference check surfaced a real, previously-unnoticed bug: `BuildCullView`'s Near plane used the OpenGL `z ∈ [-w,w]` convention (`rowW + rowZ`) instead of this engine's Vulkan `z ∈ [0,w]` one (`rowZ`) — harmless in practice because shadow cascades already skip the Near plane test entirely (`CullView_SkipNearPlane`) and the main view never has geometry behind its own near plane in Bistro, but a real bug nonetheless. Fixed. The CPU-reference tool itself was removed once it had done its job (two implementations of the same test to keep in sync forever isn't worth it once the one bug it existed to catch is fixed and confirmed).

With an actual screenshot-diff tool now in place (`tools/screenshot-diff/diff.py`), Street view's Off vs GPU-ZeroInstance claim above is now backed by a real pixel comparison, not just a visual check: **0 / 3,686,400 pixels differing**. The sphere sanity stats and the debug-line frustum/AABB visualization are built and compile/run cleanly (sphere stats already confirmed sane in a test scene), and the same screenshot diff still needs running for the other 2 cameras and Compact mode — see `docs/tasks/T7-step0-resumen.md` for the full write-up and the exact pending checklist.
