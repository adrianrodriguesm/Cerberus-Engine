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

*(empty)*

## Result

*(empty until it closes)*
