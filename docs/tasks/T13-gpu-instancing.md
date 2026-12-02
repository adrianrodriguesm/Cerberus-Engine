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

### Steps (one per turn: plan → diff → stop; Adrian tests, approves and commits)

Claude Code does not run benchmarks or write numbers: it prepares the tooling and says what to run. Validation (build, image, Vulkan, benchmark) is Adrian's.

0. **Baseline (done)** — see Progress below and `docs/benchmarks/gpu-instancing.md`'s "Before" section.
1. **Remove the submesh-merge GPU Instancing machinery**, make "Draw by meshlet" the only path for GPU Culling + Compact (no toggle — always on in that mode): delete `BuildDrawStream`'s grouping/caching (`m_DrawGroupsDirty`, the material-free key, `stable_sort`), `InstanceCull.comp`'s `InstancingPhase == 1/2` branches, `GroupCounts`/`Instancing`/`DrawGroups` buffers, `m_GPUInstancing`/`UsesGPUInstancing`/`SetGPUInstancing`, and the `VisibleInstanceBuffer`/`ResolveInstanceIndex` indirection in `PreDepth.vert`/`PreDepthMasked.vert`/`Shadow.vert`/`ShadowMasked.vert`/`ForwardPBR.vert`. **Check:** identical image to today's "Draw by meshlet" toggle (diff = 0, since the behavior becomes unconditional, not new); 4-cube scene (RenderDoc/Nsight) shows exactly 2 of 4 / 4 of 4 / 0 of 4 commands per the saved cameras; Vulkan validation clean.
2. **Simplify `HybridDeferredSceneRenderer::Render()`**: gate `BuildDrawStream`/`BuildInstanceBuffer`/`BuildIndirectArgs` on whether their output is actually read this frame under the active submission mode; remove branching left over from maintaining two parallel indirect paths. **Check:** identical image and behavior across Off / ZeroInstance / Compact; no regression when switching submission modes at runtime.
3. **Revisit subgroup aggregation**, if InstanceCull's meshlet-expansion atomics show up in a profile (stress scene) — not assumed necessary up front like the old point 5 was.
4. **Document** the final design (meshlets as the one indirect unit; no separate instancing) — see Documentation to produce below.
5. **Final benchmark** — run by Adrian ("After" section of `docs/benchmarks/gpu-instancing.md`): same scenes, 3 runs, CPU (`BuildDrawStream`, `BuildInstanceBuffer`, `BuildIndirectArgs`) and GPU per pass, plus instances/triangles/commands per view.

### Acceptance criteria

- Image identical to today's "Draw by meshlet" behavior at all test cameras (diff = 0); synchronization validation clean.
- `Render()` does not call `BuildDrawStream`/`BuildIndirectArgs` when their output isn't consumed this frame.
- **Stress scene with many copies:** command count and GPU time at or below today's "Draw by meshlet" numbers (no separate grouping path left to compare against).
- Documentation (below) written.

### Documentation to produce

- `docs/architecture/gpu-instancing.md` (English, concise, CLAUDE.md §11):
  1. Why there was no instancing (T4: one command per instance, `firstInstance = index`; data shared via GeometryPool).
  2. Why a submesh-merge grouping approach was tried and dropped (the old Step 1 recorded in Progress below) in favor of meshlets as the one indirect-draw unit.
  3. Final design: meshlets as the only draw-indirect granularity, single-pass expansion in `InstanceCull.comp`.
  4. Data contracts (176 B `GPUInstanceData`, meshlet buffers, indirect command layout).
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

## Result

*(empty until it closes)*
