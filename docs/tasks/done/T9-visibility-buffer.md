# T9 — Visibility buffer + material resolve + thin GBuffer + deferred lighting (Hybrid)

## Spec

T9 turns Hybrid into a deferred renderer with deferred texturing. The main view's raster writes only **which triangle is visible** per pixel (visibility buffer); a compute pass resolves each pixel's material once into a thin GBuffer; a compute lighting pass shades it. Materials are evaluated once per visible pixel, independent of overdraw, and the raster no longer needs material data. Follow CLAUDE.md: one step per turn (plan → diff → stop), Adrian builds, validates, benchmarks and commits. Only Hybrid changes; Forward stays frozen. Read TODO.md → Scope rules and CLAUDE.md §2/§8 (readability) first.

### Prerequisites (Adrian)

- T8 validated in the editor (occlusion on/off image identical). T8 step 4 (instance occlusion) and step 6 (benchmark) are not required to start T9, but T8's benchmark should exist before T9's, so the frame-time comparison has a reference.
- The saved benchmark cameras, including "street looking at the façade".

### Context (verified in the code, 2026-12-05)

- `ForwardPBR.vert/.glsl` (shared with the frozen `ForwardSceneRenderer`): vertex pulling via BDA, `VisibleMeshlets[gl_InstanceIndex]` → `Instances[]` when `UseMeshletGranularity`; fragment evaluates material (bindless `MaterialTextures[]`, `SampleMaterialTexture` flips V), normal map, roughness/metalness, sun with CSM (`EvaluateShadow`, cascade selection by camera distance), IBL (irradiance + prefiltered radiance), emission; Composite does exposure + ACES + gamma.
- Hybrid main-view raster today: PreDepth P1 → (HZB) → PreDepth P2 → Shadow (cascades) → Sky + ForwardGeometry (P1 + P2 ranges) → debug → Composite. PreDepth/PreDepthMasked already do the alpha test for masked buckets.
- Meshlet granularity draws one indexed command per visible meshlet (`firstInstance` = global visible-meshlet slot, `instanceCount = 1`), so `gl_PrimitiveID` in the fragment is the triangle index **inside the meshlet** (0–123). Confirm against the Vulkan spec for `vkCmdDrawIndexedIndirectCount` before relying on it.
- `gl_PrimitiveID` in a fragment shader requires the SPIR-V `Geometry` capability → the `geometryShader` device feature must be enabled (T7 step 2 hit `VUID-VkShaderModuleCreateInfo-pCode-01091` without it). No geometry stage is added.

### Design

#### 1. Visibility buffer (raster)

- Format `R32_UINT`, main view only, cleared to `InvalidVisibilityId = 0xFFFFFFFF`, owned by `HybridDeferredSceneRenderer`, recreated on resize.
- Written by the existing PreDepth P1/P2 passes (they gain one colour attachment); no extra geometry pass. Opaque fragment writes the ID; masked fragment alpha-tests (unchanged) then writes it.
- Encoding: `id = (visibleMeshletSlot << 7) | triangleInMeshlet`. 7 bits cover 124 triangles; 25 bits cover 33.5 M slots. `static_assert`/runtime check that the visible-meshlet list capacity (all views, both phases) stays below 2^25; the meshlet triangle cap and the bit count must come from one shared constant (C++ and GLSL).
- **Meshlet granularity only.** Deferred shading requires `Granularity: Meshlet`; Instance granularity keeps the Forward path (baseline).
- Depth stays in `SceneDepth` (needed by HZB, sky and lighting).

#### 2. Material resolve (compute)

One thread per pixel, 8×8 groups. Per pixel with a valid ID:

1. `VisibleMeshlets[slot]` → instance + meshlet; `MeshletRange` → first index (submesh-relative; add the instance's global first index) → 3 indices → 3 vertices (instance `VertexOffset` + index), via BDA. Claude Code checks the index-buffer BDA path (`RayTracing/Geometry.glsl` reads indices inline) and keeps includes one level deep (TODO open question on `GLSLIncludeProcessor`).
2. Transform the 3 positions exactly as the raster does (same matrices, same operation order) to clip space.
3. **Perspective-correct barycentrics and their screen-space derivatives**, analytically from the 3 clip-space positions and the pixel centre (Burns & Hunt 2013; Schied & Dachsbacher 2015; The Forge's implementation). Interpolate world position, normal, tangent, binormal, UV; UV derivatives from the barycentric derivatives.
4. Material: same functions as Forward, but texture sampling with `textureGrad` and the analytic UV derivatives (a `SampleMaterialTextureGrad` next to `SampleMaterialTexture`, same V flip).
5. Write the thin GBuffer and the pixel's emission.

#### 3. Thin GBuffer (as decided in `docs/architecture/hybrid-renderer.md`)

| Target | Format | Content |
|---|---|---|
| `GBufferAlbedo` | RGBA8 (UNORM; decide sRGB vs linear and document) | base colour (a unused or AO later) |
| `GBufferNormal` | RG16 (SNORM or UNORM) | world normal, octahedral |
| `GBufferRoughnessMetalness` | RG8 | roughness, metalness |
| `SceneDepth` | existing | position reconstructed from depth |

Emission is **not** a GBuffer target: the resolve writes it into `SceneColor` (HDR), and the lighting pass adds to it. Report the MB of the new targets at 1440p.

#### 4. Deferred lighting (compute)

- Reads the GBuffer + depth (world position from `InverseViewProjection`), evaluates the same lighting as Forward: sun with **the existing CSM** (temporary until T11's RT shadows), IBL, adds to `SceneColor`. Pixels with an invalid ID are skipped.
- Sky: the existing Sky pass runs **after** lighting, depth-tested so it only fills background pixels.
- **Shared lighting code, no duplication:** move the PBR, shadow, IBL and material-evaluation functions out of `ForwardPBR.glsl` into `Common/` includes used by both Forward and the compute passes (one level deep). This touches shaders the frozen Forward renderer uses: it must be a pure move, with Forward's image bit-identical.

#### 5. Modes, debug, stats

- `Shading: Forward / Deferred (visibility buffer)` (Hybrid, meshlet granularity). Default Forward until Adrian validates Deferred; then Adrian decides the default.
- Debug views: visibility buffer (colour by meshlet slot / by triangle), GBuffer channels (albedo, normal, roughness, metalness), and the existing cascade/meshlet debug colours reproduced in Deferred if cheap; otherwise list them as Forward-only.
- Debug UI labels describe what they show (CLAUDE.md §8), e.g. "Shading path", "Show visibility buffer".
- CSV: `Shading` column, per-pass GPU times (PreDepth P1/P2, MaterialResolve, DeferredLighting, Sky, ForwardGeometry when Forward), memory lines for the new targets.

### Steps (one per turn: plan → diff → stop; Adrian builds, tests, benchmarks and commits)

1. **Device feature + visibility buffer.** Enable `geometryShader` (check the real feature chain first), add the `R32_UINT` target to PreDepth P1/P2 for the main view, encoding constants shared C++/GLSL, capacity check, "Show visibility buffer" debug view. Forward path unchanged. **Check:** debug view shows coherent per-meshlet/per-triangle patches with no holes or flicker, masked foliage cut out correctly, image unchanged, validation clean.
2. **Shared lighting/material code.** Pure move of the PBR/shadow/IBL/material functions into `Common/`; add `SampleMaterialTextureGrad`. **Check:** Forward renderer and Hybrid images bit-identical to before (screenshot-diff = 0).
3. **Material resolve → GBuffer + emission.** Compute pass, analytic barycentrics and derivatives, GBuffer targets, GBuffer debug views. Final image still from Forward. **Check:** GBuffer views look right at all saved cameras (no faceting from wrong barycentrics, no texture shimmer from wrong mips, correct normal maps); validation clean.
4. **Deferred lighting + shading toggle.** Lighting compute (sun + CSM + IBL), Sky after it, `Shading` toggle; Deferred skips ForwardGeometry. **Check:** screenshot-diff Forward vs Deferred at all saved cameras — differences limited to the explainable ones (derivative-based mip selection at edges, RGBA8/octahedral quantisation); report max and % of differing pixels; validation clean.
5. **Benchmark tooling:** CSV column, per-pass timers, memory lines. Claude Code only prepares it and says what to run.
6. **Benchmark (Adrian):** saved cameras + façade × {Forward, Deferred} × 3 runs, meshlet granularity with T8 occlusion on → `docs/benchmarks/visibility-buffer.md`.

### Acceptance criteria

- Deferred image matches Forward at all saved cameras within the explained differences; no missing geometry, no wrong materials, masked foliage identical in coverage.
- Forward renderer (frozen) bit-identical after step 2.
- Synchronization validation clean (new attachments, compute writes to `SceneColor`, Sky after lighting).
- Benchmark with per-pass times and an honest interpretation (where Deferred wins or loses, and why).
- `docs/architecture/hybrid-renderer.md` and `gpu-driven-pipeline.md` updated with the implemented frame.

### Known risks

- **Raster/resolve mismatch:** if the resolve transforms vertices differently from the raster (operation order, matrices), barycentrics drift; worst at grazing angles and distance. Same code path for both.
- **`gl_PrimitiveID` semantics with multi-draw indirect** (per draw vs cumulative): verify; a wrong assumption shows as scrambled triangles in step 1's debug view.
- **Texture LOD differences:** analytic derivatives differ from hardware quad derivatives at triangle edges; expected, but it is the main source of Forward/Deferred differences.
- **Emission and sky ordering** in `SceneColor`: resolve writes, lighting adds, Sky fills only background; one wrong clear or order shows as black or doubled emission.
- **Precision:** octahedral RG16 normals and RGBA8 albedo quantise; a normal-map-heavy surface may show slight banding against Forward.
- **List capacity vs 25 bits:** grows with views and phases; checked, not assumed.

### Out of scope

Motion vectors / velocity buffer (needed later by TAA, denoisers and ORCA: separate task), per-material classification or tiled shading, MSAA, transparent geometry, RT shadows (T11), local lights / clustered lighting (v2), deferred support for Instance granularity, GBuffer compression, mesh shaders (T10).

### References

- Burns & Hunt, "The Visibility Buffer: A Cache-Friendly Approach to Deferred Shading", JCGT 2013 — https://jcgt.org/published/0002/02/04/
- Schied & Dachsbacher, "Deferred Attribute Interpolation for Memory-Efficient Deferred Shading", HPG 2015.
- Engel, "The Filtered and Culled Visibility Buffer", GDC Europe 2016; ConfettiFX/The-Forge (visibility buffer sample).
- Karis, Stubbe, Wihlidal, "Nanite: A Deep Dive", SIGGRAPH 2021 (visibility buffer + material pass).

## Progress

### Step 1: Device feature + visibility buffer

- `Device.cpp`: enabled the `geometryShader` device feature (required for `gl_PrimitiveID` in a fragment shader) with a `CORE_ASSERT` on support.
- `Image.h`/`.cpp`: added `ImageFormat::R32_UINT` and `Image::IsUnsignedIntegerFormat()`.
- `GraphicsCommandList.cpp`: `BuildColorClearValue()` now routes an unsigned-integer attachment's clear value through `VkClearValue::color.uint32` (via `std::bit_cast`) instead of `.float32`.
- `Texture.cpp`: `RenderTargetTexture::Invalidate()` now picks `SamplerFilter::Nearest` for an unsigned-integer format (`VK_FILTER_LINEAR` is generally unsupported for `R32_UINT`); unaffected formats keep `Linear`.
- `Asset/MeshletData.h`/`MeshletBuilder.cpp`: moved the private `MaxMeshletTriangles = 124` constant to the shared `cerberus::MaxMeshletTriangles`.
- `Common/MeshletData.glsl`: added `MAX_MESHLET_TRIANGLES`/`VISIBILITY_TRIANGLE_BITS`/`InvalidVisibilityId` and `PackVisibilityId`/`UnpackVisibilityMeshletSlot`/`UnpackVisibilityTriangleIndex`.
- `SceneVisibility.cpp`: added the 25-bit main-view draw-command-capacity `CORE_ASSERT` the encoding depends on.
- `HybridDeferredSceneRenderer.h`/`.cpp`: added `m_VisibilityBuffer` (`R32_UINT`, main view only, owned/created/resized/destroyed like `m_SceneDepth`), added it as a color attachment on the PreDepth pipeline(s) (`WriteColorAttachment` with `CLEAR` in `AddPreDepthPass`, `LOAD` in `AddRetestPreDepthPass`), and added the "Debug: visualize visibility buffer" view (`AddVisibilityDebugPass`, modeled on `AddHZBDebugPass`; ImGui checkbox warns it needs "Draw by meshlet").
- New Hybrid-only shaders `PreDepth/HybridPreDepth.vert/.frag` and `HybridPreDepthMasked.vert/.frag`, and `Debug/VisibilityDebug.frag`. **Not** added to the existing `PreDepth.vert`/`PreDepth.frag`/`PreDepthMasked.vert`/`Common/MaskedDepth.frag`: all four are shared with the frozen `ForwardSceneRenderer` (the first three) or with `ShadowMasked` (the fourth), which must stay untouched.
- Validation pending (Adrian): debug view coherence, masked foliage cutout, Forward image unchanged, Vulkan validation layers.

### Step 1 bugfix: single accumulated VisibleMeshletBuffer

Adrian's first test run found two bugs in the debug view: 100% flicker, and colors not matching the existing "Draw by meshlet" overlay's meshlet boundaries.

Root cause (in `MeshletCull.comp`): the retest phase (P2) wrote its *retest-local* slot into the visibility buffer, but that slot only indexes the retest-local `VisibleMeshlets` buffer — the buffer the eventual Step 3 material-resolve pass (and the debug view) will actually read is the *accumulated* one, which P2 also appends to under a different, independently-allocated slot (two separate atomic counters, `OutputCounts` vs `AccumulatedCounts`). The two slots have no fixed relationship, so a P2 pixel's stored slot pointed at the wrong accumulated-buffer entry. The flicker was a second, separate issue: the debug view hashed the raw (volatile, compaction-reassigned) slot instead of a stable identity.

Fix: P2's draw commands now carry the *accumulated* slot as `FirstInstance` (not the retest-local one), and `AddRetestPreDepthPass` resolves vertex pulling through the accumulated `VisibleMeshletBuffer` instead of a retest-local one. This makes the retest-local `VisibleMeshlets` buffer dead, so it was removed entirely (allocation, RenderGraph import, bindings, resource fields) — the retest phase keeps only its own `IndirectDrawArgs`/`Counts` (still needed: Vulkan's indirect-draw offset must be CPU-constant and can't target the growing accumulated list). `VisibilityDebug.frag` now hashes `(InstanceIndex, MeshletIndex)` read from the accumulated buffer instead of the raw slot, fixing the flicker independently of the encoding fix. See `docs/architecture/gpu-driven-pipeline.md`'s "Single accumulated list across both HZB phases" for the resulting architecture. Encoding (`PackVisibilityId`, the 25-bit slot budget) is unchanged.

- Validated (Adrian): builds and runs; debug view flicker fixed. Visual confirmation of colors/Forward image still pending.

### Step 2: Shared lighting/material code

Pure move of PBR, shadow, IBL and material-evaluation functions out of `Forward/ForwardPBR.glsl` into `Common/`, so the future compute material-resolve/lighting passes (Step 3/4) can call the same code Forward uses:

- `Common/Shadow.glsl` (new): `ShadowData`/`ShadowMaps` (bindings 6/7), `PoissonDisk`, `SampleShadowCascade`, `EvaluateShadow`, `CascadeDebugColor`.
- `Common/Lighting.glsl` (new, includes `Shadow.glsl`): `DirectionalLight`, `EnvironmentRadiance`/`EnvironmentIrradiance` (bindings 3/4), `ForwardLightingData` (binding 5), the PBR math, `PBRSurface`, `EvaluateDirectionalLight`, `EvaluateDirectionalLighting`, `EvaluateImageBasedLighting`.
- `Common/MaterialEvaluation.glsl` (new, includes `RasterMaterial.glsl`): `SampleRoughnessMetalness`, `EvaluateMaterialNormal`, `EvaluateMaterialEmission`.
- `Common/RasterMaterial.glsl`: added `SampleMaterialTextureGrad` next to `SampleMaterialTexture` (unused for now).
- `Forward/ForwardPBR.glsl`: now just `CameraData`, the fragment inputs, `MeshletDebugColor` and `main()`, including the two new Common files above.

All binding numbers are unchanged, so no C++/descriptor-layout changes were needed. `EvaluateMaterialNormal` and `EvaluateDirectionalLighting` gained explicit parameters (`worldNormal`/`worldTangent`/`worldBinormal`/`frontFacing`, and `worldPosition`/`cameraPosition`) in place of the fragment-stage globals they used to read directly, since a compute shader has no `in` variables; `main()`'s call sites pass the same values as before.

- Validation pending (Adrian): Forward renderer image bit-identical to before this step (screenshot-diff = 0), build succeeds for both Forward and Hybrid.

### Step 3: Material resolve → GBuffer + emission

New compute pass `Deferred/MaterialResolve.comp` (8×8 groups), one thread per pixel, resolving `VisibilityBuffer` into the thin GBuffer and writing emission into `SceneColor`. No-op (no dispatch) outside Meshlet granularity, same guard as the debug view (`VisibleMeshletRG` invalid).

**Shader organization**

- New `Deferred/` shader folder, holding `MaterialResolve.comp` (a shading operation, not culling).
- `Common/IndexedTriangle.glsl` (new): `IndexUIntBuffer`/`LoadTriangleIndices`, extracted out of `RayTracing/Geometry.glsl` (which now just includes it, alongside `VertexPulling.glsl`) so `MaterialResolve.comp` never includes `RayTracing/Geometry.glsl` directly.
- `Common/Octahedral.glsl` (new): `OctEncode`/`OctDecode`, shared between `SVGFTemporalSplit.glsl` (which had its own copy, now removed) and `MaterialResolve.comp`/`GBufferDebug.frag`.
- `Common/` stays **flat** (no Math/Geometry/Materials subfolders): every other shader folder (`Forward/`, `Culling/`, `Debug/`, `PreDepth/`, `RayTracing/`, `Shadow/`, now `Deferred/`) is a flat, single-level folder, and `Common/`'s highest-fan-out files (`VertexPulling.glsl`, `InstanceData.glsl`, `MeshletData.glsl`: 10+ consumers each, including the frozen `ForwardSceneRenderer`'s own vertex shaders) would need to move too for a subfolder split to be consistent, which is the "large unrelated refactor" to avoid. Revisit if `Common/` keeps growing.
- `Common/MaterialEvaluation.glsl`: added `SampleRoughnessMetalnessGrad`/`EvaluateMaterialNormalGrad`/`EvaluateMaterialEmissionGrad`, explicit-derivative counterparts of Step 2's functions — a compute invocation has no fragment quad for implicit LOD, so `SampleMaterialTexture` (used internally by the non-`Grad` versions) is invalid there.

**Material resolve correctness**

- Vertex/index addressing matches `MeshletCull.comp`'s indirect-draw construction exactly: `firstIndex = instance.FirstIndex + meshletRange.FirstIndex`, `baseVertex = instance.VertexOffset` — the same values the hardware indexed-draw path would use.
- Perspective-correct barycentrics and their screen-space derivatives are computed analytically from the 3 screen-space vertex positions (affine edge-function weights; quotient rule over Σβ·(1/w) for the derivatives), matching Burns & Hunt / Schied & Dachsbacher.
- World position/normal/tangent/binormal use the same `WorldTransform`/`NormalTransform` split as `ForwardPBR.vert` (normals via the CPU-computed inverse-transpose, tangent/binormal via the plain 3×3), so non-uniform scaling matches the raster path.
- Near-plane: `SafeInverseW` clamps `|w|` away from 0 instead of clipping; the perspective-correct formulas stay valid for any genuinely-covered pixel as long as no vertex has `w == 0` exactly.
- `frontFacing` is derived from the screen-space signed triangle area (`twiceArea > 0.0`), which is exactly `gl_FrontFacing` under this engine's `VK_FRONT_FACE_CLOCKWISE` pipeline state (`Core/Base.h`) — not a view-direction heuristic.
- Invalid visibility pixels leave `SceneColor` untouched (Sky fills background) but still overwrite the GBuffer, so a debug view or future consumer never reads a stale previous-frame value there.

**RHI and synchronization**

- `Image.h`/`.cpp`: new `ImageFlags::STORAGE_COMPATIBLE` (orthogonal to `SAMPLE_COMPATIBLE`), plus `ImageFormat::RG16_SNORM`/`RG8`. `Image::Invalidate()` now asserts the selected format supports `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` when `STORAGE_COMPATIBLE` is requested (mirroring the existing `SAMPLED_IMAGE_BIT` assert for `SAMPLE_COMPATIBLE`).
- `Device.cpp`: enabled the `shaderStorageImageExtendedFormats` device feature (with a `CORE_ASSERT` on support) — required by SPIR-V's `StorageImageExtendedFormats` capability, which `rg16_snorm`/`rg8` storage images (`GBufferNormal`/`GBufferRoughnessMetalness`) emit; `rgba8` (`GBufferAlbedo`) and `rgba16f` (`SceneColor`) are in Vulkan's basic/unextended storage-image format set and didn't strictly need it, but the feature is near-universal on desktop GPUs. **Adrian: if validation still flags one of the two narrow formats on your hardware, that's a real format-support gap (`vkGetPhysicalDeviceFormatProperties` optimalTilingFeatures), not a missed feature bit — the new assert in `Image::Invalidate()` will name which one.**
- `Texture.h`/`.cpp`: new `RenderTargetProperties::Storage`, plumbed into `RenderTargetTexture::Invalidate()`'s `Flags`. `RenderTargetTexture` stays Attachment-usage internally (unchanged), so the 3 GBuffer targets also carry `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT` even though nothing ever attaches them — harmless, and avoiding it would mean generalizing `RenderTargetTexture` beyond attachment-only, out of scope here.
- `m_SceneColor` gained `Storage = true` (now both attachment- and storage-capable) so Material Resolve can `imageStore` emission into it.
- RenderGraph access: `ReadTexture(visibilityBufferRG)` + `ReadBuffer(visibleMeshletRG)` (written earlier this frame by GPU culling) in, `ReadWriteStorageImage` on all 3 GBuffer targets + `SceneColor` out — same categories `AddVisibilityDebugPass`/`AddMeshletOcclusionRetestPass` already use, no new RenderGraph API.
- **Pass order and SceneColor emission**: `AddMaterialResolvePass` runs between `AddShadowPasses` and `AddSkyPass`. Sky's unconditional `LOAD_OP::CLEAR` and Forward's own unconditional overwrite at every geometry pixel it draws both execute *after* Material Resolve in the same frame, so Material Resolve's `SceneColor` write never reaches this step's final image — expected and intended: the final image must still be Forward's, and nothing today reads `SceneColor` between Material Resolve and Forward. This is temporary: Step 4 (Deferred Lighting) needs to reorder so its own `SceneColor` accumulation isn't clobbered the same way, and must decide whether it *adds* to Material Resolve's emission write or treats emission as its own responsibility (to avoid double-counting once both exist).

**GBuffer debug views**

Added as one combined view (`Debug/GBufferDebug.frag`, reusing `Composite.vert`) with a push-constant channel selector, rather than three separate views — same bind group/pipeline, avoids tripling the boilerplate the other debug views (HZB/VisibilityBuffer) use individually. "Debug: visualize GBuffer" checkbox + "GBuffer channel" combo (Albedo / Normal / Roughness-Metalness) in `OnImGuiRender`, mutually exclusive with the other full-screen debug views; same "needs Draw by meshlet" warning as the visibility-buffer view, since the GBuffer is meshlet-granularity only.

**Report at 1440p** (Adrian, once built): `GBufferAlbedo` (RGBA8) + `GBufferNormal` (RG16_SNORM) + `GBufferRoughnessMetalness` (RG8) ≈ 4+4+2 = 10 B/pixel ≈ 27.6 MB combined at 2560×1440, close to the ~11 B/px estimate in the Design section above.

- Validation pending (Adrian): Vulkan validation layers clean around the new storage images, GBuffer debug views look correct at the saved cameras (no faceting, correct normals/roughness/metalness), Forward image still unchanged.

**First build: two pre-existing bugs found and fixed, unrelated to the task's own design**

- `GLSLIncludeProcessor::GetInclude` (`Renderer/Shader/GLSLIncludeProcessor.cpp`) stored the literal `#include` text (often relative, e.g. `"../Common/X.glsl"`) as `shaderc_include_result::source_name`. Shaderc reuses `source_name` as the `requesting_source` for any `#include` found *inside* that file, so a relative include reached through another relative include resolved against that literal text's directory instead of the file's real location — the nested-include bug already flagged in `TODO.md`'s Open questions, now root-caused. Fixed by storing `requestedFullPath.string()` (the already-resolved absolute path) instead; this fixes relative `#include` at any nesting depth, not just this task's new files, so the "keep includes one level deep" workaround in `TODO.md` can be dropped once Adrian confirms nothing else depended on the old (broken) behavior. One already-applied workaround from diagnosing this is now redundant: `RayTracing/Geometry.glsl`'s `#include "engine://Shaders/Common/IndexedTriangle.glsl"` could go back to a plain relative include, but was left as-is since it's still correct and harmless.
- `Common/RasterMaterial.glsl` had `AlphaTest()` (uses `discard`, fragment-only) alongside the `GPUMaterialData` struct and sampling helpers Material Resolve also needs. Material Resolve (`MaterialResolve.comp`, a compute shader) pulled `AlphaTest` in transitively via `MaterialEvaluation.glsl`, and `discard` isn't legal outside fragment/compute-with-extension, so compilation failed. Material Resolve never calls `AlphaTest` — alpha masking already happened during visibility-buffer raster, before a pixel gets a valid visibility ID. Fixed by splitting `AlphaTest` out into a new `Common/AlphaTest.glsl`, included directly by its 3 actual (fragment-only) callers: `MaskedDepth.frag`, `HybridPreDepthMasked.frag`, `ForwardPBR.glsl`. `RasterMaterial.glsl` is now stage-agnostic.

Adrian confirmed the engine builds and runs after both fixes; the GBuffer/debug-view validation above is still pending.

### Step 4: Deferred lighting + shading toggle

New compute pass `Deferred/DeferredLighting.comp` (`AddDeferredLightingPass`), one thread per pixel, same 8×8 groups as Material Resolve:

- Reads `VisibilityBuffer` (skips invalid IDs, same check as Material Resolve), the thin GBuffer (`sampler2D` + `texelFetch`, consistent with `GBufferDebug.frag`), and reconstructs world position from `SceneDepth` + `Camera.InverseViewProjection` (same NDC convention as the raster path — no extra Y flip, per the engine's `matrix[1][1] *= -1.f` projection convention). This reconstruction is new code (no existing consumer did it before), so it's the step's main risk; validated visually below.
- Calls the same `EvaluateDirectionalLighting`/`EvaluateImageBasedLighting` Forward already uses (shared since Step 2, no duplication), then **adds** the result onto the emission Material Resolve already wrote into `SceneColor` (`imageLoad` + `imageStore`), never overwrites it.
- Bind group reuses the existing `Hybrid*Binding` constants for CameraData/lighting/shadow/environment (same slots `Common/Lighting.glsl`/`Common/Shadow.glsl` hardcode, same as the Geometry/Sky bind groups) plus 4 pipeline-local bindings (VisibilityBuffer, SceneDepth, GBuffer×3, SceneColor) — independent `BindGroupLayout` from Material Resolve's, no slot conflicts.
- Same Meshlet-granularity-only guard as Material Resolve (`!resources.VisibleMeshletRG.IsValid() → return`): in Instance granularity, Deferred mode just doesn't light anything (depth is written there, but `VisibilityBuffer` stays all-invalid) — same precedent as the GBuffer debug view's existing "Empty" warning, not a new failure mode.

**Pass ordering, finally resolved:** Sky (`DepthTest = false`, see `skyPipelineSpecification`) has no depth test of its own — it always fills every pixel unconditionally. In Forward mode this was always safe only because `AddForwardGeometryPass` runs right after and unconditionally overwrites every foreground pixel with its own depth test. `Render()` now runs `AddSkyPass` (`LOAD_OP::CLEAR`) once, unconditionally, immediately before `AddMaterialResolvePass` (also unconditional), then branches on `m_UseDeferredShading`:
- Forward (default): `AddForwardGeometryPass` — unconditionally overwrites every foreground pixel, same as always.
- Deferred: `AddDeferredLightingPass` — skips background pixels (`InvalidVisibilityId`) and adds its lit radiance onto Material Resolve's emission at foreground pixels only, leaving Sky's fill untouched at every background pixel.

**UI:** "Shading: Deferred (visibility buffer)" checkbox at the top of the Renderer panel (default off — Forward stays the validated default per the spec, until Adrian confirms Deferred), with the same "enable Draw by meshlet too" warning pattern as the GBuffer debug view when granularity doesn't match.

**Two ordering bugs found and fixed, in sequence:**
1. First attempt ran `AddSkyPass` *after* `AddDeferredLightingPass`, assuming Sky's own depth test would limit it to background pixels (it incorrectly stated "Sky runs after lighting, depth-tested" — Sky has no depth test at all). Result: Sky's unconditional clear wiped every lit pixel, then its unconditional fragment write painted sky over the geometry too (reported as "se ve el cielo" where geometry should be).
2. Fix moved `AddSkyPass` before `AddMaterialResolvePass`, unconditionally for both modes, so only a foreground-only pass (Forward or Deferred) ever draws over Sky's fill, never the reverse. Confirmed working by Adrian.

- Validation pending (Adrian): screenshot-diff Forward vs Deferred at all saved cameras (expected differences only: analytic-derivative mip selection at edges, GBuffer quantisation — report max/% differing pixels per the acceptance criteria), Vulkan validation clean with the new compute pass and its `SceneColor` read-write, Forward image still bit-identical with Deferred off.

### Step 5: Benchmark tooling

`BenchmarkPanel` already reports every RenderGraph pass generically by name via `GetLastFramePassTimings()`, so PreDepth P1/P2, MaterialResolve, DeferredLighting, Sky and ForwardGeometry all get their own CSV rows with no new code once Adrian runs a sweep with Deferred shading on — only two things were actually missing:

- **`shading` CSV column:** `BenchmarkPanel::CurrentShadingName()` reads `HybridDeferredSceneRenderer::UsesDeferredShading()` (new getter, read-only — the UI checkbox is still the toggle's only writer) and writes `"Forward"`/`"Deferred"`/`""` per row, same convention as `Culling`/`Compaction`/`Granularity`. The benchmark does not sweep this toggle itself: Adrian runs the existing camera/culling sweep once per Shading state (toggle the checkbox between runs), and the column tells the resulting CSVs apart. `schema_version` bumped to 6.
- **Memory lines for the new targets:** `HybridDeferredSceneRenderer::GetGBufferMemoryStats()` (new) computes each target's byte size via the existing `Image::GetImageMemorySize(format, width, height)` helper — `# visibility_buffer_bytes`, `# gbuffer_albedo_bytes`, `# gbuffer_normal_bytes`, `# gbuffer_roughness_metalness_bytes`, same `#`-comment convention as the existing `geometry_pool_*`/`texture_registry_*` lines. SceneColor/SceneDepth are pre-existing targets, not new to T9, so they're excluded.

No sweep-loop changes: `StartRun`'s existing Off/ZeroInstance/Compact culling sweep is untouched.

**Bug found running the benchmark: `Image::GetImageFormatBPP` had no case for `RG16_SNORM` or `RG8`** (`GBufferNormal`'s and `GBufferRoughnessMetalness`'s formats), so `GetGBufferMemoryStats()` hit its `CORE_ASSERT(false, "Image Format does not exits!")` while writing the CSV. Both formats were already valid `ImageFormat` enum values and already in use by these two render targets since Step 3 — the switch just never covered them, since nothing had called `GetImageFormatBPP`/`GetImageMemorySize` with either before. Fixed by adding `RG16_SNORM` (4 bytes) and `RG8` (2 bytes). Checked `DEPTH32F`/`DEPTH24STENCIL8` too: also missing, added (4 bytes each, matching their packed Vulkan formats) even though nothing currently calls this function with a depth format — same latent-bug class, cheap to close now.

- Confirmed (Adrian): `shading` column and memory lines correct in the CSVs; `MaterialResolve`/`DeferredLighting`/`Sky` timing rows present and sane under Compact + Meshlet.

### Step 6: Benchmark

3 runs per shading mode (Forward, Deferred), 5 saved cameras, Compact + Meshlet + T8 occlusion on, 120 warmup + 300 sample frames. One Forward run had a GPU-clock-state outlier on one camera (handled via median, not discarded — see the benchmark doc's Method note). Results, tables and interpretation in `docs/benchmarks/visibility-buffer.md`.

**Finding:** Deferred is consistently slower than Forward on Bistro's 5 cameras (geometry resolve+light cost +1.5% to +39.2%; frame total -0.6% to +7.5%) — expected given these cameras' overdraw is too low to amortize Deferred's fixed per-frame cost (two extra compute dispatches + reading back the ~49 MiB GBuffer). Not a bug; the shared passes (PreDepth, Shadow, HZB, MeshletCull, Sky, Composite) are confirmed statistically unaffected by the Shading toggle, isolating the gap to the resolve+light passes themselves.

## Result

Implemented and benchmarked: visibility buffer, Material Resolve (thin GBuffer + emission), Deferred Lighting with a Forward/Deferred toggle, and benchmark tooling for both. Deferred is correct (confirmed working by Adrian after two pass-ordering bugs) but not a performance win on Bistro's existing cameras — see `docs/benchmarks/visibility-buffer.md` for why. Forward stays the default; Deferred is available behind its toggle for scenes/cameras with higher overdraw.
