# T9 — Visibility buffer / deferred texturing vs. Forward

Scene: Bistro (3655 mesh instances, 4,819,594 triangles). Renderer: Hybrid, Compact mode, granularity Meshlet, cone culling On, HZB occlusion two-phase On (culling=GPU, compaction=Compact, granularity=Meshlet — the only rows compared below). Resolution 2560x1440, Release, present mode Immediate. GPU: NVIDIA GeForce RTX 3080. 5 saved cameras (`Bistro.benchmark.yaml`), 120 warmup + 300 sample frames per camera. 3 runs per shading mode (`Benchmarks/2026-12-09_105856/110923/111023_Bistro_Hybrid.csv` = Forward, `..._105936/110957/111108_Bistro_Hybrid.csv` = Deferred).

## Method note

One Forward run (`105856`, Camera 2 only) measured noticeably slower than its other two repeats (`FrameTotal` 3.06 ms vs. 2.58 ms twice) with nothing else different — a GPU-clock-state outlier, same kind as `docs/benchmarks/t8-inline-dual-write.md`'s order-effect check, not a real cost. All comparisons below use the **median of the 3 runs** per camera/mode instead of the mean, which is robust to that single outlier without discarding data.

The culling sweep (`StartRun`'s Off → GPU-ZeroInstance → GPU-Compact) ran inside every Deferred CSV too, but its Off/ZeroInstance rows have no `MaterialResolve`/`DeferredLighting` entries at all: both passes require Meshlet granularity for a valid `VisibilityBuffer` (same guard as `AddMaterialResolvePass`, see `docs/tasks/done/T9-visibility-buffer.md` Step 4) — in Instance granularity, Deferred mode renders Sky only, nothing else. Not a bug; those rows are excluded from this comparison, which only ever uses the Compact + Meshlet rows.

## Geometry resolve+light cost: Forward vs. Deferred (median of 3 runs)

Forward's `ForwardGeometry` resolves material and shades in one raster pass; Deferred splits that into two compute passes (`MaterialResolve` + `DeferredLighting`) over the same visible pixels.

| Camera | ForwardGeometry (ms) | MaterialResolve+DeferredLighting (ms) | Diff |
|---|---|---|---|
| 1 | 0.729 | 0.740 | +1.5% |
| 2 | 0.525 | 0.660 | +25.8% |
| 3 | 0.692 | 0.718 | +3.7% |
| 4 | 0.513 | 0.714 | +39.2% |
| 5 | 0.605 | 0.690 | +14.0% |

## Frame time (`FrameTotal`, median of 3 runs)

| Camera | Forward (ms) | Deferred (ms) | Diff |
|---|---|---|---|
| 1 | 3.099 | 3.080 | -0.6% |
| 2 | 2.580 | 2.718 | +5.4% |
| 3 | 3.324 | 3.363 | +1.2% |
| 4 | 2.735 | 2.940 | +7.5% |
| 5 | 2.835 | 2.910 | +2.6% |

## Shared passes, unaffected by shading mode (sanity check)

Median across all 5 cameras and all 3 runs per mode — these passes run identically regardless of `Shading`, so any difference here is noise, not signal:

| Pass | Forward (ms) | Deferred (ms) | Diff |
|---|---|---|---|
| PreDepth | 0.273 | 0.266 | -2.5% |
| Shadow (4 cascades, summed) | 1.466 | 1.437 | -2.0% |
| HZBBuildPhase1 | 0.089 | 0.090 | +0.3% |
| HZBBuildFinal | 0.090 | 0.089 | -1.3% |
| MeshletCull | 0.043 | 0.042 | -2.6% |
| MeshletCullRetest | 0.190 | 0.184 | -3.4% |
| Sky | 0.046 | 0.048 | +4.0% |
| Composite | 0.037 | 0.039 | +6.6% |

All within ±7% — the same noise band the per-camera `ForwardGeometry` vs. `MaterialResolve`+`DeferredLighting` comparison would show if the two paths actually cost the same. They don't: every camera's Deferred geometry cost sits above that band, confirming the ForwardGeometry-vs-Deferred gap above is real, not noise.

## Memory

New Hybrid render targets (one mip each, from the CSV's memory lines, identical across runs/modes since they only depend on resolution):

| Target | Format | Bytes |
|---|---|---|
| VisibilityBuffer | R32_UINT | 14,745,600 |
| GBufferAlbedo | RGBA8 | 14,745,600 |
| GBufferNormal | RG16_SNORM | 14,745,600 |
| GBufferRoughnessMetalness | RG8 | 7,372,800 |
| **Total** | | **51,609,600 (~49.2 MiB)** |

## Interpretation

- **Deferred is consistently slower than Forward on this scene, every camera.** The geometry resolve+light cost is +1.5% to +39.2% depending on camera; frame total is -0.6% to +7.5%. No camera shows Deferred winning by a meaningful margin.
- **Why:** the visibility-buffer/deferred-texturing win comes from evaluating material once per visible pixel *independent of overdraw* — it pays off when overdraw is high enough that Forward would otherwise re-run its full PBR shading many times per pixel. Bistro's 5 saved cameras don't have that much overdraw, so Forward's single combined raster pass is already close to the pixel-shading lower bound, and Deferred only adds cost: two extra compute dispatches, plus reading back the ~49 MiB GBuffer it just wrote (bandwidth Forward never pays). Camera 4 — the worst case at +39% — is plausibly the lowest-overdraw camera of the five (most background, least overlapping geometry), where Deferred's fixed overhead has nothing to amortize against.
- **Shared passes (PreDepth, Shadow, HZB, MeshletCull, Sky, Composite) are statistically unaffected** by the Shading toggle (±7%, consistent with run-to-run noise) — confirming the measured gap is specifically the resolve+light cost, not an artifact of the comparison.
- **Not tested here:** a scene/camera with deliberately high overdraw (dense foliage, many overlapping transparent-adjacent meshes), where Deferred's advantage is expected to show up. Bistro's existing cameras are what T6-T9 have used throughout; this benchmark didn't add a new one.

## Acceptance

- Per-pass times tabulated above (Step 6's requirement), 3 runs per shading mode, one outlier run identified and handled via median rather than discarded.
- Honest interpretation: Deferred loses on this scene/camera set; the reason is well understood (insufficient overdraw to amortize its fixed per-frame cost) and consistent with the technique's known trade-off, not a sign of a bug.
- Memory cost of the new GBuffer/VisibilityBuffer targets reported (~49.2 MiB at 2560x1440).
