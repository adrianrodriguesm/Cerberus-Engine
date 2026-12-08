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

- Reads the GBuffer + depth (world position from `InverseViewProjection`), evaluates the same lighting as Forward: sun with **the existing CSM** (temporary until T10's RT shadows), IBL, adds to `SceneColor`. Pixels with an invalid ID are skipped.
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

Motion vectors / velocity buffer (needed later by TAA, denoisers and ORCA: separate task), per-material classification or tiled shading, MSAA, transparent geometry, RT shadows (T10), local lights / clustered lighting (v2), deferred support for Instance granularity, GBuffer compression, mesh shaders (T12).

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

## Result

*(empty until it closes)*
