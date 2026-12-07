# T8 — Inline dual-write (single accumulated Forward draw vs. double draw)

Scene: Bistro (3655 mesh instances, 4,819,594 triangles). Renderer: Hybrid, Compact mode, granularity Meshlet, cone culling On, HZB occlusion two-phase On. Resolution 2560x1440, Release, present mode Immediate. GPU: NVIDIA GeForce RTX 3080. 5 saved cameras (`Bistro.benchmark.yaml`), 120 warmup + 300 sample frames per camera. 4 runs per side (`Benchmarks/before_run{1-4}_Bistro_Hybrid.csv`, `after_run{1-4}_Bistro_Hybrid.csv`).

"Before" has no clean git snapshot of its own (the dual-write shader/SceneVisibility support predates this specific sub-step and stayed in place); it was reconstructed by temporarily reinstating Forward's second draw over the retest-only buffers and removing the new RenderGraph `WriteBuffer`/`ReadWriteBuffer` declarations on top of the real, approved code, with an exact backup/restore/diff verification before and after each measurement pass (see this task's Progress section).

## Correctness (certain — zero variance across all 8 runs)

| Camera | Draw calls before→after | Submitted instances/triangles |
|---|---|---|
| 1-5 | 8 → 4 (every run) | identical before vs. after, every run |

`MeshletsCulledByFrustum`/`MeshletsCulledByCone` also identical before vs. after on every camera/run. Debug + Vulkan validation layers on the real "after" code: 0 `SYNC-HAZARD` messages, only the pre-existing benign `UNASSIGNED-CoreValidation-DrawState-InvalidRenderpass` warning already documented in `docs/benchmarks/instance-culling.md`.

## Frame time / FPS (mean of 4 runs, `FrameTotal`, Meshlet+HZB)

| Camera | Before (ms) | Before (FPS) | After (ms) | After (FPS) |
|---|---|---|---|---|
| Camera 1 | 2.982 | 335.3 | 3.175 | 315.0 |
| Camera 2 | 2.535 | 394.4 | 2.628 | 380.6 |
| Camera 3 | 3.109 | 321.7 | 3.378 | 296.0 |
| Camera 4 | 2.590 | 386.2 | 2.751 | 363.5 |
| Camera 5 | 2.728 | 366.5 | 2.801 | 357.0 |
| **Mean** | **2.789** | **358.6** | **2.947** | **339.4** |

`ForwardGeometry` pass alone (same 4-run mean): before 0.48-0.68 ms, after 0.53-0.78 ms depending on camera (+6% to +15%).

## Order-effect check (not a real regression)

Runs 1-3 had every "after" run execute chronologically before every "before" run. The pattern above (after uniformly slower) looked backwards for a change that halves draw calls over identical submitted geometry, so run 4 reversed the order (before first, after second):

| Camera | Before (ms/FPS) | After (ms/FPS) | Delta |
|---|---|---|---|
| Camera 1 | 3.245 / 308.2 | 2.912 / 343.4 | -10.3% |
| Camera 2 | 2.674 / 373.9 | 2.465 / 405.7 | -7.8% |
| Camera 3 | 2.985 / 335.0 | 3.165 / 315.9 | +6.0% |
| Camera 4 | 2.496 / 400.6 | 2.645 / 378.1 | +5.9% |
| Camera 5 | 2.923 / 342.1 | 2.704 / 369.8 | -7.5% |

With the order reversed, the sign flips per camera (no longer uniform), which rules out a real code-caused regression or improvement — the uniform +6%/+15% from runs 1-3 was run-order/GPU-clock-state noise on a shared desktop machine, not something this change caused. There is no plausible mechanism for it to be real: submitted instances/triangles are identical before and after, so the GPU rasterizes/shades the same geometry either way: only the number of indirect draw submissions differs (half), which at 4 extra draws/frame on an RTX 3080 is far smaller than the measured noise floor here.

## Interpretation

- **Reliable result:** draw calls halved, geometry/culling stats unchanged (no missing geometry — the risk flagged when this step was approved), zero new synchronization issues.
- **Not demonstrated:** a measurable frame-time win at Bistro's scale. The benefit of this step is structural (single source of truth for the accumulated buffer, correct stats, half the indirect submissions) rather than a proven performance gain; a real measurement would need a properly controlled, interleaved methodology (idle GPU before each run, many more repeats) beyond what this comparison did.

## Acceptance

- Correctness (submitted geometry, culling stats): confirmed identical, all 8 runs.
- Synchronization: confirmed clean (Debug + validation layers).
- Frame-time/FPS: tabulated above; no reliable before/after signal at this scale (see order-effect check).
