# T13 — GPU instancing: redesign it the way other engines do, fix it, and document it

## Spec

### Problem

`GPU Instancing` (Hybrid → GPU Culling → Compact, Draw by meshlet off) makes Hybrid slower. Static review (2026-12-01): no correctness bugs (offsets, strides, count regions and barriers match). The problem is **design**: we do more work than an engine that solves the same thing, and part of it every frame.

### How other engines do it (reference)

| | Unreal (non-Nanite meshes, GPU Scene) | GPU-driven pipelines with clusters (Ubisoft/Haar–Aaltonen 2015, Frostbite/Wihlidal 2016, Nanite, niagara) | Cerberus today |
|---|---|---|---|
| Where grouping is decided | **CPU, cached**: each draw command gets a `StateBucketId` when cached (`FCachedPassMeshDrawListContext::FinalizeCommand`); static meshes are not rebuilt every frame (`r.MeshDrawCommands.UseCachedCommands`) | There is no draw-level grouping: the unit is the cluster/meshlet, and each one references its instance | `std::stable_sort` **every frame**, with the whole stream rebuilt |
| Grouping key | Same draw state: buffers, `PipelineId`, `FirstIndex`, materials with the same textures/uniform buffers (they need it because the material is bound per draw) | — | `(MeshSource, Submesh, MaterialProxyIndex)`: **the material separates groups even though in Cerberus it is bindless and per instance** (`GPUInstanceData::MaterialIndex`) |
| GPU culling | `FInstanceCullingContext`: allocates the indirect args **initialised with the draw command's data** (`AllocateIndirectArgs`) and a post-cull pass gathers the visible instances of each draw (`AddInstanceRunsToDrawCommand`) into an instance ID buffer | Instance → clusters, compaction of visible clusters, a single MDI per pipeline or mesh shaders | Two compute phases: phase 1 (frustum + atomic per group + ID) and phase 2 (`Emit Instanced Draws`: compacts commands) |
| Command compaction | Commands keep their slot; what is filled in is the number of instances | Compacted list of clusters | A second pass + a third count region |
| Draw data on the GPU | Cached, GPU-resident | GPU-resident | `DrawGroups` and `GPUInstanceData` in `CPU_TO_GPU` memory, rewritten every frame |
| Instance ID in the VS | Instance ID buffer (indirect read) | Cluster/instance ID | `VisibleInstanceIds[gl_InstanceIndex]` → `Instances[id]`: the same cost as UE |

Sources: Epic API `FInstanceCullingContext` (https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Renderer/FInstanceCullingContext), `FMeshDrawCommandInfo` (https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/Renderer/FInstanceCullingContext/FMeshDrawCommandInfo), auto-instancing (https://dev.epicgames.com/documentation/unreal-engine/auto-instancing-on-oculus-in-unreal-engine, UE4-era page: confirm the details in the source if needed). Haar & Aaltonen 2015 and Wihlidal 2016 in `docs/architecture/gpu-driven-pipeline.md`.

**Extra work we do compared with UE:** (1) per-frame sort instead of a cache; (2) material in the key, which bindless does not need; (3) a second compute pass to compact commands, plus a third count region; (4) group commands in host-visible memory rewritten every frame; (5) per-group atomics without subgroup aggregation, plus the stats atomics. The per-vertex indirection (ID → instance) is **not** extra: UE pays it as well.

### Target design (revised 2026-12-02, after reviewing Step 1's actual diff)

Adrian's call after reading the Step 1 code: the submesh-merge approach below (key without material, CPU-cached groups, a device-local template buffer, a would-be single culling pass with subgroup aggregation) is the wrong shape for Cerberus. Two decisions replace all of the original target design's points 1–6:

**A. Meshlets are the one draw-indirect unit — no separate instance-merge grouping.** `InstanceCull.comp` already has this, from T7 (`0a31036`, "Draw by meshlet"): each visible instance's meshlets are expanded into their own indexed indirect commands **in the same per-instance invocation that does the frustum test** — no second dispatch, no `DrawGroups`/`GroupCounts`/`Emit Instanced Draws`, no `VisibleInstanceBuffer`/`ResolveInstanceIndex` indirection in the vertex shaders. An instance with no meshlet data (`MeshletCount == 0`) already falls back to one whole-instance command in that same loop, so this path covers every mesh, not just meshlet-built ones. Making this the **only** path for GPU Culling + Compact — not an opt-in toggle alongside a separate "GPU Instancing" feature — removes the entire submesh-merge machinery the old Step 1 added: the material-free grouping key, `BuildDrawStream`'s `stable_sort`/group caching, the second `InstancingPhase == 2` compute dispatch, and the `m_GPUInstancing` toggle. This is why "material key" stopped making sense to reason about: there is no grouping left to key.
**B. `HybridDeferredSceneRenderer::Render()` gets simplified as a direct consequence**, not as separate polish: today it unconditionally calls `BuildDrawStream`/`BuildInstanceBuffer`/`BuildIndirectArgs` every frame regardless of which submission mode is actually active (GPU Culling + Compact + meshlet draws never reads the CPU direct stream or its indirect-args buffer at all). Once (A) removes the grouping branch, gate those calls on whether their output is actually consumed this frame, and cut the dead branching that existed only to support the two parallel indirect/culled paths.

This supersedes the original points 1–6 entirely (no cached CPU grouping, no device-local group-template buffer, no second culling pass to collapse into one, no grouping atomics to aggregate across a subgroup — none of that machinery exists once meshlets are the only unit). `tools/gpu-stress`'s "many copies" scene and the 4-cube scene are still useful for step checks below (meshlet counts, command counts, visibility combinations), just not for group-size stats, which no longer apply.

> **Reverted 2026-12-03 (T13 recovery).** Design point C below was implemented (`673ee0f1`) and reverted: it traded hardware indexing and vertex reuse for a lower command count before meshlet culling existed, and Adrian observed it slower on Bistro. Kept as a record only. See Progress → Recovery and Result.

**C. Draw the meshlets as instances of one draw, not one command per meshlet (revised 2026-12-02, after the meshlet-pipeline research).** (A) kept the right unit (the meshlet) but the wrong submission: it emits one `IndirectDrawCommand` per visible meshlet, so Bistro (52124 + 15497 meshlets) can reach tens of thousands of tiny commands per view, and the GPU front-end processes each one. None of the engines reviewed does this:

| Engine | How the visible clusters are submitted |
|---|---|
| Ubisoft (Haar & Aaltonen 2015) | Instanced indirect draw; one draw per material |
| Frostbite (Wihlidal 2016) | Compute compacts the surviving triangles' **indices** into a buffer, then MDI per bucket (few commands, not one per cluster) |
| Nanite (Karis 2021) | Hardware path: cluster list drawn through one indirect draw (or mesh/primitive shaders); small triangles in a compute software raster |
| Bevy (0.14+) | **One instanced, non-indexed draw: `instance_count` = number of visible clusters (atomic), `vertex_count` = max triangles × 3; the VS reads its cluster through `instance_index` and discards unused triangles.** Bevy reports that its earlier one-draw-per-cluster approach performed poorly |

Sources and details: Claude Doc "Cómo gestionan los meshlets los renderers GPU-driven" (Claude project) and `docs/architecture/gpu-driven-pipeline.md`. Bevy's "per-cluster draws performed poorly" claim comes from a summary of its blog posts, not a verbatim quote; it is an expectation for Cerberus, not a measurement. Adrian measures.

Target, the Bevy shape adapted to Cerberus:

- **Visible-meshlet list**, per (view, bucket): `VisibleMeshlet { uint InstanceIndex; uint MeshletIndex; }` (8 B), device-local, regions sized for the worst case (total meshlets per view; report the MB). This is the same list T7 §4 and T9/T12 consume, so it is built once, here.
- **One non-indexed `DrawIndirectCommand` (16 B) per (view, bucket)**: `vertexCount = MaxMeshletTriangles * 3` (124 × 3 = 372, taken from the meshlet build parameter, not hard-coded), `instanceCount` = visible meshlets of that region (written by the GPU), `firstVertex = 0`, `firstInstance` = base slot of that region in the list. Drawn with `DrawIndirect`, one command per bucket and view: the command count no longer depends on the scene.
- **Appending in `InstanceCull.comp`**: per visible instance, **one** `atomicAdd(instanceCount, instance.MeshletCount)` reserves a contiguous range, then the thread writes its `{instance, meshlet}` pairs into it. No per-meshlet atomics and no per-meshlet commands. An instance with `MeshletCount == 0` has no entry in this path; Claude Code checks whether any such instance can reach Compact mode and proposes how to handle it (e.g. build meshlets for it) before Step 3.
- **Vertex shaders (Hybrid PreDepth/Shadow/Forward, opaque and masked)**: `slot = gl_InstanceIndex` (includes `firstInstance`) → `VisibleMeshlets[slot]` → `Instances[InstanceIndex]` for transform/material and `MeshletRange[MeshletIndex]` for `{FirstIndex, TriangleCount}`. `triangle = gl_VertexIndex / 3`. If `triangle >= TriangleCount`, write the same position outside the clip volume for the 3 vertices (the primitive is discarded; Bevy uses NaN, choose and justify). Otherwise read the index from the GeometryPool index buffer at the **global** first index of the meshlet + `gl_VertexIndex`, and the vertex at the instance's base vertex + that index (vertex pulling as today). Claude Code confirms whether `MeshletRange::FirstIndex` is submesh-relative (T7 Step 2 says so) and that the index buffer is readable through BDA from the VS.
- **What goes away**: the per-meshlet command emission, the third count region (`OutCounts`) used for it, and `RasterDrawRange::MeshletDrawCapacity` as a command capacity (it becomes the list capacity).

**Known costs of this shape (to measure, not assumed):** (1) it is non-indexed, so the post-transform vertex cache gives no reuse: every triangle runs the VS 3 times (up to 372 invocations per meshlet, against 64 unique vertices); (2) partially filled meshlets run invocations for triangles that are thrown away; (3) PreDepth and Forward must compute the same `gl_Position` (same code path in both, or `invariant`). Frostbite's index compaction and T12's mesh shaders are the alternatives if (1)/(2) turn out expensive; T9's visibility buffer makes them cheaper, since the VS then only outputs position and IDs.

### Steps (one per turn: plan → diff → stop; Adrian tests, approves and commits)

Claude Code does not run benchmarks or write numbers: it prepares the tooling and says what to run. Validation (build, image, Vulkan, benchmark) is Adrian's.

0. **Baseline (done)** — see Progress below and `docs/benchmarks/gpu-instancing.md`'s "Before" section.
1. **Remove the submesh-merge GPU Instancing machinery**, make "Draw by meshlet" the only path for GPU Culling + Compact (no toggle — always on in that mode): delete `BuildDrawStream`'s grouping/caching (`m_DrawGroupsDirty`, the material-free key, `stable_sort`), `InstanceCull.comp`'s `InstancingPhase == 1/2` branches, `GroupCounts`/`Instancing`/`DrawGroups` buffers, `m_GPUInstancing`/`UsesGPUInstancing`/`SetGPUInstancing`, and the `VisibleInstanceBuffer`/`ResolveInstanceIndex` indirection in `PreDepth.vert`/`PreDepthMasked.vert`/`Shadow.vert`/`ShadowMasked.vert`/`ForwardPBR.vert`. **Check:** identical image to today's "Draw by meshlet" toggle (diff = 0, since the behavior becomes unconditional, not new); 4-cube scene (RenderDoc/Nsight) shows exactly 2 of 4 / 4 of 4 / 0 of 4 commands per the saved cameras; Vulkan validation clean.
2. **Simplify `HybridDeferredSceneRenderer::Render()`**: gate `BuildDrawStream`/`BuildInstanceBuffer`/`BuildIndirectArgs` on whether their output is actually read this frame under the active submission mode; remove branching left over from maintaining two parallel indirect paths. **Check:** identical image and behavior across Off / ZeroInstance / Compact; no regression when switching submission modes at runtime.
*Steps 3–6 below were implemented (3–5) and then reverted with design point C; step 6 was cancelled. Kept as a record.*

Steps 3–6 replace the old 3–5 (design point C). Before Step 3, Adrian validates and commits T14 (`Render()` readability): Step 3 builds on the refactored `Render()`.

3. **RHI + data, no behaviour change**: add a non-indexed `DrawIndirect` (and `DrawIndirectCount` only if needed) to `GraphicsCommandList` if it does not exist, the `VisibleMeshlet` struct (C++ + GLSL, `static_assert` 8 B), the list buffer and the per-(view, bucket) `DrawIndirectCommand` buffer, allocated and tracked in the RenderGraph but not used yet. **Check:** build, Vulkan validation clean, image unchanged.
4. **Cluster-instanced draw replaces the per-meshlet commands**: `InstanceCull.comp` appends `{instance, meshlet}` ranges with one `atomicAdd` per instance (design point C), Hybrid's PreDepth/Shadow/Forward (opaque + masked) draw with `DrawIndirect` and the new VS path; remove the per-meshlet command emission, `OutCounts` and the command capacity. Update the ImGui/CSV stats: visible meshlets and triangles per view instead of commands. **Check:** image identical to the per-meshlet path at the 3 cameras (`tools/screenshot-diff`), including near shadows and masked foliage; 4-cube scene shows 1 draw per (view, bucket) with `instanceCount` = meshlets of the visible cubes (RenderDoc/Nsight); synchronization validation clean.
5. **Document** the final design — see Documentation to produce below.
6. **Final benchmark** — run by Adrian ("After" section of `docs/benchmarks/gpu-instancing.md`): per-meshlet commands (commit before Step 4) vs cluster-instanced draw, same scenes and cameras, 3 runs: GPU per pass (InstanceCull, PreDepth, Shadow, Forward), CPU `Render()`, draws/instances/triangles per view. Claude Code only says what to run.

The old Step 3 ("revisit subgroup aggregation") is dropped: with one `atomicAdd` per instance there is no per-meshlet contention left. Per-meshlet appends (and subgroup compaction for them) come back in T7 Step 4, when meshlets are culled one by one.

### Acceptance criteria

- Image identical to the per-meshlet path at all test cameras (diff = 0); synchronization validation clean.
- `Render()` does not call `BuildDrawStream`/`BuildIndirectArgs` when their output isn't consumed this frame.
- Hybrid with GPU Culling + Compact issues **one draw per (view, bucket)**, independent of the number of meshlets.
- Benchmark (Adrian): per-meshlet commands vs cluster-instanced draw on Bistro and the stress scene, with an honest interpretation of the VS cost (no vertex reuse, empty triangle slots).
- Documentation (below) written.

### Documentation to produce

- `docs/architecture/gpu-instancing.md` (English, concise, CLAUDE.md §11):
  1. Why there was no instancing (T4: one command per instance, `firstInstance = index`; data shared via GeometryPool).
  2. Why a submesh-merge grouping approach was tried and dropped (the old Step 1 recorded in Progress below) in favor of meshlets as the one indirect-draw unit.
  3. Why one command per meshlet was replaced by one instanced draw per (view, bucket), where each instance is a meshlet (design point C).
  4. Data contracts (176 B `GPUInstanceData`, meshlet buffers, `VisibleMeshlet`, `DrawIndirectCommand`, the VS lookup chain).
  5. Comparison with UE and with GPU-driven cluster pipelines (the table above, updated with what was learned).
  6. Before/after numbers, with a link to the benchmark.
- Update the "Instancing" section of `docs/architecture/gpu-driven-pipeline.md` with a summary and a link.

### Out of scope

Mesh shaders (T12), moving `GPUInstanceData` to device-local (a separate task if it turns out to matter), HZB.

## Progress

### Step 0 — baseline instrumentation + Bistro numbers

See `docs/benchmarks/gpu-instancing.md`'s "Before" section for the full write-up. Summary: `--gpu-instancing` CLI flag, a CSV `gpu_instancing` column, `RenderScene::ComputeInstanceGroupingStats` (group-size distribution + the material-key counterfactual), and a new `T13FourCube.cscene` test scene were added. Bistro shows **zero grouping opportunity even without material in the key** (3655 instances, 3655 groups, every instance a distinct submesh of the two FBX sources) — frame time ON vs OFF landed within single-run noise, no consistent direction, consistent with the acceptance criterion ("if Bistro has few groups >= 2 ... ON must at least not get worse"). GPUStressTest/4-cube numbers were intentionally left unmeasured — benchmark runs are Adrian's to do, not something to spend turns on here.

### Step 1 (v1, superseded) — key without material + cached grouping + device-local group templates

**Verification done first** (point 1 of the original Design section), by reading code rather than running anything:

- Pipeline selection is fully captured by `bucket` (`GetRasterBucketIndex(masked, twoSided)`, `RenderScene.h`) — opaque/masked x back/none, computed from each instance's material `AlphaParameters`, nothing else distinguishes a pipeline.
- Material is read **per-instance**, not per-draw, everywhere it matters: `ForwardPBR.vert` (`v_MaterialIndex = inst.MaterialIndex`), `PreDepthMasked.vert`/`ShadowMasked.vert` (same pattern, feeding `MaskedDepth.frag`'s `AlphaTest(MaterialBuffer.Materials[v_MaterialIndex], ...)`). `ForwardPass.cpp` has zero material references — nothing is bound per-draw on the CPU side either.

Conclusion at the time: material can be dropped from the grouping key with no correctness risk — two instances of the same `(MeshSource, Submesh)` in the same bucket can share one grouped draw regardless of material.

**Changes** (`Cerberus/src/Renderer/Scene/RenderScene.h/.cpp`): `BuildDrawStream`'s `groupKey` dropped `MaterialProxyIndex`; cached grouping (`m_DrawGroupsDirty`/`m_LastBuildGroupInstances`) so `BuildDrawStream` skipped its sort in steady state; the group-template buffer (`m_IndirectArgsBuffer`) collapsed from 3 CPU_TO_GPU ring buffers to one GPU_ONLY buffer uploaded via a staging buffer + blocking transfer only when the cache rebuilt.

**Verification done**: full solution rebuild (Debug), 0 warnings/0 errors. **Not done**: the image-diff check, confirming no sort in steady state at runtime, and before/after group counts on a real scene — superseded before any of that ran.

### Design pivot (2026-12-02) — Step 1 (v1) superseded before being committed

Adrian reviewed Step 1 (v1)'s diff and rejected the submesh-merge grouping approach on two grounds: (1) the two-phase GPU culling it built toward doesn't match how meshlet-based GPU-driven renderers actually submit draws — meshlets should be the one indirect-draw unit, not a second feature alongside instance-merge grouping; (2) `HybridDeferredSceneRenderer::Render()` had become hard to follow, calling `BuildDrawStream`/`BuildIndirectArgs` every frame regardless of which submission mode is active. See the revised Target design/Steps above. Step 1 (v1)'s code was never committed (reset back out before landing), so nothing is being removed from shipped history — this write-up stays as a record of what was tried and why it changed.

### Step 1 (v2) — remove the submesh-merge machinery, meshlets unconditional in Compact mode

Implemented in an isolated worktree (`recovery/t7-t13`) first, then synced into the main checkout once confirmed — see that worktree's own notes for the byte-for-byte base diffing used to verify the revert. Summary: every file touched by Step 1 (v1) and the original "GPU Instancing" baseline (`RenderScene.h/.cpp`, `InstanceCull.comp`, the `PreDepth`/`Shadow`/`ForwardPBR` vertex shaders, `DrawStreamBuilder.h`, `GraphicsCommandList.cpp`, the Forward pass files) reverted to match commit `0a31036` exactly (confirmed via `git diff` against that commit — zero remaining differences on each). `HybridDeferredSceneRenderer.cpp/.h` keeps the meshlet-draw path from `0a31036` but drops `m_DrawMeshlets` as a manual toggle — Compact mode now always attempts meshlet draws, falling back automatically only through the existing `m_MeshletDrawCapacitySupported` capacity check. `InstanceCulling.cpp/.h` keeps one real improvement from the reverted commits that isn't part of the instancing feature: `m_ReadbackViewCounts` tracking, a correctness fix for `ReadVisibleCounts`' stale-data check, kept deliberately. Step 0's now-obsolete instrumentation (`--gpu-instancing` CLI flag, the CSV `gpu_instancing` column, `ComputeInstanceGroupingStats`) was removed too, since it only measured the grouping feature this step deletes.

**Verification done**: every reverted file diffed to confirm zero difference from `0a31036`; the two intentionally-kept differences (meshlet-always-on, the readback fix) isolated and reviewed on their own. The final state was synced into the main checkout (`main`, no branch switch) and rebuilt there — 0 errors. **Not done**: runtime/image validation (left to Adrian).

### Step 2 — simplify `Render()`: skip `BuildDrawStream`/`BuildIndirectArgs` work nothing reads

`HybridDeferredSceneRenderer::Render()` called `BuildDrawStream()` (full per-instance stream encoding), `BuildInstanceBuffer()` and `BuildIndirectArgs(frameIndex)` unconditionally every frame, regardless of submission mode. Two of those three do real wasted work whenever GPU culling is active (the default): `ExecuteDrawStream` (the only consumer of the encoded stream) only runs when `!useIndirect`, and `RenderScene::GetIndirectArgsBuffer(frameIndex)` (the only consumer of `BuildIndirectArgs`' upload) is only read when `!useGPUCulling` — so with GPU Culling + Compact active, both were doing a full per-instance CPU walk (and, for `BuildIndirectArgs`, a GPU buffer upload) for output nothing ever reads.

**Changes**:
- `RenderScene::BuildDrawStream` gained a `bool buildStream = true` parameter. The per-instance loop still runs unconditionally (it also computes `range.TriangleCount`/`MeshletDrawCapacity`, needed in every mode), but the actual `DrawStreamBuilder` encoding calls (`SetVertexBufferOffset`/`SetIndexBufferOffset`/`SetIndexBufferCount`/`SetFirstInstance`/`Draw()`) are skipped when `buildStream` is false.
- `HybridDeferredSceneRenderer::Render()` computes `instanceCount`/`useGPUCulling`/`useIndirect` earlier (right after the debug-cache call, before any of the three Build* calls, instead of ~60 lines later) so it can pass `BuildDrawStream(!useIndirect)` and gate `BuildIndirectArgs(frameIndex)` behind `if (!useGPUCulling && m_UseIndirectSubmission)`. `BuildInstanceBuffer` stays unconditional — `GPUInstanceData` is read by every submission mode (Direct's `firstInstance` lookup and the GPU-culled paths' `instanceIndex` lookup both need it).
- `ForwardSceneRenderer` was left untouched at first (same redundant pattern exists there, but it wasn't part of what was asked, and CLAUDE.md keeps Forward frozen outside explicit requests) — Adrian then asked for the same fix there (Forward has no GPU culling, only `m_UseIndirectSubmission`, so it's a direct analogue: `BuildDrawStream(!useIndirect)`, and `BuildIndirectArgs(frameIndex)` gated behind `if (useIndirect)`, with the `useIndirect` declaration moved before the three Build* calls).

**Verification done**: full solution rebuild (Debug) in the main checkout after the Hybrid change, 0 warnings/0 errors. **Not done**: the Forward-side edit itself hasn't been rebuilt (not run this time, per CLAUDE.md's "user builds/compiles" rule); confirming at runtime that frame time actually drops with GPU Culling + Compact active in Hybrid, that switching submission modes live still produces identical images in both renderers, and a Forward rebuild — all left to Adrian.

### Design update (2026-12-02) — design point C, steps 3–6 rewritten

Adrian, after the meshlet-pipeline research: one indirect command per meshlet is the remaining structural problem. Meshlets are drawn as instances of one non-indexed draw per (view, bucket). Old steps 3–5 replaced by 3–6. No code changed by this entry.

### Step 3 — RHI + data for the cluster-instanced draw, not used yet

Added the plumbing design point C's Step 4 will wire up, with zero behaviour change (nothing calls any of it from a pass yet):

- `GraphicsCommandList::DrawIndirect` (`GraphicsCommandList.h/.cpp`) — non-indexed counterpart of the existing `DrawIndexedIndirect`, wraps `vkCmdDrawIndirect`.
- `DrawIndirectCommand` (`DrawStreamBuilder.h` + `Common/IndirectDrawCommand.glsl`) — mirrors `VkDrawIndirectCommand`, `static_assert` 16 B.
- `VisibleMeshlet` (`InstanceCulling.h` + `Common/MeshletData.glsl`) — `{ InstanceIndex, MeshletIndex }`, `static_assert` 8 B.
- `InstanceCulling::EnsureVisibleMeshletCapacity`/`GetVisibleMeshletBuffer`/`GetVisibleMeshletByteOffset` — per-frame-in-flight list buffer, `viewCount * meshletsPerView` slots, same grow-only pattern as `EnsureArgsCapacity`.
- `InstanceCulling::EnsureDrawIndirectCapacity`/`GetDrawIndirectBuffer`/`GetDrawIndirectByteOffset` — per-frame-in-flight buffer, a fixed `viewCount * RasterBucketCount` `DrawIndirectCommand` slots (one per view/bucket, independent of scene size).
- `HybridDeferredSceneRenderer::PrepareCullingAndSubmission` — in Compact mode, sizes the list from the same worst-case meshlet count the per-meshlet-command path already computes (`RasterDrawRange::MeshletDrawCapacity`), calls both `Ensure*Capacity` and imports both buffers into the `RenderGraph` (`"VisibleMeshlets"`, `"ClusterDrawIndirect"`), storing the handles on the new `CullingSubmissionPlan::VisibleMeshletRG`/`DrawIndirectRG` fields. Neither handle is read anywhere else yet.

Resolved the `MeshletCount == 0` question design point C leaves open: `BuildMeshletsForSubmesh` (`MeshletBuilder.cpp`) only returns zero meshlets for a submesh with zero indices, which already draws nothing in every existing path (`IndexCount == 0`). No live Compact-mode instance can have `MeshletCount == 0` and non-empty geometry, so the visible-meshlet list needs no fallback entry for it.

### Step 4a — GPU side of the cluster-instanced draw, still not consumed by any draw

Step 4 split in two for review size (4a: GPU append + build counts into a real `DrawIndirectCommand`, no behaviour change; 4b: VS/pipeline wiring that actually draws with it and removes the per-meshlet path). This is 4a:

- `Common/MeshletData.glsl` — `MAX_MESHLET_TRIANGLES = 124u`, mirroring `MeshletBuilder.cpp`'s `MaxMeshletTriangles`.
- `InstanceCull.comp` — push constants gain `VisibleMeshlets` (address); the existing per-meshlet loop (`UseMeshletDraws` branch) now also writes each visible meshlet's `{instanceIndex, meshlet}` into `VisibleMeshlets.Values[bucketBase + drawSlot + meshlet]`, the same slot as the `OutArgs` command next to it. Purely additive.
- `Culling/BuildClusterDrawArgs.comp` (new) — one invocation per (view, bucket); reads `InstanceCull`'s final meshlet count (the third `OutCounts` region) and writes one `DrawIndirectCommand` (`VertexCount = MAX_MESHLET_TRIANGLES * 3`, `InstanceCount` = that count, `FirstVertex = 0`, `FirstInstance` = that region's base slot in the list) into `ClusterDrawIndirect`.
- `InstanceCulling::BuildClusterDrawArgs` (new method) + a second compute pipeline/shader load, mirroring `Dispatch`'s pattern. `Dispatch` also now threads `VisibleMeshlets`' address into `InstanceCull.comp`'s push constants.
- `HybridDeferredSceneRenderer::PrepareCullingAndSubmission` — `InstanceCull`'s `RenderGraph` pass declares `WriteBuffer` on `VisibleMeshletRG` too; a new `"BuildClusterDrawArgs"` pass runs right after it (reads `CullCountRG`, writes `DrawIndirectRG`), gated on meshlet draws being active.

Nothing added in 4a is read by a draw yet (`ExecuteDrawIndirectCount` + the existing VS path are untouched) — same image, same performance as today's "Draw by meshlet" toggle. **Check:** build, Vulkan validation clean (new `WriteBuffer`/`ReadBuffer` declarations correctly ordered), image unchanged. Optional: inspect `VisibleMeshlets`/`ClusterDrawIndirect` in RenderDoc/Nsight to sanity-check `InstanceCount`/`FirstInstance` per (view, bucket) against the existing per-meshlet stats, before 4b depends on them.

**Verification done**: traced every new type against the Vulkan struct and GLSL mirror it has to match; confirmed `ImportBuffer` on a resource no pass ever accesses is safe (`RenderGraph::Compile`/`Execute` only iterate per-resource writer/reader lists built from actual pass accesses, so an unused import just gets empty lists, not asserted on). **Not done**: build/runtime validation (left to Adrian) — expected to be a pure no-op on the image, since this step allocates two extra per-frame-in-flight buffers and imports them, and nothing else changes.

### Step 4b — the cluster-instanced draw replaces the per-meshlet commands

- `Common/ClusterDraw.glsl` (new) — `LoadClusterVertex`: resolves `gl_InstanceIndex` through `VisibleMeshlets` instead of directly into `Instances`, fetches the real vertex index by hand through `Common/IndexBuffer.glsl`'s `LoadTriangleIndices`, and reports `outDiscarded` for a padding vertex (`gl_VertexIndex / 3 >= MeshletRange.TriangleCount`, since the draw always requests `MAX_MESHLET_TRIANGLES * 3` vertices per instance regardless of that meshlet's real size). `CLUSTER_DISCARD_POSITION` gives every vertex of a discarded triangle the same finite, out-of-frustum position — zero-area and clipped, chosen over NaN since clipping's handling of NaN is implementation-defined.
- The 5 raster vertex shaders (`ForwardPBR`, `PreDepth`, `PreDepthMasked`, `Shadow`, `ShadowMasked`) — push constants gain `IndexBuffer`/`VisibleMeshlets`/`MeshletRanges`/`UseClusterDraw` (+ padding), same shape in all 5 so one pipeline layout serves both draw modes; `main()` branches on `UseClusterDraw` between the existing direct lookup and `LoadClusterVertex`. `Shadow`/`ShadowMasked`'s `LightViewProjectionOffset` moves from 16 to 48 (the shared block grew).
- `GraphicsCommandList::ExecuteClusterDraw` (new) — binds, pushes the shared block with `UseClusterDraw = 1` and the three addresses, and issues one non-indexed `vkCmdDrawIndirect` (via the existing `DrawIndirect`) for the single command `BuildClusterDrawArgs` wrote. `DrawStreamPushConstants` grew from 16 to 48 bytes to carry the three addresses + flag; every other `Execute*` already re-pushes a fresh (zeroed) struct each call, so they needed no change beyond the larger size.
- `PreDepthPassParameters`/`ForwardPassParameters`/`ShadowPassParameters` gain the same `UseClusterDraw`/`ClusterDrawArgs`/`ClusterDrawByteOffset`/3-addresses fields; `RenderPreDepthPass`/`RenderForwardPass`/`RenderShadowPass` branch to `ExecuteClusterDraw` first and return, skipping the old direct/indirect/indirect-count branches entirely when it's set.
- `InstanceCull.comp` — the per-meshlet `OutArgs` write and the `MeshletCount == 0` fallback are gone from the `UseMeshletDraws` branch; it only appends to `VisibleMeshlets` now. `Cull.MeshletRanges` (the push-constant address) is gone too — the VS reads the meshlet range table directly through its own push constants, so the compute shader only needs the boolean flag.
- `PrepareCullingAndSubmission`/`FrameRasterResources`/`CullingSubmissionPlan` gain `UseClusterDraw` + the cluster buffer/address fields; `AddPreDepthPass`/`AddShadowPasses`/`AddForwardGeometryPass` branch their `RenderGraph` declarations (`ReadIndirectArgs(DrawIndirectRG)` instead of the old args/count reads) and their per-bucket draw call the same way.
- Removed `m_MeshletDrawCapacitySupported` and its `maxDrawIndirectCount` check (and the ImGui warning tied to it) — that check guarded the old per-meshlet command count against a device limit; the cluster draw always issues exactly one command per (view, bucket), so the limit no longer applies. The list-size clamp in `EnsureVisibleMeshletCapacity` already covers the one real remaining risk (`uint32` overflow).

**Bug found and fixed during this step**: `Common/ClusterDraw.glsl` originally `#include`d `MeshletData.glsl`/`IndexBuffer.glsl`/etc. itself. The engine's `GLSLIncludeProcessor` resolves a relative `#include` against the *original, unresolved* request string of the file that contains it, not that file's actual resolved path — so a relative include found inside a file that was itself reached through a relative include (two levels deep) resolves against the wrong base directory and silently returns empty content. Every existing shader include in this codebase is one level deep from the actual shader stage file; this is the first one that wasn't. Fixed by flattening: the 5 vertex shaders include `MeshletData.glsl`/`IndexBuffer.glsl` directly, and `RayTracing/Geometry.glsl` (which had the same latent two-level pattern through `RayTracing/Instance.glsl`) was reverted to declaring `IndexUIntBuffer`/`LoadTriangleIndices` inline instead of sharing `Common/IndexBuffer.glsl`.

**Check**: Adrian built and ran the editor — confirmed working (2026-12-02). Image/Vulkan-validation comparison against the removed per-meshlet path not explicitly re-confirmed line by line; worth a look before the final benchmark (Step 6) if anything looks off.

### Step 5 — documentation

Wrote `docs/architecture/gpu-instancing.md` (all 6 points from the Documentation section above; point 6 is a pointer to the benchmark doc, pending Step 6). Updated `docs/architecture/gpu-driven-pipeline.md`: added an "Instancing" section (summary + link) and fixed two spots that still described the removed per-meshlet-command path as current (the culling-output line and the raster-path table row). Fixed a stale "until Step 5" in `docs/benchmarks/gpu-instancing.md`'s After placeholder to "until Step 6".


### Recovery (2026-12-03) — design point C reverted

Adrian's call after reviewing the cluster-instanced draw: the goal of T7 is a meshlet-based GPU-driven visibility system, not the minimum number of draw commands. Point C introduced a submission optimisation before meshlet culling existed, gave up hardware indexing, vertex reuse and geometric efficiency (estimated from T7 Step 1's averages, not measured: ~56 % / ~46 % padded invocations on Bistro Exterior / Interior, ~6× the VS invocations of an ideal indexed draw), and solved a problem whose impact had not been measured. Adrian observed Bistro slower with it; **the numbers were not recorded**.

Recovery plan (one step per turn, Adrian commits):

- **R1 (code):** `git revert --no-commit 673ee0f1` limited to `Cerberus/` (docs and `Cerberus-Editor/imgui.ini` restored to HEAD), then re-add only the `VisibleMeshlet` type (C++ `static_assert` 8 B + GLSL mirror), no buffers. Acceptance: `git diff 9a83555d -- Cerberus/` shows only those lines.
- **R2 (docs):** this entry; T7 §4 and Steps 3–6 restored to the original indexed design; `docs/architecture/gpu-instancing.md` removed and summarised in `gpu-driven-pipeline.md`; TODO priorities and scope rules; this file moved to `docs/tasks/done/`.

Kept from T13: Steps 0–2 (`50be3ee3`: submesh-merge removed, `Render()` build-skip in Hybrid and Forward, `m_ReadbackViewCounts` fix) and T14's opt-in "Draw by meshlet" (`9a83555d`, off by default). Found during point C and still open: `GLSLIncludeProcessor` resolves a relative `#include` two levels deep against the wrong base and returns empty content silently (TODO.md open questions).

## Result

**Closed 2026-12-03.** Final state = commit `9a83555d` + the `VisibleMeshlet` type:

- No draw-level instancing. GPU Culling + Compact draws one indexed command per visible instance (T6); the opt-in "Draw by meshlet" toggle draws one indexed command per meshlet of each visible instance. T7 Step 3 turns that toggle into `Granularity: Meshlet` with `MeshletCull` and the visible-meshlet list.
- Kept: submesh-merge grouping removed (Bistro has no repeated submeshes: 3655 instances = 3655 groups); `Render()` skips CPU stream/args builds nobody reads; T14 readability.
- Rejected, with reasons in Progress: submesh-merge grouping (v1) and the non-indexed cluster-instanced draw (point C).
- Rule adopted (TODO.md → Scope rules): no submission-path change without a profile showing the problem, compared against the T6 indexed per-instance path.
