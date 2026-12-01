# ORCA — Online Radiance Cache Acceleration

**Status: design reference only.** Do not implement without an authorised task (T15 in `TODO.md`).

Source: Jon Greenberg (EA SEED), "Speeding up Path Tracing via ORCA (Online Radiance Cache Acceleration)", SIGGRAPH 2026 Advances in Real-Time Rendering in Games — `docs/reference/ORCA_SIGGRAPH_2026.pdf`.

## What it is

ORCA speeds up the **indirect path tracing** of a frame by tracing real paths in only a small fraction of pixels and reconstructing the rest from a world-space radiance cache built in the same frame.

- **Sparse pixels** (~1/16 = 6.25 % by default): full indirect paths. Their first hits and radiance fill the cache.
- **Reconstruction pixels** (the rest): trace **one ray** from the GBuffer, look its hit up in the cache, and use the cached radiance as the "tail" of the path (an idea borrowed from VCM/MLT).
- **No temporal state:** the cache is rebuilt from scratch every frame. No history or lighting latency. Misses are typically < 1–2 % and can be left to the denoiser or traced.
- The GBuffer is still rasterised and direct lighting is computed separately; ORCA only covers the indirect part of the path.

## Algorithm per frame

```text
1. Choose sparse pixels      noise (FAST) vs per-pixel probability; specular heuristics; rebalancing to a budget
2. Sparse PT                 full paths from the chosen pixels (4 bounces in F1)
3. Identify + allocate       first hit of each sparse path → voxel in the GPU hash map, at ALL scales
4. Store                     sparse path radiance into the smallest voxels (16.16 fixed point, atomics)
5. Downrez (×5)              aggregate each voxel into its parent at the next coarser scale
6. Reconstruction rays       1 ray per reconstruction pixel, from the GBuffer
7. Connect                   look the hit up from small to large voxels until a match is found
8. Light hits / misses       radiance × throughput stored at classification time
9. → denoiser
```

## Key pieces

| Piece | Detail in the paper |
|---|---|
| GPU hash map | Key = position quantised to the voxel scale + direction quantised (octahedral, 4 bits → 256 slots) + scale. Two hashes: address and checksum; collisions resolved by linear probing with `atomicCompSwap` |
| Memory coherence | Normal and scale go only into the checksum, not into the address. **Coarse spatial binning:** M bins (e.g. 17), position quantised to voxelSize × N (e.g. 32) to choose the bin |
| Voxel hierarchy | Sizes 8^A..8^B (e.g. A = −2, B = 3); every first hit is inserted at all scales. Lookups go from fine to coarse |
| First hit only | Avoids aggregation errors and tunnelling through thin walls; the incoming direction is part of the hash |
| Specular heuristics | Specular pixels get more probability of being sparse (based on throughput/fresnel and roughness) |
| Budget rebalancing | Sum the per-pixel probabilities of the frame, divide by the budget and scale them: the path count stays stable (~84k for 1536×864) |
| Variance scoring (optional) | Per-pixel score from temporal moments; falls back to the heuristics when confidence is low |
| Artifacts | Fireflies: weight by p during downrez (or clamp). Visible voxels in reflections: dither the quantisation on Find (not on Insert) [Binder2018] |
| SHARC (optional) | In F1 it complements: SHARC (10 bounces, long-lived) adds back the energy of truncated tails; ORCA (4 bounces, instantaneous) does the reconstruction |

## Published numbers

| Case | Indirect PT without ORCA | With ORCA |
|---|---|---|
| Xbox Series X, 1536×864, basic | 14.2 ms | 5.04 ms (~83k sparse paths of 1.33 M) |
| Same, specular heuristics | 14.2 ms | 6.49 ms (~162k paths) |
| Same, shiny view without rebalancing | 14.2 ms | 10.64 ms (~330k paths) |
| Same, with rebalancing | 14.2 ms | 7.26 ms (~84k paths) |
| F1 25, PS5 Pro, 1080p (PT total) | 38.42 ms (frame 52.45 ms) | 7.42 ms (frame 21.75 ms) |
| F1 25, PS5 Pro, 864p (PT total) | — | 5.01 ms (frame 14.31 ms) |

Excluding the PT itself, the largest cost is **tracing the reconstruction rays** (~1–3 ms). The author notes that ORCA had not shipped yet in F1.

## Fit with Cerberus

| ORCA needs | In Cerberus today | Gap |
|---|---|---|
| GBuffer (position, normal, material) for reconstruction rays | T9 (thin GBuffer) | Depends on T9 |
| Indirect PT with materials and vertex fetch | `PathTracerSceneRenderer` (RT pipeline, BDA, BSDF, NEE for the sun) | Port it into the hybrid's indirect branch as a sparse PT; the path tracer stays as the reference |
| RT scene with off-screen and occluded geometry | TLAS for the path tracer (full) | **Not** the T11 caster-volume TLAS; needs its own policy (radius/far field) |
| Alpha test in RT | Flags ready since T5; implemented in T10 | Depends on T10 |
| GPU hash map + per-scale lists + atomics | — | New: compute passes, buffers tracked in RenderGraph (T6 already tracks buffers) |
| Denoiser | A-SVGF frozen in the path tracer | **Main risk**: ORCA hands its output to a denoiser. Decide whether to reuse A-SVGF in the hybrid or keep ORCA without one in a first version |
| Direct lighting separate | Sun + RT shadows (T10) | Fits: ORCA only does indirect |

## Denoiser (prerequisite)

ORCA hands its output to a denoiser; the paper does not say which one each integration uses. Its signal differs from the path tracer's: ~6 % of pixels with full paths (high variance) and ~94 % reconstructed from the cache (low variance but biased, possible voxel shapes). The denoiser has to know which pixels are which, so it does not trust the low variance of the reconstructed ones.

| Option | Pros | Cons |
|---|---|---|
| Own A-SVGF, extracted from `PathTracerSceneRenderer` into a shared module | Already demodulates diffuse/specular; own code (portfolio); serves the path tracer and ORCA | Has known artifacts that must be fixed first; the Hybrid needs motion vectors and mesh IDs (add them in T9) |
| NVIDIA NRD (REBLUR/RELAX, SIGMA for shadows), [github.com/NVIDIA-RTX/NRD](https://github.com/NVIDIA-RTX/NRD) v4.18.0 | Industry standard, mature, Vulkan via NRI or a native integration | **NVIDIA RTX SDKs license (proprietary):** it cannot be subject to an open-source licence or be redistributed as source. It clashes with a public Apache-2.0 repo; at most an optional submodule, off by default. Inputs: MV, normal+roughness, viewZ, hit distance |

Decision pending. Recommendation: a task "shared denoiser + Hybrid inputs" before T15 that fixes the A-SVGF artifacts once; NRD only as an optional comparison, outside the repo.

## Proposed breakdown (not authorised)

1. **Indirect PT baseline in Hybrid:** full-resolution indirect from the GBuffer, using the path tracer's BSDF/materials. Measures the "without ORCA" cost against the path tracer.
2. **ORCA core:** pixel selection at fixed rate (1/16), GPU hash map, insertion at all scales, downrez, reconstruction rays and connection. No heuristics.
3. **Quality:** specular heuristics + budget rebalancing + Find dithering.
4. **Denoise and comparison:** against the path tracer in reference mode, same cameras; benchmark in `docs/benchmarks/orca.md`.

Each block is a task with its own Spec/Progress/Result. Dependencies: T9, T10 and a TLAS policy for indirect lighting.

## References (cited in the paper)

- Binder et al., "Fast Path Space Filtering by Jittered Spatial Hashing", SIGGRAPH 2018 Talks — https://doi.org/10.1145/3214745.3214806
- Binder et al., "Massively Parallel Path Space Filtering", 2021 — https://doi.org/10.48550/arXiv.1902.05942
- Georgiev et al., "Light Transport Simulation with Vertex Connection and Merging", TOG 2012 — https://doi.org/10.1145/2366145.2366211
- Veach, Guibas, "Metropolis Light Transport", SIGGRAPH 1997 — https://doi.org/10.1145/258734.258775
- Hammersley et al., "EA Sports F1 25: Path Tracing at 200mph", GDC 2026 — https://gdcvault.com/play/1035693/EA-Sports-F1-25-Path
- Crassin et al., voxel cone tracing, I3D 2011 — https://doi.org/10.1145/1944745.1944787
- Donnelly et al., filter-adapted spatiotemporal sampling (FAST noise) — https://doi.org/10.1145/3651283
- NVIDIA SHARC (spatial hash radiance cache), used together with ORCA in F1.
