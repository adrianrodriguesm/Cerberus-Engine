# T8 — Two-phase HZB occlusion culling (instances + meshlets, main view)

## Spec

T8 adds occlusion culling to Hybrid's GPU-driven visibility: instances and meshlets hidden behind already-drawn geometry are rejected before raster. It is the step where Bistro's interior behind the façades stops costing anything, which frustum and cone culling (T6/T7) cannot do. Follow CLAUDE.md: one step per turn (plan → diff → stop), Adrian builds, validates, benchmarks and commits. Only Hybrid changes; Forward stays frozen. Read TODO.md → Scope rules first.

### Prerequisites (Adrian)

- T7 steps 3–5 validated in the editor (image, counts, Vulkan validation) and T7 step 6's benchmark run: T8's benchmark compares against it.
- A saved benchmark camera "street looking at the façade" (the T8 reference case; the plan has mentioned it since T5).
- T7 step 0's manual checks are still open; T8 does not depend on cascade 0, but the instance-culling baseline does.

### Context (from the docs, verify in the code)

- Projection: Vulkan depth [0, 1] (`GLM_FORCE_DEPTH_ZERO_TO_ONE`), **no reverse-Z**, depth test `LessOrEqual` → larger depth = farther.
- Hybrid frame today: CullClear → InstanceCull (all views) → MeshletCull (per view, `DispatchIndirect`) → PreDepth (main view) → Shadow (cascades) → Sky + Forward → DebugLines → Composite. Pass registration order matters (`RenderGraph::Compile` folds consecutive graphics passes with the same attachments; see T14).
- `InstanceCull` / `MeshletCull` already test frustum (+ cone in MeshletCull) with `CullView` (192 B, includes `ConeTestReference` and `CullView_Orthographic`).
- RenderGraph tracks buffers and textures; `ImportImage(Handle<Image>, name, initialAccess)` exists for storage images. Check whether `Image` exposes per-mip views for storage writes and sampling; add the minimum needed in the RHI if not.

### Design

#### 1. Algorithm: Nanite-style two phases, no per-object history

Variant chosen: test against **last frame's HZB** in phase 1, rebuild the HZB from phase 1's depth, retest only the rejected set in phase 2 (Karis 2021; zeux/niagara). It needs no per-instance "visible last frame" bits; the only state carried across frames is the HZB and last frame's view-projection. It is correct by construction: anything phase 1 rejects is retested in phase 2 against the current frame's own depth, so a wrong phase-1 rejection (camera moved, object moved, disocclusion) costs time, never a missing object.

```text
Phase 1  InstanceCull   frustum + HZB(prev, prevViewProj)  visible -> work items P1 | occluded -> instance list P2
         MeshletCull    frustum + cone + HZB(prev)          visible -> VisibleMeshlets/draws P1 | occluded -> meshlet list P2
         PreDepth P1    main view
         BuildHZB       from SceneDepth (P1 only)
Phase 2  InstanceCull   instance list P2 vs HZB(current)    visible -> work items P2 (all its meshlets)
         MeshletCull    meshlet list P2 + work items P2: frustum + cone + HZB(current) -> VisibleMeshlets/draws P2
         PreDepth P2    main view, adds depth
         BuildHZB       from SceneDepth (final) -> next frame's HZB(prev)
Then     Shadow (cascades: P1 lists, no occlusion) -> Sky + Forward (P1 + P2 draws) -> ...
```

- **Main view only.** Cascades keep frustum + cone (shadow casters behind the camera's occluders still cast). Shadow-map occlusion is out of scope.
- **Meshlet granularity only.** Instance granularity (T6) stays unchanged as the baseline. HZB for Instance mode is out of scope unless Adrian authorises it (open question below).
- **Draws per phase.** P1 and P2 write separate count regions and command ranges, so PreDepth P2 draws only P2, and Forward issues two `DrawIndexedIndirectCount` per bucket (P1 range, P2 range). `VisibleMeshlet` keeps its meaning (TODO.md → Scope rules); P2 appends into its own region of the same list.
- **Invalid history** (first frame, resize, camera cut / teleport between saved cameras, HZB toggle just enabled): phase 1 skips the occlusion test (everything that passes frustum/cone is drawn in P1). One CPU flag in the push constants.
- **Moving objects:** Bistro is static. The phase-1 test uses current instance bounds with last frame's view-projection; for a moved object this can only cause a P1 rejection that P2 recovers. No previous-transform buffer.

#### 2. HZB

- Persistent `R32_SFLOAT` image owned by `HybridDeferredSceneRenderer`, full mip chain. Mip 0 = previous power of two of the SceneDepth size in each dimension (zeux/niagara convention); recreated on resize (and history marked invalid).
- **Max reduction** (no reverse-Z: farthest depth wins, conservative). Each texel of mip N covers its full footprint in mip N−1, including odd/non-power-of-two edges — no texel of the source may be skipped.
- Build: compute, one dispatch per mip (`HZBBuild.comp`), built twice per frame (after P1, after P2). A single-pass downsampler (FidelityFX SPD) is out of scope.
- Sampling for the test: a sampler with `VK_SAMPLER_REDUCTION_MODE_MAX` (core in Vulkan 1.2, `samplerFilterMinmax`) lets one bilinear fetch return the max of a 2×2 footprint. Claude Code checks the feature and the format feature bit (`SAMPLED_IMAGE_FILTER_MINMAX_BIT` for `R32_SFLOAT`) in the actual device chain before using it; fallback = 4 explicit `texelFetch` + `max`. Decide in Step 1 and document.
- Single image, sequential reuse within the queue: P1 reads it (last frame's final) → BuildHZB overwrites (P1 depth) → P2 reads → BuildHZB overwrites (final). The RenderGraph orders it; the import's `initialAccess` must reflect last frame's final write.

#### 3. Occlusion test (shared include, one level deep — see TODO open question on `GLSLIncludeProcessor`)

1. Transform the bounding sphere to view space (instance: `WorldBoundingSphere`; meshlet: `TransformMeshletSphereToWorld`).
2. If the sphere intersects or crosses the near plane → visible (no test).
3. Project the sphere to a screen-space AABB (Mara & McGuire 2013, as in niagara's `projectSphere`) and its **nearest** depth (center moved by the radius towards the camera, projected).
4. Mip = `ceil(log2(max(width, height) in HZB texels))`, so the AABB covers at most 2×2 texels at that mip; one max-reduction fetch (or 4 texel fetches) at the AABB centre.
5. Occluded if `nearestDepth > hzbDepth` (no reverse-Z). Any doubt (off-by-one in the mip, rounding) must resolve towards **visible**.

#### 4. Lists and buffers

- P2 instance list: `uint instanceIndex[]` + count + `DispatchIndirect` args for InstanceCull P2.
- P2 meshlet list: reuse `MeshletWorkItem` (chunks) or a flat `{instance, meshlet}` list + `DispatchIndirect` args — choose in Step 2 and justify (the T7 chunk path already exists).
- All device-local, per frame in flight, worst-case sized like T7's buffers; report the MB.
- Count regions: P1 and P2 for visible meshlets/draws; stats regions for "occluded in P1", "recovered in P2" (instances and meshlets separately). Follow T7's `CountRegionCount` pattern.

#### 5. Modes, debug, stats

- `Occlusion culling: On / Off` (Meshlet granularity only), default Off until Adrian validates it.
- `Debug: HZB` view: show a selected mip of the HZB (linearised) in Composite.
- `Debug: force all to phase 2` (validation only): phase 1 rejects everything that passes frustum/cone, so the whole frame is drawn by P2. Image must be identical.
- Freeze culling view (reuse T6's) also freezes the HZB/history used by the test, so occlusion can be inspected from another angle.
- Stats (main view): instances/meshlets occluded in P1, recovered in P2, final visible; triangles submitted P1/P2. CSV columns like T7 step 6; `schema_version` bump.

### Steps (one per turn: plan → diff → stop; Adrian builds, tests, benchmarks and commits)

1. **HZB resource + build, no culling change.** Image + mips + views, `HZBBuild.comp`, built once at the end from the final depth, RenderGraph wiring, `Debug: HZB` view, minmax-sampler decision. **Check:** mips look right (farther wins, no holes at odd edges), resize works, validation clean, image unchanged.
2. **Two-phase plumbing at meshlet level, no occlusion test yet.** P2 meshlet list + `DispatchIndirect`, MeshletCull P2 pass, PreDepth P2, Forward drawing both ranges, second HZB build, `Debug: force all to phase 2`. **Check:** image identical with the debug toggle on and off; P2 empty when off; validation clean.
3. **Occlusion test for meshlets** in MeshletCull P1 (previous HZB + previous view-projection, invalid-history flag) and P2 (current HZB). Stats for meshlets. **Check:** image identical to Occlusion Off at all saved cameras, while switching cameras and while rotating fast (no missing or flickering geometry); fewer meshlets on the façade camera; validation clean.
4. **Occlusion test for instances** in InstanceCull P1 + P2 instance list + InstanceCull P2 via `DispatchIndirect`. Stats for instances. **Check:** same as step 3; instances occluded > 0 on the façade camera.
5. **Benchmark tooling:** CSV columns, `Occlusion` mode column, memory lines. Claude Code only prepares it and says what to run.
6. **Benchmark (Adrian):** saved cameras + façade × {Meshlet + cone, Meshlet + cone + HZB} × 3 runs → `docs/benchmarks/occlusion-culling.md`: GPU per pass (InstanceCull P1/P2, MeshletCull P1/P2, HZB build ×2, PreDepth P1/P2, Shadow, Forward), visible meshlets/triangles per phase, P2 recovery rate.

### Acceptance criteria

- No missing or popping geometry with occlusion on, including camera teleports between saved cameras and fast rotation (phase 2 guarantees it; any artifact is a bug).
- Image identical Occlusion On vs Off at all saved cameras (screenshot-diff), including masked foliage and near shadows.
- Synchronization validation clean, including the HZB read/write sequence across frames in flight.
- Façade camera: visible meshlets and triangles clearly lower than T7's Meshlet + cone. Report the numbers; do not predict them.
- `docs/architecture/gpu-driven-pipeline.md` updated: stage 4 currently says "draw what was visible last frame"; replace it with the variant implemented here.

### Known risks

- **Conservativeness bugs** (wrong mip, wrong depth convention, sphere crossing the near plane, odd-size edges in the build) show up as missing geometry. Step 1's debug view and Step 3's camera sweep exist for this.
- **Phase-2 cost when temporal coherence is poor** (fast camera, cuts): P1 rejects too much, P2 does the work. The "recovered in P2" stat makes it visible.
- **Two HZB builds per frame** at 1440p: measure in step 6; SPD is the answer only if the profile says so (Scope rules).
- **Shadows don't benefit:** cascades keep their T7 cost. Expected; RT shadows (T10) replace CSM anyway.
- **Forward draws two ranges per bucket:** twice the count-buffer reads; negligible, but note it.

### Out of scope

Occlusion culling for shadow cascades, HZB for Instance granularity, a single-pass HZB downsampler, per-triangle culling, reverse-Z, the visibility buffer (T9), mesh shaders (T12).

### Open questions (Adrian)

- Instance granularity + HZB as an extra benchmark row ("is a whole instance with HZB better than meshlets with HZB?"). Default: no, out of scope.

### References

- Haar & Aaltonen, "GPU-Driven Rendering Pipelines", SIGGRAPH 2015 — https://advances.realtimerendering.com/s2015/aaltonenhaar_siggraph2015_combined_final_footer_220dpi.pdf
- Karis, Stubbe, Wihlidal, "Nanite: A Deep Dive", SIGGRAPH 2021 — https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf
- Mara & McGuire, "2D Polyhedral Bounds of a Clipped, Perspective-Projected 3D Sphere", JCGT 2013 — https://jcgt.org/published/0002/02/05/
- zeux/niagara (`drawcull.comp`, `depthreduce.comp`) — https://github.com/zeux/niagara
- Vulkan spec, sampler reduction mode (`VkSamplerReductionModeCreateInfo`).

## Progress

### Step 1 — HZB resource + build, no culling change

Before writing code: checked `Device`'s actual feature chain — `samplerFilterMinmax` is a core Vulkan 1.2 feature (`VkPhysicalDeviceVulkan12Features`), queried alongside the device's other `Vulkan12Features` and now also enabled when supported; `vkGetPhysicalDeviceFormatProperties` on `R32_SFLOAT` is queried at `HZBBuilder` construction for `VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT`. Both must hold for the minmax sampler path; otherwise `HZBBuild.comp` falls back to 4 explicit `texelFetch` + `max`. `Image`/`ImageView` already supported per-mip views via `BaseMip`/`MipCount` — no RHI change needed there.

Changes:
- `Device`: new `SupportsSamplerFilterMinmax()`, backed by `VkPhysicalDeviceVulkan12Features::samplerFilterMinmax` (queried, and now also enabled in `enabledVulkan12Features` when supported). Not asserted — optional.
- `Image`: new `SamplerReductionMode` enum (`WeightedAverage`/`Min`/`Max`) and `SamplerSpecification::ReductionMode`; `ImageView::Invalidate()` chains a `VkSamplerReductionModeCreateInfo` into the sampler when non-default.
- `RenderGraph.cpp`: `SubresourceRangeFor` took a hardcoded `levelCount = 1` for every imported image/render-target barrier. Harmless today since every existing imported resource is single-mip, but wrong for the HZB's multi-mip image. Fixed to derive `levelCount` from the resolved image's `ImageSpecification::Mips`.
- New `Renderer/Culling/HZBBuilder.h/.cpp`: owns the HZB `Image` (R32_SFLOAT, full mip chain, `ImageUsage::Storage`, kept in `VK_IMAGE_LAYOUT_GENERAL` for its whole lifetime), per-mip storage + sampled views, one `BindGroup` per mip, and the `HZBBuild` compute pipeline. Mip 0 = previous power of two of SceneDepth's size (zeux/niagara convention), built from SceneDepth with a dynamic per-texel range loop (no source texel skipped at the non-power-of-two edge). Every later mip is an exact 2× reduction of the previous one, via the minmax sampler when available or 4 texel fetches otherwise.
- New `Resources/Shaders/Culling/HZBBuild.comp`: implements both reduction paths above, selected by a push-constant flag per dispatch.
- New `Resources/Shaders/Debug/HZBDebug.frag`: own fragment shader (reuses `Composite.vert`'s fullscreen triangle) for the "Debug: HZB" view; reads the selected mip as a storage image (`imageLoad`, since the HZB never leaves `VK_IMAGE_LAYOUT_GENERAL`) and shows it linearized/normalized by the current camera's near/far.
- `HybridDeferredSceneRenderer`: owns `m_HZBBuilder` (`Scope<HZBBuilder>`, same ownership pattern as `m_InstanceCulling`); built/destroyed/resized alongside `m_SceneDepth`. `AddHZBBuildPass` imports the HZB image into the RenderGraph and records one `HZBBuild` dispatch per mip at the end of the frame, after `AddDebugLinePass` and before Composite. `AddHZBDebugPass` is a separate pass/pipeline/bind-group, mutually exclusive with `AddCompositePass` for the frame, so `ForwardSceneRenderer` and the shared `Composite.frag` stay untouched. "Debug: HZB" checkbox + mip slider + reduction-mode label added to `OnImGuiRender`. `m_SceneDepth`'s `ShaderResource` flag changed `false → true` (needed so the HZB build can sample it for mip 0).
- No culling change: `InstanceCull`/`MeshletCull` and their occlusion behavior are untouched; the HZB is built but not yet read by anything but the debug view.

Validation pending (Adrian): build Debug + Release; run Hybrid in the editor; toggle "Debug: HZB" and sweep its mip slider — confirm mips look right (farther wins, no holes/artifacts at odd edges, especially mip 0's non-power-of-two reduction); resize the viewport and confirm the HZB rebuilds correctly; check the ImGui reduction-mode label to see which path this device actually takes; inspect Vulkan validation output for the new resource (image creation, layout transition, mip-to-mip barriers, RenderGraph's own barrier now covering all mips); confirm normal (non-debug) rendering is pixel-identical to before this change, since nothing yet reads the HZB outside the debug view. Implemented; build/runtime validation pending.

Bugfixes found during Adrian's validation:
- Linker errors for `HZBBuilder`'s methods: stale `Cerberus.vcxproj`/`.vcxproj.filters` (new files hadn't been globbed in). Fixed by regenerating via `scripts/Win-GenProjects.bat`.
- `CORE_ASSERT` on loading another level: `HZBBuilder`'s destructor never unloaded its `"HZBBuild"` shader, unlike `InstanceCulling`'s destructor unloading `InstanceCull`/`MeshletCull`. Fixed by adding the missing `ShaderLibrary::Unload("HZBBuild")` call.

### Step 2 — Two-phase plumbing at meshlet level, no occlusion test yet

Changes:
- `InstanceCulling`: new `CullPhase` enum (`Phase1`/`Phase2`). Args/Count/WorkItem/DispatchArgs/VisibleMeshlet buffers (+ capacities) are now indexed per phase; `CullView` and the stats-readback buffers (Phase1-only) stay single-dimension. `Dispatch()` takes a `destinationPhase` parameter (default `Phase1`) selecting which phase's WorkItem/DispatchArgs it writes; `DispatchMeshletCull()` takes an explicit `phase` parameter. `InstanceCull`'s one compute dispatch never runs twice (Phase2 instance-level rejection is step 4); it only ever targets one phase's output buffers per frame.
- `HybridDeferredSceneRenderer::PrepareCullingAndSubmission`: ensures Phase2's buffers alongside Phase1's when meshlet granularity is on; imports Phase2's RG buffer handles; CullClear clears both phases every frame; a new `MeshletCullPhase2` compute pass runs after `MeshletCull`, consuming Phase2's work-item list and producing Phase2's Args/Count/VisibleMeshlet buffers.
- New `AddPreDepthPhase2Pass`: draws only Phase2's range, `LOAD_OP::LOAD` (not `CLEAR`) so it accumulates on top of Phase1's depth — safe because Forward's geometry pipelines have `DepthWrite = false` (verified in the pipeline setup), so SceneDepth is final once both PreDepth passes run. No-op when Phase2 is empty.
- `AddForwardGeometryPass`: issues a second indirect draw per bucket for Phase2's range, guarded by `Phase2VisibleMeshletRG` being valid (no-op, indirect count 0, unless the debug toggle routed work there).
- HZB build split into `ImportHZB()` (imports the image once per frame) and `AddHZBBuildPass(sceneDepthRG, hzbRG, passName)`, called twice with the same `RGTextureHandle` — once after PreDepth P1, once after PreDepth P2 — so the graph's existing per-resource barrier logic serializes the two writes to the same image instead of treating them as two unrelated imports (`RenderGraph::ImportImage` does not deduplicate by underlying image handle).
- Pass order in `Render()`: PreDepth P1 → HZBBuild (Phase1 depth) → PreDepth P2 → HZBBuild (final depth) → Shadow → Sky + Forward → DebugLines → Composite/HZBDebug.
- New `m_DebugForceAllToPhase2` + "Debug: force all to phase 2" checkbox in `OnImGuiRender`: routes `InstanceCull`'s output to Phase2 instead of Phase1, so the whole frame's meshlet work flows through the new Phase2 path with the real image unchanged.
- No occlusion test yet: Phase1/Phase2 selection is purely the debug toggle; HZB is built twice but still only read by the debug view.

Flagged, not yet measured: doubled meshlet-draw buffer memory (Args/Count/WorkItem/DispatchArgs/VisibleMeshlet ×2); PreDepth P2 and Forward's second indirect draw always run (indirect count 0 when Phase2 is empty — negligible per the known-risks list); Phase2 stats are not yet counted in the visible-instance/meshlet readback (deferred to steps 3–4).

Validation pending (Adrian): build Debug + Release; run Hybrid; toggle "Debug: force all to phase 2" on and off at a few saved cameras — confirm the image is pixel-identical both ways, and that nothing draws when off (Phase2 passes must be true no-ops); inspect Vulkan validation output for the two sequential HZB builds and the new Phase2 buffers (barriers, lifetimes); confirm normal (toggle off) rendering is unchanged from step 1. Implemented; build/runtime validation pending.

### Step 3 — Occlusion test for meshlets

Changes:
- New `Resources/Shaders/Common/HZBTest.glsl`: `HZBTestView` (mirrors `InstanceCulling.h`'s struct), `ProjectSphereToHZBUV` (Mara & McGuire 2013, as in zeux/niagara's `projectSphere`, re-derived for Cerberus's GLM view convention — camera looks down −Z, so callers pass forward-positive `-viewPos.z`), `SampleHZBMax` (one minmax-sampler fetch or 4 `texelFetch` + max, same two paths `HZBBuild.comp` uses), `IsOccludedByHZB` (never occluded when the sphere crosses the near plane).
- `HZBBuilder`: new `GetFullChainSampledView()` — one sampled view over the whole mip chain (vs the per-mip storage views `HZBBuild.comp` already had), so the occlusion test can sample whichever mip the projected footprint picks.
- `InstanceCulling`: new `HZBTestView` struct (96 B) + `BuildHZBTestView(view, projection)`; new `MeshletCullHZBParams` (enabled flag, test-view buffer address, minmax-sampler flag, HZB mip0 size/count, forward-to-Phase2 flag + its chunk capacity); `DispatchMeshletCull` takes it. New `UploadHZBTestView`/`GetHZBTestViewBufferAddress` (per `CullPhase`, reusing that enum as the previous/current-view slot key) and `SetHZBView` (wires the sampled view into a new one-sampler `BindGroup`/`BindGroupLayout`, set 0 binding 0). `MeshletCullPushConstants` grew 104 B → 152 B for the new fields (explicit trailing padding, same convention as the existing blocks); `CountRegionCount` 5 → 6 for a new "occluded by HZB" stats region.
- `Resources/Shaders/Culling/MeshletCull.comp`: includes `HZBTest.glsl`, binds the HZB as `sampler2D` (set 0, binding 0), mirrors the new push-constant fields, and runs the test after the cone test (both already passed) when `FLAG_HZB_TEST_ENABLED` is set. An occluded meshlet increments the new stats region and, when `FLAG_FORWARD_REJECTS_TO_PHASE2` is set, is appended as a singleton (`MeshletCount = 1`) `MeshletWorkItem` chunk to Phase2's work-item buffer instead of being dropped — reuses Step 2's chunk mechanism rather than a new buffer type.
- `HybridDeferredSceneRenderer`: `PrepareCullingAndSubmission` takes `hzbRG` (MeshletCull P1 now reads the HZB) and uploads both `HZBTestView`s every frame meshlet granularity is on — Phase1's slot gets last frame's main view (`m_PreviousMainHZBTestView`, carried from the previous frame, before this frame's upload overwrites it), Phase2's slot gets this frame's own view, captured from new `m_FrozenMainView`/`m_FrozenMainProjection` members (updated only when "Freeze culling view" is off, so the HZB test's viewpoint freezes with the rest of culling). `AddMeshletCullPhase2Pass` is a new method, split out of `PrepareCullingAndSubmission` because it has a real data dependency Step 2's plumbing-only ordering didn't: it must run after the Phase1-depth HZB build. `Render()`'s order is now PreDepth P1 → HZBBuild(P1) → `AddMeshletCullPhase2Pass` → PreDepth P2 → HZBBuild(final) → Shadow → ...; `ImportHZB()` moved earlier so `hzbRG` exists before `PrepareCullingAndSubmission`.
- Invalid history: new `m_HZBHistoryValid` (false on construction/resize, true afterward) skips Phase1's test entirely on the frame it's false, since there is no real previous-frame HZB/view yet. `m_PreviousMainHZBTestView` is cached, not recomputed from a stale camera.
- New "Occlusion culling (HZB)" checkbox (`m_UseHZBOcclusion`, default **off** per spec section 5) gates `MeshletCullHZBParams::Enabled` for both phases — this is the on/off switch the step's Check line (image identical to Occlusion Off) needs; the debug "force all to phase 2" toggle still works independently (instance-level routing, unrelated to the HZB test) and now also respects this switch (no occlusion re-test on its forced Phase2 draws when occlusion is off).
- `GetMeshletCullStats` takes a new `outOccludedByHZB` parameter (region 5, same per-bucket sum pattern as frustum/cone); `OnImGuiRender` prints it as "Meshlets occluded by HZB (main view)".

Flagged, not yet measured/validated:
- The Mara-McGuire projection and the clip-space depth conversion (`Proj22`/`Proj32` from the actual `glm::perspective` matrix) are hand-derived and unverified on real hardware.
- Phase1 and Phase2 visible-meshlet/triangle counts are not yet reconciled into one "final visible" stat (deferred to steps 5–6, per the spec's stats bullet).
- Only meshlet granularity gets the test; instance granularity + HZB is step 4 (out of scope here, and an open question for whether it's ever benchmarked).

Validation pending (Adrian): build Debug + Release; run Hybrid; with "Occlusion culling (HZB)" off, confirm the image is pixel-identical to before this step at all saved cameras (this is the step's main acceptance check); turn it on and compare against Off at all saved cameras, while switching cameras and rotating fast — no missing or flickering geometry (Phase2 must recover every Phase1 misprediction); on the façade camera, confirm "Meshlets occluded by HZB" is non-zero and the draw/triangle counts drop versus Off; confirm "Debug: force all to phase 2" still looks unchanged with occlusion off; inspect Vulkan validation output for the new HZB sampled-image read in MeshletCull and the Phase2 work-item write from inside MeshletCull P1. Implemented; build/runtime validation pending.

Bugfixes found during Adrian's validation:
- **Geometry disappearing with "Occlusion culling (HZB)" on.** Phase2's work-item buffer (holding the singleton 1-meshlet chunks MeshletCull P1 forwards for HZB rejects) was sized and addressed with `maxChunksPerView` — Phase1's 64-meshlets-per-chunk capacity (`RenderScene::MeshletChunkCapacity`, `(meshletCount + 63) / 64`). But a forwarded reject needs one slot per *meshlet*, not per up-to-64, so the worst case (many meshlets occluded at once) needed up to 64× the reserved capacity; once exceeded, the forwarding `atomicAdd` overran into the next view's region, corrupting/dropping meshlets. Fixed by giving Phase2's work-item buffer its own stride, `argsPerView` (the per-view meshlet-draw capacity, already sized for one slot per meshlet) — both where it's written (`MeshletCullHZBParams::Phase2MaxChunksPerView`, and `InstanceCull.comp`'s debug-forced path, see below) and where `AddMeshletCullPhase2Pass` reads it back, so the write and read stride always match.
- **Shadows going blank with "Debug: force all to phase 2" on.** `InstanceCull`'s one dispatch covers every view (main + all cascades) at once; the old code picked one destination phase for the *whole* dispatch, so the debug toggle routed cascades' meshlet chunks into Phase2 too — but Shadow only ever reads Phase1 (cascades are occlusion-free by design). Fixed by always targeting Phase1 for every view and adding a per-invocation check in `InstanceCull.comp` (`DebugForceMainViewToPhase2`, new push-constant field) that redirects only `viewIndex == 0` (the main view) to Phase2's buffers when the toggle is on; cascades are untouched by the toggle. Required `InstanceCullPushConstants`/`InstanceCull.comp` to carry both phases' buffer addresses simultaneously (104 B → 136 B) instead of switching between them, since both can now be written in the same dispatch.

Open issue, still being diagnosed: Adrian reports background geometry still missing with "Occlusion culling (HZB)" on (both with and without "Debug: force all to phase 2"), after the two fixes above. A stats-only comparison of two screenshots initially looked healthy but was misleading — Adrian confirmed the images themselves show missing geometry that the matching stats didn't reveal. Also clarified: "Occlusion ON + Force ON" is not a valid way to prove the system works, because forcing the main view straight to Phase2 means PreDepth P1 draws nothing that frame, so the HZB built right after is empty/far-plane, and Phase2's own occlusion re-test against an empty HZB trivially passes almost everything — the appearance of "everything visible" in that combination is an artifact, not evidence of correctness.

To narrow this down, added a debug stat exposing the main-view meshlet-draw count actually submitted through Phase1 vs. Phase2 (`InstanceCulling`'s count-readback mechanism, previously Phase1-only, is now per-phase):
- `InstanceCulling::EnsureCountCapacity`/`CopyCountsToReadback`/`ReadVisibleCounts` take an explicit `CullPhase` parameter; `m_ReadbackBuffers`/`m_ReadbackViewCounts` became `[CullPhaseCount][FrameCount]`. Phase2's readback only has meaningful data in the meshlet-draw/-culled/-occluded regions (region 2 onward) since Phase2 never gets its own `InstanceCull` dispatch — `InstanceCull.comp` always targets Phase1's `CountBuffer` regardless of debug/HZB routing.
- `HybridDeferredSceneRenderer` gained a `MeshletCullPhase2Readback` compute pass (added at the end of `AddMeshletCullPhase2Pass`, mirroring Phase1's existing `InstanceCullReadback`) and a parallel `m_CullStatsCachePhase2`/`m_CullStatsViewCountPhase2` cache read in `Render()` alongside Phase1's.
- New `GetMeshletDrawnByPhaseStats(outPhase1Drawn, outPhase2Drawn)` sums each phase's meshlet-draw region (region 2) over buckets for the main view; shown in `OnImGuiRender` as "Meshlets drawn via Phase1 (main view)" / "... via Phase2 (main view)" whenever "Occlusion culling (HZB)" is on.
- Root cause of the missing-background-geometry report is still unknown; this stat is meant to help Adrian empirically distinguish between Phase1 over-rejecting without full Phase2 recovery, a residual bug in the forwarding/consumption path, or a synchronization/projection issue.

Adrian confirmed the scene was fully static when the missing-geometry screenshot was taken, with Phase2 recovering 0 — since Phase2 only resolves *temporal* mispredictions, a static frame with 0 recovered does not indict Phase2; the bug must be in Phase1's own HZB test or its inputs. A static-code audit (depth convention, `HZBTest.glsl`'s UV-AABB swizzle and mip-selection math, `TransformMeshletSphereToWorld`'s conservative-scale formula, RenderGraph pass ordering) found nothing obviously wrong, and surfaced a separate, real, unfixed bug: shadow cascades also undergo HZB occlusion testing against the main camera's HZB (`DispatchMeshletCull`'s `Flags` push-constant applies uniformly across its per-view dispatch loop, with no per-view gate, and `AddShadowPasses` reads the same Phase1 buffers Phase1's `MeshletCull` writes) — not yet fixed, parked until requested.

Added a debug visualization to let Adrian empirically pinpoint the false-positive occlusion: every meshlet Phase2's dispatch *finally* drops as HZB-occluded (i.e. not forwarded further, since Phase1 never finally drops anything) is now additionally captured to a dedicated, phase-independent side channel and drawn with a translucent red overlay, depth-tested against the real final SceneDepth but never writing it — a visible red patch with nothing really in front of it is direct proof of a false-positive occlusion; no patch (or one hidden behind real geometry) confirms the reject was correct.
- `InstanceCulling`: new flat (non-per-phase, non-per-view) debug-reject buffer set (`m_DebugHZBRejectArgsBuffers`/`VisibleMeshletBuffers`/`CountBuffers`, sized by `EnsureDebugHZBRejectCapacity` to `argsPerView` slots — the worst case, every meshlet individually dropped) plus `ClearDebugHZBRejectCount` and getters. `MeshletCullHZBParams::DebugCaptureRejects` (meaningless when `ForwardRejectsToPhase2` is true); `MeshletCullPushConstants` grew 152 B → 176 B for the three new buffer addresses.
- `Resources/Shaders/Culling/MeshletCull.comp`: new `FLAG_DEBUG_CAPTURE_HZB_REJECTS`; a meshlet finally dropped by the HZB test (the `else` branch alongside `FLAG_FORWARD_REJECTS_TO_PHASE2`) is appended to the debug buffers instead of just being counted.
- New `Resources/Shaders/Debug/HZBRejectDebug.frag`, paired with `PreDepth.vert` unchanged (same vertex pulling/meshlet resolution via raw BDA, no material needed) — flat translucent red (`vec4(1,0,0,0.5)`).
- `HybridDeferredSceneRenderer`: new "HZBRejectDebugOverlay" graphics pass (`AddHZBRejectDebugPass`), drawn in the same attachment set as Sky/ForwardGeometry/DebugLines, right after `AddDebugLinePass`. Reuses `RenderPreDepthPass`/`PreDepthPassResources`/`PreDepthPassParameters` unchanged via its `UseIndirect`+`UseIndirectCount` path (one `DrawIndexedIndirectCount` against the debug args/count buffers) and `m_PreDepthBindGroup` unchanged (only needs `CameraData`) — only a new fragment shader, a new blended/depth-tested-no-write pipeline (`m_HZBRejectDebugPipeline`, `SrcAlphaOneMinusSrcAlpha`, `DepthOperator::LessOrEqual`, `DepthWrite=false`), new RG-tracked debug buffers threaded through `CullingSubmissionPlan`/`FrameRasterResources`, and the pass registration are genuinely new. The debug buffers' capacity-ensure/address/RG-import are all gated by `m_DebugVisualizeHZBRejects && m_UseHZBOcclusion`, mirrored identically at every site (capacity in `PrepareCullingAndSubmission`'s first `useMeshletGranularity` block, RG import in its second, the `CullClear` pass's clear call, `AddMeshletCullPhase2Pass`'s `DebugCaptureRejects`/builder declarations, and `AddHZBRejectDebugPass`'s own early-out) so the real culling/HZB/shadow data path is untouched when the toggle is off.
- New "Debug: visualize HZB rejects" checkbox (`m_DebugVisualizeHZBRejects`), next to "Debug: force all to phase 2"; shows an inline warning when checked without "Occlusion culling (HZB)" also on.

Validation pending (Adrian): build Debug + Release; run Hybrid on the static scene from the original bug report; enable "Occlusion culling (HZB)" and "Debug: visualize HZB rejects"; check whether any red-tinted patch appears, and whether anything is actually behind it in the real depth buffer (a patch with nothing behind it confirms the false-positive-occlusion hypothesis and narrows the bug to Phase1's HZB test/inputs; no patch points elsewhere, e.g. at the raster/compaction/addressing path instead of the HZB test itself). Inspect Vulkan validation output for the new debug buffers' read/write barriers (`MeshletCullPhase2`'s writes, the new overlay pass's indirect-draw reads). Implemented; build/runtime validation pending.

Adrian ran it: the overlay confirmed large, persistent false-positive occlusion (whole banners, a wall ornament) with `Meshlets drawn via Phase2: 0` on a fully static frame — consistent with the false-positive-occlusion hypothesis. Backing the camera away made more (smaller/farther) objects turn red, up to the screen going almost entirely red, then `VK_ERROR_DEVICE_LOST`. Adrian's hypothesis: the HZB test against higher (coarser) mips is where this breaks down — not yet confirmed, next to investigate.

**Bugfix (in the debug tool itself, not the HZB system):** the device-lost crash was an out-of-bounds GPU buffer write in the new debug-reject capture, not evidence about the HZB test. `DebugOutArgs`/`DebugOutVisibleMeshlets`/`DebugOutCount` are one flat buffer with no per-view separation, but `DispatchMeshletCull`'s per-view loop runs the debug-capture code for every view (main + all shadow cascades — the same `Flags`-applies-uniformly-per-view issue as the shadow-cascade HZB bug above), while `EnsureDebugHZBRejectCapacity` was only ever called with `argsPerView` (one view's worth). Once occlusion misfired broadly across all 5 views at once, the atomic slot counter in `MeshletCull.comp` exceeded that undersized capacity with no bounds check, corrupting adjacent GPU memory. Fixed two ways: capacity calls now pass `cullViewCount * argsPerView`; `MeshletCullPushConstants`'s unused trailing padding field is repurposed as `DebugCapacity` (no size change, still 176 B) and `MeshletCull.comp` now hard-bounds-checks `debugSlot < Cull.DebugCapacity` before writing, as defense in depth regardless of host-side sizing.

Re-checked the mip-selection math (`HZBTest.glsl`): smaller screen footprint selects a *finer* mip, not coarser, so Adrian's "testing against coarser mips" hypothesis predicts the wrong direction and was dropped. Y-axis convention and the nearest-sphere-depth convention were re-verified against `VK_INVERTED_UP_COORD_SYSTEM`/front-face winding/viewport construction and `BuildHZBTestView` respectively; both check out. Current leading hypothesis: depth precision collapse at distance (non-reverse-Z, `near=0.1`/`far=10000`) — the resolvable depth step grows past typical bounding-sphere radii well within the scene's range, which would explain both the distance trend and small objects failing first.

Added three isolated, additive-only debug toggles (`m_UseHZBOcclusion` must also be on) to narrow this down:
- `m_DebugDisableRetestOcclusion`: skips HZB testing in Phase2 only (Phase1 untouched), to isolate the test itself from forwarding/raster submission.
- `m_DebugAddHZBMipMargin`: adds +1 to the selected mip in both Phase1 and Phase2 (`HZBTest.glsl`'s `IsOccludedByHZB` takes a new `mipMargin` parameter).
- `m_DebugForceHZBFallbackSampling` (`HZBBuilder::SetForceFallbackSampling`): forces the explicit-texelFetch path in both `HZBBuild.comp`'s mip builds and the HZB test, bypassing the hardware `VK_SAMPLER_REDUCTION_MODE_MAX` sampler for comparison; `texelFetch` ignores the bound sampler so no view recreation is needed.

Adrian ran the Phase2-isolation toggle: with it off, a lion-emblem wall ornament is missing (`Meshlets drawn via Phase2: 0`); with it on, the ornament reappears (`Meshlets drawn via Phase2: 369`). This isolates the bug to Phase2's own HZB occlusion test, ruling out forwarding/raster submission.

Mip-margin and fallback-sampling each partially recovered geometry on their own; exact AABB coverage made occlusion worse. That pattern (wider/more thorough sampling making things worse, not better) pointed at a wrong sample location rather than a coverage or precision problem. Root cause: `ProjectSphereToHZBUV`'s NDC-to-UV conversion negated Y (`projectedBounds.xwzy * vec4(0.5, -0.5, 0.5, -0.5) + vec4(0.5)`) while X used a direct `*0.5+0.5` mapping — an axis asymmetry not present anywhere else in the codebase's NDC-to-UV conversions (`ForwardPBR.glsl`'s `shadowUV`, the ray-tracing reprojection `prevUV` in `Raytrace_rgen.rgen`, both direct on both axes). The flipped Y caused the test to sample the vertically mirrored screen position — small/no error near vertical screen center, large and essentially unrelated-depth error near the top/bottom, worsening as objects moved across the frame with camera distance. Fixed by replacing the swizzled/signed conversion with the same direct `projectedBounds * 0.5 + vec4(0.5)` mapping used elsewhere; `screenBoundsUV.xy`/`.zw` keep their min/max-corner roles, so no downstream change was needed.

Adrian confirmed: with the fix in and all diagnostic toggles off, the original repro (missing background geometry, worse with camera distance) is resolved, and meshlet occlusion culling now shows a real performance improvement. The four diagnostic toggles (`m_DebugDisableRetestOcclusion`, `m_DebugAddHZBMipMargin`, `m_DebugForceHZBFallbackSampling`, `m_DebugUseExactHZBCoverage`, and their shader-side flags/parameters) were removed afterward; the only surviving change from this investigation is the one-line Y-axis fix in `ProjectSphereToHZBUV`.

### Step 4 — Occlusion test for instances

Adds a whole-instance HZB pretest in `InstanceCull`, ahead of per-meshlet culling, reusing the Initial/OcclusionRetest two-phase plumbing Steps 2-3 already built for meshlets.

Changes:
- `Common/InstanceData.glsl`: new `InstanceIndexBuffer` (flat `uint[]` buffer_reference), reused by both new shaders below.
- `InstanceCull.comp`: binds the HZB sampler (same set/binding MeshletCull uses) and gains a whole-instance pretest, gated to `viewIndex == 0` (main view only) and only when not already routed by the "force main view to occlusion retest" debug toggle. An occluded instance appends its index to a new instance occlusion retest list (`InstanceRetestList` + its own 1-entry `DispatchIndirectCommand`) and a new stats region, instead of emitting its meshlet work items this pass. Shadow cascades are unaffected -- this gate sits inside `InstanceCull.comp` itself, not only in the renderer, after the shadow-cascade HZB bug noted in Step 3.
- New `Resources/Shaders/Culling/InstanceCullOcclusionRetest.comp`: one workgroup per deferred instance (`local_size_x = 1`, matching the "one workgroup per retest entry" convention MeshletCull's own retest forwarding already uses). Retests the instance's bounding sphere against the current frame's HZB; if still occluded, counts it as finally dropped; if visible, emits its meshlet work items into the OcclusionRetest phase's existing meshlet work-item buffer -- the same buffer `DispatchMeshletCull(OcclusionRetest, ...)` already drains, so the meshlet occlusion retest needed no changes to consume them.
- `InstanceCulling.h/.cpp`: new `InstanceCullHZBParams` (shared by `InstanceCull`'s pretest and the new retest shader); new instance-retest list + dispatch-args buffers (phase-independent, sized to `instanceCount`); new `InstanceCullOcclusionRetest` pipeline; `EnsureInstanceRetestCapacity`/`ClearInstanceRetestDispatchArgs`/`DispatchInstanceOcclusionRetest`; `Dispatch()` takes the new `hzbParams`; `CountRegionCount` 6 -> 8 (new "instances deferred to retest" and "instances dropped after retest" regions).
- `HybridDeferredSceneRenderer`: new `AddInstanceOcclusionRetestPass`, registered between the Phase1 HZB build and the existing meshlet occlusion retest pass (`AddMeshletOcclusionRetestPass`), so recovered instances' meshlets reach the meshlet retest the same frame. `InstanceCull`'s RenderGraph pass now also reads the HZB and writes the new retest buffers (meshlet-granularity mode only); `CullClear` also clears the new dispatch-args buffer. New `GetInstanceOcclusionRetestStats` + two ImGui lines ("Instances deferred to retest by HZB" / "Instances dropped after retest"), shown next to the existing meshlet retest stats.
- Gated by the existing "Occlusion culling (HZB)" checkbox and `useMeshletGranularity`; no new toggle. The instance-level pretest is skipped on invalid HZB history (first frame, resize), same as the meshlet-level one.

Validation pending (Adrian): regenerate project files (new `.comp` file, same as Step 1's linker-error bugfix) before building. Build Debug + Release; run Hybrid; with "Occlusion culling (HZB)" off, confirm the image is pixel-identical to Step 3 (the new pretest never engages); with it on, confirm the image stays identical at all saved cameras, while switching cameras and rotating fast; on the façade camera, confirm "Instances deferred to retest by HZB" is non-zero and MeshletCull's own per-meshlet work drops further versus Step 3; confirm shadows are unaffected (cascades never defer to the instance retest); inspect Vulkan validation output for the new buffers' barriers (instance retest list/dispatch-args read-write across `InstanceCull`, the new `InstanceOcclusionRetest` pass, and the meshlet occlusion retest). Implemented; build/runtime validation pending.

### Visibility resource organization

- Renamed `InstanceCulling` to `SceneVisibility` and moved it and `HZBBuilder` to `Renderer/Visibility`. Grouped per-frame and per-phase buffers with their existing capacities, including the deferred-instance list and its indirect dispatch command. Explicit instance/meshlet dispatch method names distinguish visibility operations from RHI dispatch. Shader interfaces, RenderGraph dependencies and culling logic are unchanged.
- Static patch validation performed against the supplied working-tree snapshot; project regeneration, build and runtime validation remain pending.

### Unified visibility result (inline dual-write, no second Forward draw)

Forward previously issued two indirect draws per raster bucket -- one against Initial's accepted meshlets, one against OcclusionRetest's -- so PreDepth's two-pass structure (unavoidable: compute between them can't run inside one Dynamic Rendering scope) leaked into Forward, which runs after all compute for the frame has resolved and has no such constraint. Investigated whether OcclusionRetest could append directly into Initial's own output instead of keeping a second permanent result; reviewed `RenderGraph.h` (no transient/aliased resource support exists yet, so that path stayed out of scope) and the full capacity call sites in `HybridDeferredSceneRenderer.cpp` (Initial and OcclusionRetest are already sized identically off `DrawCommandCapacityPerView`, so `N1 + N2` can never exceed the already-reserved capacity -- no capacity change needed or made).

Changes:
- `MeshletCull.comp`: new `FLAG_ACCUMULATE_ACCEPTED` and three push-constant buffer addresses (`AccumulatedDrawCommands`/`AccumulatedVisibleMeshlets`/`AccumulatedCounts`). When set (OcclusionRetest dispatches only), every meshlet the shader accepts is written to its own retest-only output *and* appended to Initial's output, reusing the same subgroup ballot already computed for the retest-only atomic (one extra atomic per surviving subgroup, not per thread) and the same `bucketBase` formula (capacities match, so the arithmetic needs no adjustment).
- `SceneVisibility.h/.cpp`: `MeshletCullPushConstants` 176 -> 200 bytes (3 new `uint64_t` fields, verified by `offsetof`/`sizeof` `static_assert`s; still well under the push-constant budget the existing 176-byte block already assumed). `DispatchMeshletCulling(OcclusionRetest, ...)` now also resolves and binds Initial's own Args/VisibleMeshlets/Counts buffers and sets the new flag. Naming pass: `DrawCommands`/`DispatchCommands`-based field, method and `DebugName` names renamed to `IndirectDrawArgs`/`IndirectDispatchArgs` throughout, distinguishing the frame's accumulated visibility result (Initial's buffers, now the complete post-retest result) from OcclusionRetest's own pending/temporary buffers (`RetestIndirectDrawArgsBuffer`, etc.) and from PreDepth's temporary retest-only draw arguments. No new buffers; no capacity changes.
- `HybridDeferredSceneRenderer.h/.cpp`: matching rename of `CullingSubmissionPlan`/`FrameRasterResources`' retest-specific fields (`RetestIndirectDrawArgsRG`/`RetestCountRG`/`RetestIndirectDrawArgsBuffer`/`RetestCountBuffer`/`RetestIndirectDispatchArgsRG`); dropped stale "Phase2" pass-name strings (`MeshletCullPhase2Retest` -> `MeshletCullRetest`, etc.). `AddMeshletOcclusionRetestPass` now also declares `WriteBuffer`/`ReadWriteBuffer` on Initial's RG handles, since its dispatch writes them too -- the graph's existing per-resource barrier tracking (already used for every other retest buffer) orders this write correctly against PreDepth's earlier read and Forward's later read, with no new mechanism. `AddForwardGeometryPass` lost its second indirect draw and all `Retest*` reads entirely; it now issues exactly one draw per bucket against Initial's (accumulated) buffers. `AddPreDepthPass`/`AddRetestPreDepthPass`/`AddInstanceOcclusionRetestPass` are functionally unchanged -- PreDepth's second pass still draws only the pending retest-only buffers, since Vulkan's indirect-draw `offset` must be CPU-constant and can't target a GPU-determined tail slice of a growing shared list. `GetSubmittedGeometry`'s stats read Initial's `CountBuffer`, which now already holds the accumulated count after the dual-write, so no stats-reconciliation code was needed.
- Also fixed, incidentally required for this file to still build against the `SceneVisibility` rename above: `HybridDeferredSceneRenderer.cpp` was still calling the pre-rename `SceneVisibility` API (`GetDrawCommandBuffer`, `GetDispatchCommandBuffer`, `EnsureDrawCommandCapacity`, `EnsureDispatchCommandCapacity`, `ClearDispatchCommands`, `GetInstanceRetestDispatchCommandBuffer`, `ClearInstanceRetestDispatchCommands`, `GetDrawCommandViewByteOffset`); updated every call site to the current names, no argument changes.

Static review performed: push-constant layout hand-verified against `MeshletCull.comp`'s block field-by-field (offsets and total size match); every renamed call site grepped for stragglers (none found outside the unrelated `Swapchain::GetDrawCommandBuffer`); RenderGraph pass-registration order re-checked against the new write declarations. No capacities were reduced or changed.

Runtime validation performed (Adrian's explicit, one-time request, per-occasion exception in `CLAUDE.md`'s benchmark rule): Debug + Vulkan validation layers on Bistro, all 5 saved cameras, Meshlet+cone+HZB -- 0 `SYNC-HAZARD` messages, only the pre-existing benign `UNASSIGNED-CoreValidation-DrawState-InvalidRenderpass` warning. Release benchmark, same configuration, 4 runs each against a surgically reconstructed "before" (second Forward draw reinstated, new `WriteBuffer`/`ReadWriteBuffer` declarations removed) -- draw calls halved (8->4) and submitted instances/triangles identical on every run (no missing geometry, the risk flagged at approval); no reliable frame-time difference (an order-effect check reversing before/after run order flipped the sign per camera, ruling out a real regression or gain at this scene's scale). Full data and methodology: `docs/benchmarks/t8-inline-dual-write.md`. Implemented; validated.

## Result

Closed 2026-12-09 (Adrian). Delivered: HZB build (Step 1), two-phase plumbing (Step 2), meshlet occlusion test (Step 3), instance occlusion pretest (Step 4), and the unified visibility result with inline dual-write (measurements in `docs/benchmarks/t8-inline-dual-write.md`). Later changes to the retest (main view only, bounded budgets) belong to T19.
