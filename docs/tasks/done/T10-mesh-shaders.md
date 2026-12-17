# T10 — Mesh shaders: raster the visible-meshlet list with `VK_EXT_mesh_shader`

## Spec

T10 adds a second hardware raster path for Hybrid's visible meshlets: one mesh-shader workgroup per visible meshlet, each vertex transformed once per meshlet, and **one indirect mesh-task draw per (view, bucket, phase)** instead of one indexed command per meshlet. Culling does not change: `MeshletCull` keeps producing the `VisibleMeshlet` list (TODO.md → Scope rules: the list is the visibility contract, independent of the raster path). The VS + multi-draw indirect path stays as the default and the fallback; a toggle selects the path so both can be measured on the same frame.

Priority (Adrian, 2026-12-09): T10 goes before T11/T12 (ray tracing). Follow CLAUDE.md: one step per turn (plan → diff → stop), Adrian builds, validates, benchmarks and commits; readability rules in §2/§8 apply during implementation.

### Why now

- Today each visible meshlet costs one indexed indirect command (up to ~68k per view on Bistro, per phase and per cascade). That is the cost T7's plan named as "the argument for T10".
- Mesh shaders remove it without giving up vertex reuse (the problem of the reverted cluster-instanced draw): a workgroup loads its meshlet's unique vertices once and emits its triangles.
- It matches the primary hardware path of Nanite and the shipped Northlight/Alan Wake 2 pipeline (see References).

### Prerequisites (Adrian)

- T9 closed: `GetImageFormatBPP` fix (RG16_SNORM, RG8), step 4 validation (Forward vs Deferred screenshot-diff), step 6 benchmark. T10's benchmark compares against the T9 configuration.
- The saved benchmark cameras, including "street looking at the façade".

### Context (from the task docs, verify in the code)

- Meshlets: meshoptimizer, 64 vertices / 124 triangles, built per submesh; the submesh index buffer was **reordered** into meshlet order and the meshoptimizer local data (`meshlet_vertices`, `meshlet_triangles`) was **discarded** (T7 step 1). `MeshletRange { FirstIndex (submesh-relative), TriangleCount }`, `GPUMeshletBounds` (sphere + cone).
- Culling: InstanceCull → work items → `MeshletCull` (`DispatchIndirect` per view) → `VisibleMeshlet` list + one `IndirectDrawCommand` per meshlet per (view, bucket); T8 adds a retest phase (P2) appending to the same accumulated list with its own count region.
- Raster (Hybrid, meshlet granularity): `HybridPreDepth(.vert/.frag)` / `HybridPreDepthMasked` write depth + the visibility buffer (`id = slot << 7 | gl_PrimitiveID`); `Shadow`/`ShadowMasked` for cascades (shared with the frozen Forward renderer). Deferred shading (T9) resolves materials from the visibility buffer.

### Design

#### 1. Scope of the mesh path

- **Hybrid, meshlet granularity, Deferred shading only** — the product configuration. Instance granularity and Forward shading keep the VS path; the mesh toggle is disabled (with a UI note) outside that configuration.
- Passes covered: main-view PreDepth P1/P2 (opaque + masked, writing depth + visibility buffer) and the shadow cascades (opaque + masked). The ForwardGeometry pass does not exist in Deferred shading, so it needs no mesh version.
- The frozen Forward renderer and every shader it uses stay untouched: the mesh path gets its own shader files.

#### 2. Meshlet local data (restore what T7 discarded)

A mesh shader needs each meshlet's **unique** vertices and **local** triangle indices; the reordered index buffer alone would force 3 vertices per triangle (no reuse).

- Keep meshoptimizer's per-meshlet output: vertex references (`uint32`, submesh-relative) and local triangles (3 × `uint8` per triangle).
- GeometryPool gains two tables, sub-allocated and freed like the existing meshlet tables: `MeshletVertexReferences` and `MeshletLocalTriangles` (packed, 4-byte aligned per meshlet), plus per-meshlet `VertexReferenceOffset`, `VertexCount`, `LocalTriangleOffset` (extend `MeshletRange` or a parallel table; choose and justify, keep `static_assert`s and GLSL mirrors in lockstep).
- The reordered index buffer stays: the VS path, the BLAS and the path tracer keep using it.
- Debug build check at load time: local triangles expanded through vertex references must reproduce the meshlet's range of the reordered index buffer exactly.
- Report the extra memory for Bistro.

#### 3. Draw arguments

- One `VkDrawMeshTasksIndirectCommandEXT` per (view, bucket, phase), written by a small compute pass from that region's visible-meshlet count (the same count `MeshletCull` already produces).
- The per-draw group count can exceed `maxMeshWorkGroupCount[0]` (Bistro: tens of thousands of meshlets per view). Write a 2D group count and linearise in the shader (`groupIndex = gl_WorkGroupID.y * groupCountX + gl_WorkGroupID.x`, discard when `groupIndex >= count`), or split; decide from the queried limits.
- The mesh shader reads `VisibleMeshlets[regionBase + groupIndex]`; the region base comes from push constants, as the VS path's `firstInstance` does today.
- RHI: `GraphicsCommandList::DrawMeshTasksIndirect` (and the count variant only if needed); a graphics pipeline description with task/mesh stages and no vertex input. No raw Vulkan above the RHI (CLAUDE.md §5).

#### 4. Mesh shaders

- One workgroup per meshlet. Workgroup size from `maxPreferredMeshWorkGroupInvocations` (NVIDIA prefers 32); threads loop over the meshlet's ≤ 64 vertices and ≤ 124 triangles. `SetMeshOutputsEXT(vertexCount, triangleCount)` with the meshlet's real counts (no padding).
- Vertex work identical to the VS path: same vertex pulling, same transform and operation order (`invariant`/same code), so depth, HZB and the material resolve's barycentrics match the VS path exactly.
- Visibility ID: write `gl_MeshPrimitivesEXT[i].gl_PrimitiveID = i`, so the existing Hybrid PreDepth fragment shaders work unchanged (`id = slot << 7 | gl_PrimitiveID`); the slot reaches the fragment as a per-primitive or flat value.
- Masked: pass UV and material index so the existing alpha test runs in the fragment.
- Shadow: position only (+ UV/material for masked), cascade view-projection as today.
- Task shaders: **not used in this task** (culling stays in `MeshletCull`; see Out of scope).

#### 5. Modes, debug, stats

- `Raster path: Vertex shader / Mesh shader` (UI label per CLAUDE.md §8), default Vertex shader until Adrian validates; disabled outside meshlet granularity + Deferred.
- Debug views from T7/T9 (meshlets, visibility buffer) must look identical in both paths.
- CSV: a `raster_path` column; per-pass GPU times already come from the RenderGraph; memory lines for the two new tables.

### Steps (one per turn: plan → diff → stop; Adrian builds, tests, benchmarks and commits)

1. **Extension, features and limits.** Enable `VK_EXT_mesh_shader` (`meshShader`; `taskShader` not needed), check support and log the relevant properties (`maxMeshOutputVertices`, `maxMeshOutputPrimitives`, `maxPreferredMeshWorkGroupInvocations`, `maxMeshWorkGroupCount`, `maxMeshWorkGroupTotalCount`); confirm the shader compiler targets SPIR-V ≥ 1.4 for `GL_EXT_mesh_shader`; RHI support for mesh pipelines and `DrawMeshTasksIndirect`. Nothing draws with it. **Check:** build, validation clean, limits printed.
2. **Meshlet local data.** Keep meshoptimizer's vertex references and local triangles, GeometryPool tables, per-meshlet offsets/counts, Debug-build equivalence check against the reordered index buffer. No GPU consumer yet. **Check:** equivalence check passes on Bistro, memory reported, image unchanged. **Closed (Adrian, 2026-12-09).**
3. **Mesh-task arguments.** Compute pass writing one mesh-task command per (view, bucket, phase) from the visible-meshlet counts, RenderGraph wiring. Not consumed yet. **Check:** in RenderDoc/Nsight, group counts equal the visible-meshlet counts of the VS path.
4. **Main-view PreDepth with mesh shaders** (P1 + P2, opaque + masked) behind the toggle. **Check:** visibility buffer and final Deferred image identical to the VS path at all saved cameras (screenshot-diff = 0 expected), HZB identical, validation clean.
5. **Shadow cascades with mesh shaders** (opaque + masked). **Check:** shadows identical to the VS path, including masked foliage.
6. **Benchmark tooling** (`raster_path` column, memory lines). Claude Code only prepares it and says what to run.
7. **Benchmark (Adrian):** saved cameras + façade × {Vertex shader, Mesh shader} × 3 runs, meshlet granularity + T8 occlusion + Deferred → `docs/benchmarks/mesh-shaders.md`: PreDepth P1/P2, Shadow per cascade, MeshletCull, frame total, memory.

### Acceptance criteria

- Mesh path image identical to the VS path at all saved cameras (depth, visibility buffer, shadows, masked foliage).
- Synchronization validation clean; mesh path disabled cleanly outside its configuration.
- Benchmark with an honest interpretation: where the mesh path wins or loses against VS + MDI, and why (command processing vs mesh-shader occupancy).
- `docs/architecture/gpu-driven-pipeline.md` (Raster table, Relation to Nanite) and `hybrid-renderer.md` updated.

### Known risks

- **Occupancy and output size:** 64 vertices × attributes + 124 primitives per workgroup in on-chip memory; masked/shadow variants differ. Measure; do not tune blindly.
- **Group-count limits** per dimension: a wrong linearisation drops meshlets silently. Step 3's capture comparison exists for this.
- **Invariance:** any difference in the vertex transform between paths shows as depth/visibility mismatches and HZB disagreement.
- **Memory:** the local tables add data per meshlet; report it.
- **Tooling:** validation layers, RenderDoc and Nsight all support `VK_EXT_mesh_shader`, but check the versions in use.

### Out of scope

Culling in task shaders (moving `MeshletCull` into the task stage), per-triangle culling in the mesh shader, mesh path for Forward shading or Instance granularity, the frozen Forward renderer, meshlet LOD, compressing local data beyond meshoptimizer's packing. Any of these needs its own task (Scope rules).

### References

- NVIDIA (Kubisch), "Introduction to Turing Mesh Shaders" — https://developer.nvidia.com/blog/introduction-turing-mesh-shaders
- Khronos, `VK_EXT_mesh_shader` and the Vulkan `mesh_shader_culling` sample — https://docs.vulkan.org/samples/latest/samples/extensions/mesh_shader_culling/README.html
- AMD GPUOpen, "Mesh shaders on AMD RDNA graphics cards".
- zeux, "Meshlet size tradeoffs" — https://zeux.io/2023/01/16/meshlet-size-tradeoffs/ ; zeux/niagara (mesh shader path).
- Karis et al., "Nanite: A Deep Dive", SIGGRAPH 2021; Remedy, "How Northlight makes Alan Wake 2 shine" — https://remedygames.com/article/how-northlight-makes-alan-wake-2-shine

## Progress

### Step 3 — Mesh-task arguments (2026-12-09)

- New `SceneVisibility::MeshTaskIndirectCommand` (mirrors `VkDrawMeshTasksIndirectCommandEXT`) and one `MeshTaskArgs` buffer per `CullPhase` per frame-in-flight, each one slot per (view, bucket) -- same domain `GetCountByteOffset` already reads Counts from.
- New compute shader `Culling/BuildMeshTaskArgs.comp` + pipeline: one invocation per (view, bucket), reads that phase's own region's visible-meshlet count and writes a 2D-linearised group count (`groupCountX = min(count, maxMeshWorkGroupCount[0])`, `groupCountY = min(ceil(count / groupCountX), maxMeshWorkGroupCount[1])`, further clamped against `maxMeshWorkGroupTotalCount`), per Design §3; zero count writes a zero command. `SceneVisibility::DispatchBuildMeshTaskArgs` wires it up.
- `HybridDeferredSceneRenderer` builds `plan.MeshTaskArgsRG` (Initial's own count) right after the Initial `MeshletCull` compute pass, before `AddMeshletOcclusionRetestPass` touches `CullCountRG` -- the same position/timing `AddPreDepthPass` (P1) already reads `CullArgsRG`/`CullCountRG` from. It builds `plan.RetestMeshTaskArgsRG` (OcclusionRetest's own newly-accepted count) inside `AddMeshletOcclusionRetestPass`, from `RetestCountRG` -- the same buffer `AddRetestPreDepthPass` (P2) already reads as its own indirect count. This mirrors the indexed path's existing P1/P2 split exactly, which Step 4's mesh-shader PreDepth (P1 + P2) needs. Both gated on `Device::SupportsMeshShaders()` (`CullingSubmissionPlan::UseMeshShaderArgs`); a `CORE_ASSERT` checks `DrawCommandCapacityPerView <= maxMeshWorkGroupTotalCount` so the per-region meshlet budget can never exceed what a single mesh-task dispatch can cover.
- **Review fix, then correction (Adrian):** a first pass flagged the per-phase split as reading the wrong data (Initial undercounted pre-retest; `RetestCountRG` looked like internal bookkeeping) and collapsed it into a single buffer built once after both phases accumulate. Investigating Step 4's actual requirement (PreDepth must mirror the indexed path's P1+P2 split) showed the opposite: `AddPreDepthPass` genuinely runs before `AddMeshletOcclusionRetestPass` writes `CullCountRG` (RenderGraph pass-declaration order), and `AddRetestPreDepthPass` already consumes `RetestCountRG` as a real per-region draw count. So each phase's own count, read at its own point in the frame, is correct and necessary; the single-buffer "final accumulated" variant had no consumer in Step 3 or Step 4 and was reverted as speculative.
- 2D linearisation can dispatch more groups than `visibleMeshletCount` (`groupCountY` is a ceil); documented in `BuildMeshTaskArgs.comp` that the future mesh shader must reconstruct `groupIndex = gl_WorkGroupID.y * groupCountX + gl_WorkGroupID.x` and discard `groupIndex >= visibleMeshletCount`.
- Nothing reads the new buffers yet -- no mesh-shader pipeline or `DrawMeshTasksIndirect` call exists until Step 4. Indexed rendering is untouched.
- **Resolved in Step 4:** the render-path selector (`HybridDeferredSceneRenderer::m_UseMeshShaderRasterization`) now exists, and `CullingSubmissionPlan::UseMeshShaderArgs` gates on it, so `BuildMeshTaskArgs`/`BuildRetestMeshTaskArgs` only run when the mesh path is actually selected.
- **Build/runtime validation pending (Adrian):** build; in RenderDoc/Nsight, confirm each `MeshTaskArgs` buffer's group counts (X*Y, clamped) equal the VS path's own P1/P2 visible-meshlet counts for the same (view, bucket), at both the main view and shadow cascades, with and without occlusion retest; confirm the rendered image and the indexed path's behavior are unchanged (nothing new draws from this data yet).

**Step 2 closed (Adrian, 2026-12-09).**

### Step 4 — Mesh-shader PreDepth rasterization (2026-12-10)

- `GPUInstanceData` (`RenderScene.h`, 176B -> 184B) gains `MeshletVertexReferenceOffset`/`MeshletLocalTriangleByteOffset`, pool-wide (asset-constant, unlike the per-submesh `VertexOffset`/`FirstIndex`/`MeshletOffset`): set from two new `MeshSourceProxy` accessors mirroring `Allocation.MeshletVertexReferenceOffset`/`MeshletLocalTriangleByteOffset` directly. `Common/InstanceData.glsl` mirrors both fields; `GPUInstanceData`'s `static_assert` updated.
- `Common/MeshletData.glsl` gains `MeshletLocalRange`/`MeshletLocalRangeBuffer`, `MeshletVertexReferenceBuffer`, `MeshletLocalTriangleBuffer` and `ReadMeshletLocalTriangleByte()` (one-byte-at-a-time unpack from a `uint` word array -- each triangle's 3 bytes are read independently, so no special-casing is needed when they straddle a word boundary) and `MAX_MESHLET_VERTICES`. `Common/VertexPulling.glsl` gains `ComputeClipPosition()`, shared between `HybridPreDepth(Masked).vert` and the new `.mesh` shaders so both paths compute the exact same `gl_Position` (depth invariance).
- `SceneVisibility::MeshTaskIndirectCommand` gains a 4th word, `VisibleMeshletCount` (16B total; the first 3 fields still exactly match `VkDrawMeshTasksIndirectCommandEXT`, consumed with `stride=16` so the indirect draw ignores it). `BuildMeshTaskArgs.comp` writes it unconditionally. The mesh shaders read it back (via the same pushed buffer address) to discard workgroups the 2D linearisation overshoots -- `groupIndex = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x; if (groupIndex >= visibleMeshletCount) { SetMeshOutputsEXT(0u, 0u); return; }` -- the mechanism Step 3 deferred.
- `HybridPreDepth.mesh`/`HybridPreDepthMasked.mesh` (new): one workgroup per visible meshlet, `local_size_x = 32`. Resolves vertices the same way the VS path does (submesh-local `MeshletVertexReferences` + `instance.VertexOffset`), unpacks `MeshletLocalTriangles` a byte at a time, and writes `gl_PrimitiveTriangleIndicesEXT`/`gl_PrimitiveID` so `PackVisibilityId(visibleMeshletSlot, gl_PrimitiveID)` matches the VS path's contract exactly. Reuse the existing `HybridPreDepth(Masked).frag` unchanged; per-vertex outputs are plain `flat out` arrays, not `perprimitiveEXT`, to match that interface.
- `ShaderStage::Mesh` added (`ShaderStage.h`); `RenderGraph::ToVkPipelineStage` maps it to `VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT`.
- `DrawStreamBuilder.h` gains `MeshDrawArea` (no index buffer: mesh shaders build their own primitives). `GraphicsCommandList::ExecuteMeshTasksIndirect` binds the pipeline/bind group, pushes `MeshTaskPushConstants` (72B: 8 buffer addresses + `MeshTaskArgsByteOffset`/`RegionBase`) to `VK_SHADER_STAGE_MESH_BIT_EXT`, and calls `DrawMeshTasksIndirect`.
- `HybridDeferredSceneRenderer::m_UseMeshShaderRasterization` (default off) is the render-path selector, exposed as an ImGui checkbox under "Draw by meshlet", gated on `Device::SupportsMeshShaders()`. `CullingSubmissionPlan::UseMeshShaderArgs` now also requires it. `m_PreDepthMeshBucketPipelines` (one per raster bucket, Mesh+Fragment, same depth/color-attachment state as the existing VS `preDepthPipelineSpecification`) are created alongside the VS bucket pipelines, gated on device support, and destroyed in `DestroyRasterResources()`.
- `AddPreDepthPass`/`AddRetestPreDepthPass` branch per-frame on `resources.UseMeshShaderPath`: the mesh path declares `builder.ReadIndirectArgs(meshTaskArgsRG)`/`ReadBuffer(visibleMeshletRG, ShaderStage::Mesh)` instead of the indexed path's declarations, and each bucket calls the new `RenderMeshPreDepthBucket` helper (builds a `MeshDrawArea` from `resources.*` and issues one `ExecuteMeshTasksIndirect`, `RegionBase = resources.ArgumentRanges[bucket].FirstInstance` -- the same VisibleMeshlet slot base the indexed path's `firstInstance` already uses) instead of `RenderPreDepthPass`.
- The mesh pipelines reuse the existing `preDepthBindings` (`m_PreDepthBindGroup`/`m_MaskedPreDepthBindGroup`) unchanged: both mesh shaders declare the identical `set=0, binding=0` `CameraData` block the VS shaders declare (`VK_SHADER_STAGE_ALL` in the manually-declared layout already covers any stage), and the masked variant's fragment shader is unchanged, so no new bind group is needed.
- Indexed rendering is the untouched default; the mesh path only runs when `m_UseMeshShaderRasterization` is checked and the device supports it.
- **Build/runtime validation pending (Adrian):** build; toggle "PreDepth rasterization: Mesh shaders" on hardware with `VK_EXT_mesh_shader` and confirm SceneDepth/VisibilityBuffer (and the final composited image) match the indexed path, with and without occlusion retest and masked geometry; confirm nothing renders incorrectly when the checkbox is off or the device lacks mesh-shader support; inspect Vulkan validation output for descriptor/pipeline-layout or synchronization errors.

### Step 2b, commit 3 — Closing review (2026-12-09)

Follow-up review on commits 1/2 (Adrian), before closing Step 2:

- `GeometryPool::MeshletBytesPerElement` (bounds + range + local-range) replaces the constructor's capacity divisor, which previously omitted `MeshletLocalRange` and so overallocated the meshlet tables relative to `meshletCapacityBytes`; `GetStats()` now shares the same constant instead of its own copy.
- `Upload()` kept every span's size in `uint64_t` through the sum and its overflow check, narrowing to `uint32_t` only once the sum is validated; previously each span was narrowed individually before summing, so a single span already past `uint32_t` range could wrap before the check ever ran. Confirmed `CORE_ASSERT` (`Core/Base.h`) is not `NV_DEBUG`-gated, so this check already holds in Release.
- `GeometryPool::Stats`' combined `UsedMeshletLocalDataBytes`/`CapacityMeshletLocalDataBytes` split into independent `...VertexReferenceBytes`/`...LocalTriangleBytes` pairs, matching their independent budgets from commit 1; Hybrid's Statistics panel now shows both as separate lines.
- `Device`'s `meshShader` feature is no longer mandatory: `VK_EXT_MESH_SHADER_EXTENSION_NAME` is registered `optional` (`RendererContext.cpp`), `Device::Device()`'s extension loop now honors `Extension::Optional` (previously unused -- always asserted and always enabled, for every extension), and the mesh-shader feature struct/extension is only chained into device creation when the queried `meshShader` feature is actually supported. `Device::SupportsMeshShaders()` exposes the result for a future raster-path selector; `QueryMeshShaderProperties()` only runs when supported. Hardware without `VK_EXT_mesh_shader` now starts normally on the indexed path instead of asserting at device creation.
- Allocation-failure rollback paths in `GeometryPool::Allocate()` re-checked: each of the 5 suballocations frees every prior one on failure, in reverse order; unchanged by this pass.
- **Build/runtime validation pending (Adrian):** confirm Bistro's actual vertex-reference/local-triangle usage against the 16 MiB defaults (`DefaultMeshletVertexReferenceCapacityBytes`/`DefaultMeshletLocalTriangleCapacityBytes`) and adjust if warranted; confirm the indexed rendering path is visually/functionally unchanged; confirm the engine still starts correctly on hardware that does and does not support `VK_EXT_mesh_shader`.

### Step 2b, commit 2 — Readability and API cleanup (2026-12-09)

`GeometryUploadData` (`GeometryPool.h`) replaces the long, growing parameter lists `GeometryPool::Allocate()`/`Upload()`, `MeshSourceProxy`'s constructor and `ResourceManager::CreateMeshSourceProxy()` all repeated: one struct of `std::span`s (vertices as `std::byte`, everything else already typed), built once at `RenderScene::RegisterMesh()` and passed down by const reference. `GeometryAllocation::MeshletLocalTriangleOffset`/`Count` renamed to `MeshletLocalTriangleByteOffset`/`ByteCount` (byte-granularity, unlike every other offset/count in that struct). `GeometryUploadData::MeshletVertexReferences`' doc comment states the submesh-local/pool-global contract: its values need the same `GlobalVertexOffset()`-style resolution as `MeshletRange`'s indices, which a mesh-shader consumer will have to do itself since there's no hardware `vertexOffset` for buffer-fetched data.

### Step 2b, commit 1 — VRAM and correctness (2026-12-09)

Review feedback on Step 2 (Adrian): the vertex-reference/local-triangle capacities were derived from `meshletCapacityBytes`'s worst case (every meshlet full), overallocating VRAM (~251 MiB vs. the new ~32 MiB default for these two tables alone, at the default 16 MiB meshlet capacity); `GetStats()`'s meshlet bytes omitted `MeshletLocalRange`; `Upload()`'s summed staging size could overflow `uint32_t`; a failed `GeometryPool::Allocate()` still reached `Upload()` and got registered.

- `GeometryPool`: the two tables now have their own independent, configurable capacity constructor parameters (`DefaultMeshletVertexReferenceCapacityBytes`/`DefaultMeshletLocalTriangleCapacityBytes`, 16 MiB each) instead of being derived from `meshletCapacityBytes`.
- `GetStats()`'s meshlet byte counts now include `sizeof(MeshletLocalRange)`.
- `Upload()` sums the staging size in `uint64_t` and asserts it still fits `uint32_t` (`GPUBufferSpecification::Size`'s type) before narrowing.
- `MeshSourceProxy`, `ResourceManager::CreateMeshSourceProxy` and `RenderScene::RegisterMesh` now check allocation/handle validity and bail out before upload/registration on failure.
- **Build/runtime validation pending** (Adrian): build, load Bistro, confirm the indexed path is unchanged, check the Statistics panel's new VRAM numbers are smaller than before.

### Step 2 — Meshlet local data (2026-12-09)

- `BuildMeshletsForSubmesh` (`Asset/MeshletBuilder.cpp`) now keeps meshoptimizer's own per-meshlet output instead of only reading it through to build the reordered index buffer: unique vertex references (submesh-local, `uint32`) and local triangles (meshlet-relative, 3 x `uint8` per triangle), both appended to flat, MeshSource-wide vectors exactly like `outMeshlets`/`outRanges` already were -- `MeshletLocalRange::VertexReferenceOffset`/`LocalTriangleOffset` are therefore MeshSource-wide offsets with no reset per submesh, unlike `MeshletRange::FirstIndex`. `TriangleCount` is not duplicated: `MeshletRange::TriangleCount` already gives it.
- `MeshletLocalRange` (`Asset/MeshletData.h`, 12B) is a parallel table to `GPUMeshletBounds`/`MeshletRange`, same index, same reasoning (bounds is a deliberate fixed 32B). `MaxMeshletVertices` (64) moved from `MeshletBuilder.cpp`'s anonymous namespace to `MeshletData.h`, public like `MaxMeshletTriangles`, since `GeometryPool` now needs it too.
- Debug-build equivalence check in the same loop (`#ifdef NV_DEBUG`): each meshlet's local triangles, expanded through its vertex references, must reproduce the exact slice of the reordered index buffer this function also builds. Catches any offset/copy bug in the new path; skipped in Release (would otherwise add an O(triangle) check per meshlet at every load).
- `MeshSource` (`Asset/Assets/MeshAsset.h/.cpp`) stores the 3 new flat tables alongside `m_MeshletsBounds`/`m_MeshletRanges` and exposes them via `GetMeshletVertexReferences()`/`GetMeshletLocalTriangles()`/`GetMeshletLocalRanges()`.
- `GeometryPool` gains 3 GPU buffers (`MeshletVertexReferences`, `MeshletLocalTriangles`, `MeshletLocalRange`) and 2 new `FreeList`s (vertex-reference and local-triangle tables are variable-sized per meshlet, so they can't share `m_MeshletFreeList`'s one-slot-per-meshlet indexing the way `MeshletLocalRange` does). `GeometryAllocation`, `Allocate()`, `Upload()` and `Free()` extended accordingly (`Allocate()` rolls back all prior suballocations on any later failure, same pattern as today). Capacity sizing revised in Step 2b below.
- `MeshSourceProxy` (`Renderer/Scene/Proxies/MeshProxy.h`), `ResourceManager::CreateMeshSourceProxy` and `RenderScene::RegisterMesh` thread the 3 new spans through. No per-submesh plumbing needed: the local-data offsets are already MeshSource-wide (see above), so only the existing meshlet index (`Submesh::MeshletOffset`/`MeshletCount`) is needed to find a submesh's own slice.
- `GeometryPool::Stats` gets `UsedMeshletLocalDataBytes`/`CapacityMeshletLocalDataBytes` (vertex references + local triangles combined, same way `UsedMeshletBytes` already combines bounds + range); surfaced in Hybrid's "Statistics" ImGui panel only (Forward/PathTracer don't show meshlet stats either -- out of this task's scope, CLAUDE.md Scope rules).
- No GLSL mirror for `MeshletLocalRange` yet -- no GPU consumer this step; deferred to whichever step first reads it.
- **Build/runtime validation pending** (Adrian): build, load Bistro, confirm the Debug equivalence check doesn't fire, read the new "Geometry pool mesh-shader local data" line in Hybrid's Statistics panel, confirm the rendered image is unchanged (nothing new is drawn from this data yet).

### Step 1 — Extension, features and limits (2026-12-09)

- Vulkan SDK bumped 1.3.204.1 -> 1.4.357.0 (installed alongside the old one, `VULKAN_SDK` now points to 1.4.357.0): 1.3.204.1 predates `VK_EXT_mesh_shader` entirely (`vulkan_core.h` header 204 has no mesh-shader types) and its bundled glslang only knows `GL_NV_mesh_shader`, not `GL_EXT_mesh_shader`. Updated `scripts/Vulkan.py` (`NIRVANA_VULKAN_VERSION`, installer URL) and the stale "(currently latest)" comment in `premake5.lua`; the vendored SPIRV-Cross workaround for KhronosGroup/SPIRV-Cross#1879 is kept pinned, unverified against the new SDK.
- `RendererContext::Init` requests `VK_EXT_MESH_SHADER_EXTENSION_NAME`. `Device` queries and requires `meshShader` (not `taskShader`, per spec) through the existing `VkPhysicalDeviceFeatures2`/`VkPhysicalDeviceVulkan13Features` chain, same `CORE_ASSERT`-is-mandatory convention as the engine's existing ray-tracing/geometryShader requirements.
- `Device::QueryMeshShaderProperties()` logs `maxMeshOutputVertices`, `maxMeshOutputPrimitives`, `maxPreferredMeshWorkGroupInvocations`, `maxMeshWorkGroupCount[3]`, `maxMeshWorkGroupTotalCount`.
- `VulkanExtensions.h/.cpp`: added the `VK_EXT_mesh_shader` trampoline block (`vkCmdDrawMeshTasksEXT/IndirectEXT/IndirectCountEXT`), mirroring the existing (unused) `VK_NV_mesh_shader` block.
- `GraphicsCommandList::DrawMeshTasksIndirect`/`DrawMeshTasksIndirectCount` added, mirroring `DrawIndexedIndirect`/`DrawIndexedIndirectCount`. Not called from any pass yet.
- `Shader.cpp`: `.mesh`/`.task` file extensions and `#type mesh`/`#type task` now map to `VK_SHADER_STAGE_MESH_BIT_EXT`/`TASK_BIT_EXT`, `shaderc_mesh_shader`/`shaderc_task_shader`, and their own shader-cache file extensions. Confirmed (no code change needed): the existing `shaderc_env_version_vulkan_1_2` target already resolves to SPIR-V 1.5 by default in shaderc_util's compiler, which satisfies `GL_EXT_mesh_shader`'s SPIR-V >= 1.4 requirement; documented with a comment at the compile call site.
- `Pipeline.cpp` untouched: `GraphicsPipeline::Invalidate()` already accepts an empty `VertexBufferLayout` (no vertex input), which is what a mesh pipeline needs. **Known risk for Step 4:** `pipelineCreateInfo.stageCount` is hardcoded to `2`, a pre-existing bug that happens to still be correct for a 2-stage mesh+fragment pipeline (no task shader) but will need fixing before any 1- or 3-stage pipeline is built.
- No shader file uses the mesh/task stage yet; nothing new draws.
- `VkLayer_utils.lib` is no longer shipped by the Vulkan SDK as of 1.4.357.0 (it's for custom validation-layer implementers, not applications). Removed the now-dangling `Library["VulkanUtils"]` definition from the root `premake5.lua` and its `links` entry from `Cerberus/`, `Cerberus-Editor/` and `Cerberus-Runtime/premake5.lua`; nothing in the codebase referenced its symbols.
- **SPIRV-Cross ABI mismatch (fixed):** after the SDK bump, reflecting any shader (not just mesh/task) crashed inside `spirv_cross::Compiler`'s constructor (`Shader::Reflect`) with a corrupted internal container. Root cause: `Shader.cpp` includes `spirv_cross/*.hpp` from `IncludeDir.VulkanSDK`, which now resolves to 1.4.357.0's headers, while Debug and Release both still linked the vendored `Cerberus/vendor/SPIRV-Cross/lib/spirv-cross-core{,d}.lib`/`spirv-cross-glsl{,d}.lib` — prebuilt binaries pinned for KhronosGroup/SPIRV-Cross#1879 against the 1.3.204.1-era SPIRV-Cross. ~4 years of upstream changes between that pin and the new SDK's headers broke the class layout the headers and the prebuilt binaries agree on. The new SDK also no longer ships Debug-suffixed SPIRV-Cross libs at all, so linking the SDK's own libs directly isn't an option for Debug.
  - Fix: identified the exact upstream commit the SDK's headers were built from (`KhronosGroup/SPIRV-Cross` commit `7a806139`, one commit after the upstream tag `vulkan-sdk-1.4.357.0`) by diffing the installed SDK headers against candidate commits until byte-identical (confirmed independently by the SPIRV-Cross build itself reporting `Git hash: vulkan-sdk-1.4.357.0-1-g7a806139`). Rebuilt `spirv-cross-core`/`spirv-cross-glsl` from that commit for Debug and Release (`CMAKE_MSVC_RUNTIME_LIBRARY` set to the dynamic CRT, matching `staticruntime "off"`; verified via `dumpbin /directives` that the resulting libs pull in `MSVCRTD`/`MSVCRT`, not `LIBCMT`), and replaced the four vendored `.lib` plus their `.pdb` in `Cerberus/vendor/SPIRV-Cross/lib/`. These are Git-LFS-tracked; the replacement is in the working tree only, same as every other change in this step.
- **Build/runtime validation pending** (Adrian): build, check Vulkan validation output, confirm the five limits print at startup, and confirm shader reflection no longer crashes (e.g. `EquirectangularToCubeMap.glsl` and a few others).

## Result

Closed 2026-12-17 (Adrian). Delivered: optional `VK_EXT_mesh_shader` support (Step 1), meshlet local data in GeometryPool (Step 2), mesh-task indirect arguments (Step 3) and mesh-shader PreDepth rasterization as an alternative to the indexed path (Step 4). Single-command mesh-task submission per bucket was later restored in T19.
