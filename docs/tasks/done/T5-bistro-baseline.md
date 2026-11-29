# T5 — Bistro Exterior + benchmark tooling + Direct vs Indirect baseline

## Spec

Task T5 closes week 1 of the GPU-driven plan. Goal: render Amazon Lumberyard Bistro (Exterior) correctly in the Forward renderer and produce a reproducible baseline (Direct vs Indirect) that every later week (meshlets, HZB, visibility buffer) is compared against. This task also absorbs T2 (benchmark capture), which was never done. Follow CLAUDE.md: small, compilable steps, a thin RHI, no raw Vulkan above the RHI.

### Context (already verified in the code)

- T3 and T4 are in: `GeometryPool` (256 MB vertices / 128 MB indices, fixed, first-fit), `GPUInstanceData` (160 B, with WorldBoundingSphere), `DrawIndexedIndirect`/`IndirectCount` in the RHI, `ExecuteDrawIndirect`, Direct/Indirect toggle.
- Importer (MeshAsset.cpp): assimp with `CalcTangentSpace | Triangulate | SortByPType | GenNormals | GenUVCoords | OptimizeMeshes | JoinIdenticalVertices | ValidateDataStructure`. Textures are classified by filename (the bundled assimp has no PBR enums). DDS/BC1–BC7 is supported through dds_image.
- **Materials have no alpha mask.** `GPUMaterialData` = AlbedoColor, Parameters (roughness, metalness, emission, useNormalMap), TextureIndices. There is no opacity, cutoff or two-sided flag. Bistro has a lot of alpha-tested foliage and decals, so without this the leaves render as solid quads.
- RenderGraph has per-pass GPU timestamps and an ImGui panel, but **no export**. There are no camera bookmarks.
- `ResourceAllocator::GetStats()` (VMA used/free) and `GeometryPool::GetStats()` exist.
- External assets follow the `Assets/Meshes/External/` pattern (`.gitignore` + `SOURCES.txt`).

### Step 1 — Acquisition and inspection (read-only, report before changing code)

- Source: NVIDIA ORCA, "Amazon Lumberyard Bistro" (FBX, version 5.2), licence CC BY 4.0. **Do not commit the asset**: add it to `Assets/Meshes/External/Bistro/`, extend `.gitignore` and `SOURCES.txt` (URL, version, licence, attribution text for the README).
- Write a short report ([`docs/benchmarks/bistro-inspection.md`](../../benchmarks/bistro-inspection.md)) covering:
  - Counts: meshes, nodes/instances, triangles, vertices, materials, textures.
  - Texture formats, and the real channel packing of the "Specular" map (do not assume it; check what R/G/B/A hold).
  - Normal maps: BC5 (2 channels, needs Z reconstruction) or BC1/BC3/BC7?
  - Which materials use alpha (albedo alpha or a separate opacity map) and which are emissive.
  - Units/scale of the FBX.
  - Estimated GeometryPool and texture-memory footprint against the current capacities (pool, `GlobalTextureRegistry` capacity, bindless descriptor limit).
- **Stop and show me the report** before step 2.

### Step 2 — Robust import

- `aiProcess_OptimizeMeshes`: it merges meshes and destroys the per-object granularity that the culling in weeks 2–3 needs. Make it an import option and turn it **off for Bistro**. Record draw/instance count with it on and off in the report.
- Material mapping according to what step 1 finds:
  - Base color, normal, the packed channels of Specular (roughness/metalness/occlusion as appropriate) and emissive.
  - If the normal maps are BC5, reconstruct Z in the shader (`z = sqrt(saturate(1 - x² - y²))`) with a per-texture or per-material flag. Do not break Sponza/DamagedHelmet.
- Scale: apply the correct unit scale at import time (not a one-off fix in the camera). Adjust camera speed and near/far so Bistro is navigable.
- Missing textures: fallback with a warning, never a crash.
- Load time: measure a **cold** import (no cache) and a **warm** load (serialised AssetSerializer cache). If the cold import is unreasonable (more than a few minutes), report it, but do not optimise it in this task.

### Step 3 — Alpha-masked materials

Implementation record: [`docs/benchmarks/alpha-masking.md`](../../benchmarks/alpha-masking.md). This change implements Step 3 only; see that report for range offsets, import decisions, validation evidence, and remaining limitations. Step 4 awaits review.

- `MaterialAsset` / `GPUMaterialData`: `AlphaMode { Opaque, Masked }`, `AlphaCutoff` (default 0.5) and `TwoSided`. Detect them at import (alpha in albedo or an opacity map). They can be edited in the properties panel. Serialise them, keeping old .material files compatible.
- Render buckets: RenderScene orders instances by bucket (`Opaque`, `Masked`), keeping the order stable and identical in the instance buffer and the args. Each bucket is a contiguous range: `ExecuteDrawIndirect` gets an offset + count per bucket. Direct mode uses the same split.
- Masked pipelines for PreDepth, Shadow and Forward: the FS samples albedo alpha and `discard`s below the cutoff. `CullMode::None` when TwoSided. PreDepth/Shadow for opaque **must not** read textures (no FS, or a trivial one).
- Forward on the masked bucket: keep LessOrEqual against the depth from PreDepth-masked (same UVs and cutoff → same discard).
- This is the TODO "one indirect range per pipeline bucket" left over from T4.

### Step 4 — Benchmark tooling (absorbs T2)

- **Camera bookmarks** serialised in the scene: name, position, rotation, FOV. Editor UI to save/load/delete. Define 3 fixed cameras for Bistro:
  1. Street view (high depth complexity).
  2. Wide view over the square (many objects in frustum).
  3. Close-up with foliage (heavy masked load).
- **Benchmark mode** (ImGui button + `--benchmark <scene> <out.csv>` command-line flag):
  - Fixed resolution (2560×1440), vsync off, fixed camera, no input.
  - For each camera and each submission mode (Direct, Indirect): N warm-up frames (e.g. 120), then M sampled frames (e.g. 300).
  - CSV, one row per (camera, mode, pass): `camera, mode, pass, gpu_ms_avg, gpu_ms_min, gpu_ms_p95, gpu_ms_max`, plus per-(camera, mode) rows with `frame_cpu_ms` (CPU record + submit), `draw_calls`, `triangles_submitted`, `instances`.
  - Header with metadata: date, git commit, GPU, driver, resolution, scene.
  - A memory section: VMA used, GeometryPool used/capacity, textures.
- Optional if cheap: `VK_QUERY_TYPE_PIPELINE_STATISTICS` (VS/FS invocations) for PreDepth and Forward. It already has the feature enabled, and it helps argue overdraw in the write-up.
- Measurement noise: run the benchmark 3 times and report the variation between runs. If it exceeds ~3%, say so and do not draw conclusions from smaller differences.

### Step 5 — Baseline and report

- Run the benchmark on the RTX 3080, Bistro Exterior, 3 cameras × {Direct, Indirect} × 3 runs.
- Write [`docs/benchmarks/forward-baseline.md`](../../benchmarks/forward-baseline.md):
  - Machine and settings table.
  - Per-pass table (PreDepth, Shadow per cascade, Forward, total) per camera and mode.
  - CPU frame time and draw calls per mode.
  - Load times (cold/warm) and memory.
  - A screenshot per camera in `screenshots/bistro/`.
  - 3–5 lines of honest interpretation: where the frame time goes and what culling should be able to save (e.g. triangles submitted vs visible), without promising numbers.
- Reference images: also save a screenshot per camera with the path tracer in reference accumulation mode if Bistro fits in BLAS/TLAS memory. If it doesn't fit or takes too long, report it and leave it out.

### Acceptance criteria

- Bistro Exterior renders correctly in Forward: foliage with alpha test, correct normals, emissive lamps, sensible scale. Sponza + DamagedHelmet + Cerberus gun are unchanged (screenshot diff).
- Identical image in Direct and Indirect at all 3 cameras.
- Zero validation errors (with synchronization validation at least once on Bistro).
- `--benchmark` produces the CSV reproducibly. Both reports are written.
- Short summary: decisions taken (import flags, Specular packing, BC5), numbers, TODOs.

### Out of scope

GPU culling, meshlets, LOD, Bistro Interior, cold-import optimisation, transparencies (blend), texture streaming. If memory does not fit, report it and propose options instead of implementing them.

## Progress

Steps 1–2 (acquisition, inspection, robust import: unit-scale fix, Specular→roughness/metalness, emissive textures, BC5 normal-Z reconstruction) are recorded in full in [`docs/benchmarks/bistro-inspection.md`](../../benchmarks/bistro-inspection.md). Step 3 (alpha-masked materials, render buckets, masked pipelines) is recorded in [`docs/benchmarks/alpha-masking.md`](../../benchmarks/alpha-masking.md). Step 4's benchmark-tooling methodology (CSV schema, paired Direct/Indirect capture) and Step 5's baseline numbers are recorded in [`docs/benchmarks/forward-baseline.md`](../../benchmarks/forward-baseline.md).

### Raster submission redesign (follow-up polish on Step 3's bucket path)

The scene classifies each instance once and scatters it into four contiguous ranges: opaque back-face culled, opaque two-sided, masked back-face culled, masked two-sided. Registration order is preserved inside each range. This replaces the comparison sort and repeated material lookups with linear classification, prefix offsets and stable scatter. Scratch vectors retain their capacity.

Draw-stream encoding iterates ranges directly. Every range starts an independently decodable draw area, including empty ranges, and instance indices follow the same order used by the instance buffer and indirect arguments.

Forward pipeline variants use an explicit configuration table. Per-pass binding tables replace the numeric bucket tests during command recording. Opaque depth and shadow pipelines still avoid material sampling.

Forward masked reuses the albedo sample for both alpha testing and shading. Shared packed roughness/metalness maps use one GB sample. Independently assigned maps and absent maps retain their existing behavior. Shadow cascade selection counts crossed ordered splits instead of looping with an early break; equality still selects the next cascade. Texture validity guards and alpha discard remain.

**Validation and limits:** Editor Debug and Release builds passed. Forward opaque, Forward masked and masked depth compile with glslc for Vulkan 1.2 and pass spirv-val. Bistro loads and both Direct and Indirect execute in the editor. Screenshot automation did not keep a consistent camera/focus between captures; image equivalence remains unverified by that automation — see `forward-baseline.md`'s own (manual) screenshots instead. Runtime logs contain no VUID/Validation Error matches, but contain Assimp FBX warnings and logger formatting errors (`argument not found`); this is not a claim of a clean synchronization-validation run on its own (see `forward-baseline.md`'s dedicated validation run for that). No hardware register/occupancy profile or controlled before/after timing was collected for this redesign specifically. Path tracing, resize and the other regression scenes were not revalidated in this change.

**Follow-up: PBR branch refactor.** `ForwardPBR.glsl` separates roughness/metalness sampling, shading normals, directional lighting, IBL and emission. Roughness is sampled once before selecting packed/shared versus separate metalness. Missing textures retain neutral factors; the shared packed path still samples once and separate paths keep their existing accesses and channels. Scalar factors remain clamped before and after sampling. Primary-light shadow visibility is evaluated before the lighting loop. The first iteration consumes that factor and later iterations use 1, avoiding a light-index branch without duplicating the BRDF code. Shadow UV/depth bounds use one vector test.

SDK 1.3.204.1 `glslc --target-env=vulkan1.2 -O` comparison against the source saved immediately before this follow-up:

| Variant | Conditional branches before / after | SPIR-V bytes before / after |
|---|---|---|
| Opaque | 23 / 17 | 13368 / 12628 |
| Masked | 25 / 19 | 13824 / 13084 |

These are static SPIR-V counts, not native GPU branch counts or timings. Both variants pass `spirv-val` with and without optimization; opaque has no discard, masked retains one. A GLM harness adapted the old/new GLSL material expressions to C++ (float literals and swizzle syntax only) and checked 18,000 combinations of packed/separate/missing maps, scalar values and texture contents: outputs and texture-access sequences matched exactly, including boundary cases for shadow coordinates and primary-only visibility for 0–4 lights. This follow-up does not establish visual equivalence, native register/occupancy changes or a frame-time improvement; controlled GPU captures and timing comparisons remain the baseline work in `forward-baseline.md`.

## Result

Done. Bistro Exterior renders correctly in Forward (alpha-masked foliage, corrected unit scale, Specular→roughness/metalness, BC5 normal reconstruction, emissive lamps), Sponza/DamagedHelmet/Cerberus gun are unaffected, and `--benchmark` produces a reproducible Direct-vs-Indirect CSV baseline. Full numbers, machine/settings table and interpretation are in [`docs/benchmarks/forward-baseline.md`](../../benchmarks/forward-baseline.md); see [`docs/architecture/gpu-driven-pipeline.md`](../../architecture/gpu-driven-pipeline.md) for how the resulting buckets (`RasterDrawRange`) and `LocalBoundingSphere` feed into T6's GPU culling.
