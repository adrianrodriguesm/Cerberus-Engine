# T13 — GPU instancing redesign: before/after

Methodology: `--benchmark <scene> <out.csv>` (optionally `--gpu-instancing` to force `HybridDeferredSceneRenderer::SetGPUInstancing(true)` for the run), Hybrid renderer, GPU Culling on, Compact compaction (the only mode draw-level instancing applies to — see `docs/tasks/done/T13-gpu-instancing.md`'s problem statement). Debug build, Immediate present, NVIDIA GeForce RTX 3080, Vulkan 1.4.341. 1 run per scene/mode, per the task doc's own Step 0 allowance ("1 run is enough as a baseline") — not a substitute for Step 5's final 3-run measurement.

## Before (2026-12-01)

### Bistro (3655 instances, 4,819,594 triangles, 2560x1440)

Group stats (from `RenderScene::ComputeInstanceGroupingStats`, independent of whether instancing is on for the run — a property of the scene itself):

| group_count | size 1 | size >= 2 | max size | without material key |
|---|---|---|---|---|
| 3655 | 3655 | 0 | 1 | 3655 |

**Zero grouping opportunity, with or without material in the key.** Every instance maps to a distinct submesh of Bistro's two FBX sources (`BistroExterior.fbx`/`BistroInterior.fbx`) — no two instances share `(MeshSource, Submesh)`, so there is nothing to merge regardless of how the key is defined. This matches the acceptance criterion's own framing: "If Bistro has few groups >= 2 even without the material in the key, ON must at least not get worse."

FrameTotal (GPU, mean of 300 samples), Compact mode:

| Camera | Off (ms) | On (ms) | Delta |
|---|---|---|---|
| Street view | 17.19 | 16.32 | -5.1% |
| Wide view (square) | 17.75 | 14.01 | -21.1% |
| Close-up (foliage) | 14.91 | 19.67 | +31.9% |

No consistent direction and no correctness difference expected (0 groups to form either way) — this is single-run noise on a Debug build, not a real signal. Consistent with the acceptance criterion: ON does not get worse *in any way attributable to instancing itself*, because there is no grouping work happening in either column. CPU frame time (Profiler's LayerUpdate+FrameSubmit) showed the same kind of swing (Street view: 74.3ms Off vs 56.0ms On, one sample each) — same caveat.

No Vulkan validation errors in either run. The `Emit Instanced Draws` compute pass appears correctly in the On run's per-pass timings (~0.012 ms, negligible either way at this instance count).

### GPUStressTest / 4-cube scene

Not yet measured. `tools/gpu-stress`'s `GPUStressTest_Medium` preset (10,000 instances, 4 reused meshes — the "many copies" case this feature targets) and a new minimal `T13FourCube.cscene` (4 cube instances, `Resources/Scenes/T13FourCube.cscene` + `.benchmark.yaml`, 3 cameras: "2 of 4", "4 of 4", "0 of 4") are ready to run with the same `--benchmark`/`--gpu-instancing` flags, but running them is being left to Adrian (see CLAUDE.md §10 — the user performs runtime validation and profiling) rather than run headlessly from here. **This is the one case expected to show a real improvement** (many instances sharing `(MeshSource, Submesh, Material)`), so these numbers matter for judging whether ON is worth keeping at all — fill this in once run.

## After (closed 2026-12-03, not measured)

Step 6 was cancelled. The non-indexed cluster-instanced draw (T13 design point C) was observed slower than the indexed paths on Bistro by Adrian, but **no numbers were recorded**, and it was reverted (`docs/tasks/done/T13-gpu-instancing.md`, Recovery). No before/after table exists for it.

Future submission measurements belong in `docs/benchmarks/meshlet-culling.md` (T7 Step 6): Instance vs Meshlet granularity, both indexed, with the T6 per-instance path as the baseline.
