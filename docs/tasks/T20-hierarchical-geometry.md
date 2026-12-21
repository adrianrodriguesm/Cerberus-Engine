# T20 — Hierarchical geometry and continuous cluster LOD

Status: planned (Adrian, 2026-12-17). High-level plan only; each subtask gets its own design section (data structures, algorithms, validation) and Adrian's approval before any code changes. Research and estimates: the Claude project docs "Cerberus: geometría virtualizada, jerarquía y cluster LOD" and "Cerberus: validación de cluster LOD y roadmap global".

## Spec

### Goal

Render Jungle Ruins correctly and with reasonable performance by replacing the flat meshlet expansion with a per-prototype cluster hierarchy: clusters, a simplification DAG and a BVH used for culling and continuous LOD selection on the GPU. Reference approaches: Nanite, meshoptimizer `clusterlod`.

### Constraints

- The renderer does not change until T20.1 shows, on Jungle Ruins, that the algorithm meets its gate.
- The raster BVH is independent of the ray-tracing BLAS/TLAS.
- Geometry is fully GPU-resident. Streaming and software rasterization are future work; assemblies are out of scope.
- Reuse the existing infrastructure: GeometryPool, compacted geometry, per-prototype instancing, the `VisibleMeshlet` contract, the 32-bit visibility buffer, mesh shaders and the HZB.
- The multi-command-per-bucket submission stays reverted. With LOD active, the largest per-bucket visible cluster count must fit in one device command with margin. Until T20.5, Jungle Ruins at full detail may still report overflow; that is a known state, not a bug to patch.
- One cluster generator: DAG level 0 replaces the current meshlet generation. The T20.1 code is the first version of the T20.2 builder, not a throwaway tool.

### Reuse, adapt, replace

| Component | Decision | Subtask |
|---|---|---|
| GeometryPool + BDA vertex pulling | Extend with hierarchy buffers | T20.4 |
| Compacted geometry (vertex references + local triangles) | Reuse as the cluster format | T20.2, T20.4 |
| T19 data layouts (128 B `GPUInstanceData`, 40 B vertices, shared geometry table) | Reuse | T20.4 |
| Per-prototype instancing | One hierarchy per prototype; instances point to its root | T20.4 |
| Instance culling (frustum + HZB) | First level of the traversal | T20.5 |
| Meshlet generation in `MeshProcessing` | Replace with DAG level 0 | T20.2 |
| `NativeMeshFile` (T18) | Extend with the hierarchy | T20.3 |
| Flat expansion (work items → MeshletCull) | Replace with BVH traversal; kept as reference until T20.6 | T20.5–T20.6 |
| `VisibleMeshlet`, visibility ID (25 + 7 bits) | Unchanged; clusters ≤ 128 triangles | T20.5 |
| Two-phase HZB retest | Apply to BVH nodes and clusters | T20.6 |
| Bounded reservations, overflow flags, diagnostics | Reuse to measure zero overflow | T20.5–T20.7 |
| Budget sizing | Recompute from measured demand | T20.6 |
| Unused indexed writes in the mesh path | Remove | T20.6 |
| Per-instance forward fallback, indexed path | Keep until measured; decide in T20.6 | T20.6 |

## Subtasks

### T20.1 — Baseline and cluster LOD validation (gate)

Goal: measure the current renderer and prove on the CPU that the DAG and LOD cut reduce the Jungle Ruins load enough.

- Runtime-validate the T19 items still marked pending; fix reference cameras (3 in Bistro, 4–5 in Jungle Ruins); capture the baseline: candidate and visible clusters, rasterized triangles, geometry and visibility memory, GPU time per pass, overflow per view.
- Build the DAG with `clusterlod` for the heaviest tree prototypes, then the rest of the scene; compare 64v/124t and 128v/124t clusters; simulate the LOD cut with real instance positions from the reference cameras.

Acceptance (gate; thresholds to be confirmed):

- Baseline benchmark in `docs/benchmarks/`.
- Largest per-bucket selected cluster count fits one device command with at least 2× margin in every reference view.
- Each DAG level removes ≥ 35 % of triangles, no stalled levels.
- Projected foliage area loss ≤ 10 % at the level used for mid distance.
- Total memory of all levels ≤ 2× the full-detail geometry.
- Cluster size chosen and compatible with the 128-triangle visibility ID limit.

If the gate fails, the plan is revisited before T20.2.

### T20.2 — Builder: clusters, DAG and BVH

Goal: turn the T20.1 code into the production builder, run once per prototype.

Acceptance: deterministic output; every Bistro and Jungle Ruins prototype builds; a validator checks parent error ≥ child error, locked group borders (no cracks) and conservative node bounds; rendering level 0 through the current path gives the same image as the baseline.

### T20.3 — Hierarchy serialization

Goal: extend `NativeMeshFile` so the processed geometry and its hierarchy load without rebuilding. Format version, source and build-parameter hashes, atomic writes, page-grouped data so future streaming does not need a format change.

Acceptance: Jungle Ruins loads from cache with no rebuild; bit-exact round trip; source, parameter or version changes invalidate the cache; corrupt or truncated files are rejected and rebuilt; load time measured against a rebuild.

### T20.4 — GeometryPool integration

Goal: make all cluster levels and the hierarchy GPU-resident, shared per prototype, without changing how frames are rendered.

Acceptance: GPU memory measured and within the T20.1 gate; memory diagnostics include the hierarchy; Bistro and Jungle Ruins render as in T20.2.

### T20.5 — Hierarchical culling and continuous LOD on the GPU

Goal: level-by-level BVH traversal doing frustum, cone and LOD selection in one pass and producing the same `VisibleMeshlet` list. HZB off in this subtask to isolate the change.

Acceptance: threshold 0 gives the T20.4 image in Bistro; Jungle Ruins selected clusters and triangles within ±20 % of the T20.1 prediction; no cracks; zero overflow in all reference views.

### T20.6 — Visibility and HZB adaptation

Goal: two-phase HZB on nodes and clusters, shadow views with their own LOD threshold, budgets from measured demand; remove the flat expansion and the unused indexed writes; decide the fallback and indexed path from measurements.

Acceptance: identical image with HZB on and off; zero overflow with HZB and shadows; visibility buffer memory below the baseline; each removed mechanism justified by a measurement.

### T20.7 — Validation in Bistro and Jungle Ruins

Goal: close T20 with numbers and visual comparisons.

Acceptance: Bistro no slower than the baseline at any camera; Jungle Ruins meets a frame-time target set after the baseline; visual comparison (chosen threshold against threshold 0, foliage coverage, popping) approved by Adrian; benchmark and architecture docs updated.

## Dependencies

Strictly sequential: T20.1 → T20.2 → … → T20.7. T20.1 is the only point where the plan can change direction. T11 (RT shadows) starts after T20; its BLAS use discrete levels of the same DAG in their own acceleration structures.

## Open decisions

1. Gate thresholds in T20.1.
2. Where T20.1 lives: builder module + on-demand diagnostic in the existing geometry report (recommended).
3. Indexed path after T20.6: fallback for GPUs without mesh shaders, or debug reference only.
4. Jungle Ruins frame-time target, set from the baseline.

## T20.1 design

Status: approved with decisions (2026-12-17, table below); Step 1 is complete (4.1, one camera); Step 2 is detailed in 4.2. Design only; nothing implemented. Claims were checked against the code; anything not checked is marked **(hypothesis)**. The figures from the Claude project (~89 M candidate meshlets, ~25,800 trees, ~3,440 meshlets and ~102k triangles per tree, 0.7–1.7 M selected clusters) are estimates that nothing in the repo confirms; they are replaced by the geometry report and the simulation below. Arithmetic check only: 102k / 3,440 ≈ 29.7 triangles per meshlet, and 89 M / 3,440 ≈ 25.9k trees, so the estimates agree with each other.

#### Decisions (Adrian, 2026-12-17)

| # | Decision | Effect on this design |
|---|---|---|
| D1 | `JungleRuins_Fixed.cscene` is the canonical Jungle scene, provided it is the latest corrected version | Sidecar is `JungleRuins_Fixed.benchmark.yaml`. Check: it is the newer file (modified 2026-12-16 18:47 vs 16:47 for `JungleRuins.cscene`) and differs from it in header camera and entity IDs; whether its content is otherwise corrected is not checkable from the files. Both are untracked; the canonical one must be committed before baselines are quoted |
| D2 | Keep the 5 Bistro cameras | No reduction |
| D3 | Keep meshoptimizer 1.3, add the include path for `clusterlod.h`; do not modify the vendored sources or upgrade | Option (a) of 2.1; no copy of the header |
| D4 | 35 % reduction per level and 2x total geometry memory are experimental targets, not hard constraints | Gate rows become reported targets; the simulation reports, the verdict is a joint review |
| D5 | Report memory separately: vertices, indices, cluster vertex references, local triangles, cluster metadata, DAG, BVH | New memory table in 2.6; the memory gate is not revised until it is measured |
| D6 | Border dilation off initially; preserve shared vertex data across LOD levels | Removed from the default sweep (2.5); only revisited if results show extra vertex data is necessary |
| D7 | Use 128v/124t as the primary CPU candidate and retain 64v/124t for comparison | Isolate simplification settings at 128v. GPU adoption remains open pending raster measurements. |
| D8 | Benchmark counters wide enough not to overflow; diagnostics report the actual rendering path, not the requested one | Step 2 requirements in 1.2 and section 4 |
| D9 | Foliage stays an experimental question; no alternative foliage representation before triangle simplification limits are measured | Risk 1 and section 3 |
| D10 | Step 1 approved. Five Jungle cameras (J1-J5), vertical FOV 45, near 0.1, far 10000 provided it covers the relevant scene extent | Q12 resolved. Extent check added to 4.1: entity translations in the scene span about -3486..4012 on X and -2988..4012 on Y (local values, 1,556 entities, USD-instanced content not counted; **hypothesis** that this approximates world extent), so 10000 covers a camera near the centre but is not guaranteed from a corner |
| D11 | Reference resolution 2560x1440 | Not stored in the sidecar; see D12 |
| D12 | The CPU LOD simulation and the GPU benchmarks use exactly the same camera parameters | One source of truth: the sidecar (position, yaw, pitch, FOV, near, far) read by both, and one resolution constant (2560x1440) shared by both (the panel default `m_Resolution` today). The simulation must derive its projection from the same fields the way `FlyingCamera` does (vertical FOV, aspect = width / height) and must not carry its own camera values. Enforced in step 6 and printed in the report header so a mismatch is visible |
| D13 | Keep `JungleRuins.cscene` until `JungleRuins_Fixed.cscene` is validated and committed; remove it afterwards | Q18 resolved |
| D14 | Jungle baseline uses **one** reference camera for now; more cameras after the new architecture works | J2-J5 move to "future coverage" (1.1). Step 1 closed with one camera. Consequence: the Jungle side of every gate is a single view, so margins and counts are one data point, not a worst case over cameras (stated in each report) |
| D15 | Jungle acceptance from that camera: the complete scene is rendered, no geometry lost to overflow, acceptable frame rate | Acceptance criteria in 2.7. "Acceptable frame rate" has no number yet (Q19) |

### 1. Baseline

#### 1.1 Reference cameras

| Scene | State today | Proposal |
|---|---|---|
| Bistro | `Bistro.benchmark.yaml` already has 5 cameras (FOV 45, near 0.1, far 1000); the T9 benchmark uses them | Keep all 5 (D2). From the saved positions (verified): cameras 1-3 are at eye height (y 1.4-3.6, street level), cameras 4-5 are elevated (y 16-19) |
| Jungle Ruins | `JungleRuins_Fixed.benchmark.yaml` exists with **one** camera (verified: `Camera 1`, position (68.86, 607.14, -739.78), yaw -32.35, pitch -33.12, FOV 45, near 0.1, far 10000). Untracked, like the scene | D14: this is the Jungle baseline camera. It is an elevated, downward-looking view (y = 607, pitch -33°); whether it sees most of the forest is not checked (**hypothesis**). Rename it in the YAML if you want a descriptive CSV `camera` value (optional) |

Future coverage (not authored, D14). The original five-camera plan, kept as the target once the new architecture works; framing is Adrian's call and the names say what each must stress:

| Camera | Purpose |
|---|---|
| J1 Near | Forest floor, trees at 5–30 m: highest-detail demand, LOD level 0 dominates |
| J2 Mid | Sightline across the forest, ~50–150 m: the "mid distance level" of the foliage-area gate |
| J3 Horizon | Longest sightline with the most frustum candidates: worst case for the single-command margin |
| J4 Shadow-heavy | Sun low or behind the camera so cascades cover the most casters |
| J5 Overview (optional) | Elevated, whole forest in view: upper bound on selected clusters |

Storage and reuse (verified: `BenchmarkPanel::GetSidecarPath` replaces the scene extension with `.benchmark.yaml`; fields Name, Position, Yaw, Pitch, FOV, Near, Far):

- Same sidecar format, one file per scene, committed next to the `.cscene` (all existing sidecars are tracked; verified with `git ls-files`). The name derives from the scene file, so the canonical scene (D1) fixes it: `JungleRuins_Fixed.benchmark.yaml`.
- Both consumers read the same data: the `--benchmark` CSV capture (already does) and the cut simulation. The simulation lives in the engine library and cannot see the editor's `BenchmarkCamera`. Proposal: a small `ReferenceCamera` struct in the engine; `BenchmarkPanel` fills it when it loads or saves cameras and hands it to the renderer (`SetReferenceCameras`, same pattern as `SetActiveSceneRenderer`). No YAML parser moves. **This moves from step 1 to step 6**, where its first consumer appears (no infrastructure without a consumer); step 1 is data only.
- Resolution fixed at 2560x1440 (the panel default, `m_Resolution`). The research estimate assumes a 60° vertical FOV; Bistro cameras use 45°. FOV is vertical because `EditorCamera` uses `glm::perspective(radians(fov), aspect, ...)` (verified); `FlyingCamera` is **hypothesis** (same). Jungle cameras use whatever FOV they are saved with; the simulation reads it from the file, never assumes one.

#### 1.2 Metrics and where each comes from

| Metric | Existing source | Gap |
|---|---|---|
| Candidate clusters per view and bucket | Worst case: `MeshletCapacityDiagnostics::BucketDrawSlots`. Measured main view: CPU "frustum candidate slots" in the geometry report, per group | No GPU-measured candidate count; no per-bucket or per-cascade count in the CSV |
| Visible clusters per view and bucket | `m_CullStatsCache` regions (meshlet draws, frustum/cone/HZB culled, requested visible = region 12, retest = 13); per-bucket requested/admitted/dropped in `UI_VisibilityDemand` | CSV has only frustum/cone culled summed over buckets; no HZB-occluded, no requested/admitted per bucket |
| Rasterized triangles | `submitted_triangles` per pass in the CSV (`GetSubmittedGeometry`) | 32-bit counters may wrap in Jungle (the UI already warns, `HybridDeferredSceneRenderer.cpp:3573`). D8: step 2 first locates where the wrap can happen (GPU counter, CPU accumulation, or CSV field; **hypothesis**: the per-frame GPU value is `uint32` while `PassAccumulator` sums in `double`), then widens that stage to 64 bits and adds a CPU estimate to cross-check. A wrapped value must never reach the CSV silently |
| Geometry memory | CSV: `geometry_pool_vertex/index/meshlet_used/capacity_bytes` | Vertex-reference and local-triangle tables are separate pool stats (T10) and are not in the CSV |
| Visibility memory | CSV: `visibility_buffer_bytes` (render target, 14.7 MB at 1440p); `SceneVisibility::GetAllocationStats().GetPayloadBytes()` (culling outputs) | Payload bytes are not in the CSV. T20.6 says "visibility buffer memory below the baseline": **which one is meant (Q15)** |
| GPU time per pass | CSV per-pass rows (RenderGraph timings) | None |
| Overflow flags | `m_CullStatsCache[9*stride+i]` (bit 0 retest, bit 1 visible), shown as "INCOMPLETE FRAME" in the UI | Not in the CSV, so a benchmark run cannot prove "zero overflow" |
| Effective raster path | `m_MeshletDrawCapacitySupported` (false = instance fallback) | CSV `granularity` reads the checkbox, not the effective path. T7 already hit this exact bug (labels from UI state while the shader did something else). In Jungle today the fallback may be active, so the baseline could silently measure the wrong path. D8: every path/mode column in the CSV must come from the state the frame actually used (instance fallback vs meshlet, indexed vs mesh shader, HZB and cone effective, retest executed), with the requested value in a separate column only if it differs |

Proposed instrumentation commit (small, CSV `schema_version` 8): effective path flag, overflow flags per sampled frame, per-bucket requested/admitted for the main view, SceneVisibility payload bytes, local-data pool bytes, HZB-occluded count. Per-cascade counts and a GPU-measured candidate count are **not** needed for the gate; skip unless the baseline shows they are.

#### 1.3 Runtime validation checklist (T19 items still pending; for Adrian to run)

T19 closed with these unvalidated (its Result moves them here). Run in this order; each line is pass/fail, no benchmark numbers needed.

| # | Item (T19 section) | Check |
|---|---|---|
| 1 | Pool fitting, scene pool preflight | Popup shows, unchanged capacity continues, resize rebuilds, saved-scene open and USD drag/drop work, first frame registers on Bistro and Jungle |
| 2 | Registration/removal, raster buckets, triangle statistics | Add/remove meshes and instance batches: all four buckets correct in indexed and mesh-shader modes; triangle total matches before/after removal, material and transform edits, scene reload |
| 3 | `GPUInstanceData` 128 B + shared geometry table | Both raster paths including the no-meshlet fallback; material overrides; filtered submeshes; frame-slot rebuilds; non-uniform and negative scale; shadow maps. Check SPIR-V offsets/strides (header 16, instance 128, geometry 28) |
| 4 | Vertex format | **Doc drift:** the T19 text says 56 to 40 B (FP16), but the code has `static_assert(sizeof(GPUMeshVertex) == 32)` (`GeometryPool.h:23`) and `hybrid-renderer.md` describes octahedral SNORM16 at 32 B. Validate the 32 B format: depth/masked silhouettes, GBuffer normals, normal maps, mirrored UVs, indexed and mesh paths, Forward, Path Tracer, BLAS stride |
| 5 | Main-view-only retest, bounded outputs, retest reservation | Bistro HZB on/off including shadows and forced retest, both raster paths; deliberately small visible/retest budgets give the incomplete-frame warning and no invalid writes; retest capacity not divisible by 1024; validation layers clean |
| 6 | Budget distribution and diagnostics | Small scene, Bistro and Jungle with the same budget: planned ranges vs per-bucket demand; no-overflow invariant on Bistro |
| 7 | Single-command mesh-task submission | Bistro and Jungle: one command per view/bucket/phase; device dispatch limit respected. Note the `maxMeshWorkGroupTotalCount` value printed at startup (needed for the gate) |
| 8 | Local-space cone culling | Cone on/off at a fixed camera; non-uniform scale; shadow views against the indexed/mesh reference |
| 9 | Geometry report and meshlet utilization audit | Fresh Jungle report copied: top groups, meshlet fill, near-limit counts, 64v vs 128v comparison for the top 5. Compare the CPU candidate estimate with the delayed GPU stats at a stable camera. This feeds 2.5 |
| 10 | Capacity diagnostics | Capture the three warning lines from Jungle |
| 11 | Scene persistence regression (optional) | `--scene-roundtrip save` then `verify` on Jungle (commands in `scene-persistence.md`) |

### 2. Offline cluster LOD validation (CPU only, renderer untouched)

#### 2.1 meshoptimizer and clusterlod (verified)

| Question | Finding |
|---|---|
| Vendored version | Submodule `Cerberus/vendor/meshoptimizer` (fork `adrianrodriguesm/meshoptimizer`), `MESHOPTIMIZER_VERSION 1030` (1.3), HEAD `8f3c4ae` |
| Is `clusterlod.h` available | Yes, as `demo/clusterlod.h`, **not** under `src/`. Premake builds only `src/**` and the include dir is `.../meshoptimizer/src`, so it is not on any include path today |
| Does it need a newer meshoptimizer | No. Everything it calls exists in the vendored `meshoptimizer.h`: `buildMeshletsFlex/Spatial`, `partitionClusters`, `simplifyWithAttributes` with `ErrorClamped`, `PreserveFolds`, `Permissive`, `Vertex_Protect`, `computeClusterBounds`, `computeSphereBounds`, `generatePositionRemap`, `optimizeMeshletLevel` |
| How to use it | Header-only: exactly one TU defines `CLUSTERLOD_IMPLEMENTATION` and includes it after `meshoptimizer.h`. Needs `<vector>`/`<algorithm>` (C++17 is fine; the engine is C++20) |
| What upgrading would mean | **Not needed; do not bump during T20.1.** Current level-0 generation calls `meshopt_buildMeshlets` + `optimizeMeshlet` + `computeMeshletBounds` (`MeshletBuilder.cpp`). A bump may change meshlet output (**hypothesis**, heuristics are not guaranteed stable across versions), which would shift the baseline cluster counts, and any `.usdmesh` cache would still hold the old output. If a bump happens later: re-run the geometry report first, and T20.3 must include the meshoptimizer version in the cache hash |
| Real change for T20.2 | clusterlod's level 0 uses `buildMeshletsFlex` (min/max triangles, `split_factor`), not the greedy `buildMeshlets` the engine uses. Replacing generation (T20.2) therefore changes cluster counts and fill even at level 0. T20.1 measures the current generator for the baseline and the Flex generator for the simulation, and reports both |

Getting the header in (D3): add `Cerberus/vendor/meshoptimizer/demo` as an include directory, scoped to the single implementation TU (`ClusterLodImplementation.cpp`) in Premake, so no other TU can see `demo/`. The vendored files stay untouched and the submodule pin versions the header. Fallback if the fork reorganizes `demo/` (risk 8): copy the header with its MIT notice then, not now. The builder is ours: clusterlod is the cluster generator, the simulation and validator are ours.

#### 2.2 Where the code lives (first version of the T20.2 builder)

```text
Cerberus/src/Asset/ClusterHierarchy/
  ClusterHierarchyData.h       CPU result: clusters, groups, levels (T20.2 output shape)
  ClusterHierarchyBuilder.h/.cpp   BuildClusterHierarchy(vertices, triangles, settings) -> ClusterHierarchy
  ClusterLodImplementation.cpp the single CLUSTERLOD_IMPLEMENTATION TU
  ClusterLodSelection.h/.cpp   projected-error function + SelectClusterCut (the CPU twin of the T20.5 shader test)
  ClusterLodValidation.h/.cpp  on-demand cut simulation + gate report (diagnostic only)
```

- `ClusterHierarchy` stores per cluster: group id, `refined` group id, triangle and vertex counts, bounds sphere, normal cone, and local data in the existing format (vertex references + 3 x uint8 local triangles + offsets, the same shape as `MeshletLocalRange`), so T20.2 and T20.4 reuse it as the cluster format. Cones are computed per cluster with `meshopt_computeMeshletBounds` because `clodBounds` has only a sphere and error.
- The diagnostic hooks into the existing report: a second button and an "include cluster LOD" option next to "Inspect geometry and materials" that appends a section to the same window, so "Copy report" keeps working. `RenderScene` gains a thin entry point that reuses the report's instance iteration (factor the gather into a helper) and delegates to the free functions above. No per-frame work, no GPU work, no resident asset is modified.
- Runtime cost: building DAGs for dozens of prototypes (Bistro: thousands of meshes) will block the UI if run inline. Run on one worker thread with progress and cancel from the first commit that builds more than one prototype (Q14). Build time per prototype is unknown (**hypothesis**: seconds for a 100k-triangle tree).

#### 2.3 Inputs

- **Geometry:** per `(MeshSource, submesh)` prototype from the already-loaded CPU `MeshSource` (vertices, local indices). The report already restricts itself to loaded assets (`IsDataLoaded`); prototypes that are not loaded are counted and skipped, never loaded. Clusters never cross submeshes, as with meshlets today.
- **Attributes for simplification:** position from `MeshVertex`; a scratch array `{normal.xyz, uv}` (5 floats) with weights, and `attribute_protect_mask` on the two UV floats so UV seams are protected (as in meshoptimizer's own `nanite.cpp`). `MeshVertex` is 14 floats with tangent and binormal in between, so a scratch copy is needed for contiguous attributes.
- **Instances:** `MeshInstanceProxy::WorldTransform` per registered submesh instance, grouped by `(source, submesh, material)` as the report does. The raster bucket comes from the material (`GetRasterBucketIndex(masked, twoSided)`, same rule as `BuildDrawStream`). The DAG depends only on `(source, submesh)`; material only decides bucket and cone eligibility.
- **Processing order:** heaviest prototypes first (ranking already in the report: Jungle tree groups), then all remaining prototypes.
- **Cameras:** the reference cameras (1.1). The frustum comes from the existing `BuildCullView(viewProjection, cameraPosition)` so the simulation and the GPU use the same planes.

#### 2.4 Algorithm

1. **DAG per prototype:** `clodBuild` with the variant's `clodConfig`; the callback appends groups and clusters, records `refined`, and assigns the group id returned to later clusters. Levels come from `clodGroup::depth`. Terminal groups have error `FLT_MAX`.
2. **Cut per (camera, instance):** object-space bounds are mapped with the instance matrix `M`; `s` is the largest axis scale of its upper 3x3 (the same convention as `WorldBoundingSphere` in `RenderScene`, verified), which can only over-estimate error under non-uniform scale, i.e. pick finer LOD (safe).

```text
cotHalfFovY = 1 / tan(fovY / 2)            (= |P[1][1]|)
centerWorld = M * center_obj ;  radiusWorld = radius_obj * s ;  errorWorld = error_obj * s
distance    = max( |centerWorld - cameraPosition| - radiusWorld , zNear )
errorPx(bounds) = errorWorld * cotHalfFovY * screenHeightPx / ( 2 * distance )
over(bounds)    = errorPx(bounds) > thresholdPx
```

   Cluster `c` in group `g` (`g` = the group `c` is an input to) is **selected** iff
   `over(groups[g].simplified)` AND (`c.refined == -1` OR NOT `over(groups[c.refined].simplified)`).
   This is the rule documented in `clodGroup`, and every cluster of a group decides identically, which is what makes the cut crack-free with locked borders. Selected clusters then go through the cluster frustum test (bounds sphere vs the view planes) and the cone test (same formula as `IsMeshletBackfaceCulled`; skipped for two-sided buckets and for instances flagged `DisableConeCulling`, the existing 1.02² non-uniform rule). **No HZB**, matching the T20.5 acceptance (HZB is off there). Perspective only; the orthographic form for shadow cascades (texel error) belongs to T20.6, so the baseline gate is main view.
3. **Thresholds:** report 0.5, 1 and 2 px. A sanity row at τ → 0⁺ must select ≈ all level-0 clusters (differences only from zero-error collapses).
4. **Cost:** a flat scan over groups per in-frustum instance, e.g. 25.8k trees x groups per tree x 5 cameras, is tens of millions of evaluations (**hypothesis**: seconds, trivially parallel). No BVH is needed in T20.1; `clodBuildHierarchy` is only called to report node counts and bytes (hierarchy memory for the gate).
5. **Cheap invariants** (the T20.2 validator starts here): parent error ≥ child error; cut coverage (no selected cluster whose refining group also contributes a selected cluster); cluster size limits; determinism (build twice, compare a hash of the cluster output).

#### 2.5 Variants

| Variant | Cluster limits | Why |
|---|---|---|
| Reference | 64 vertices / 124 triangles (`min_triangles` 41) | Current renderer limits. Available separately in the cluster size comparison. |
| Primary candidate | 128 vertices / 124 triangles (`min_triangles` 41) | Use for the simplification experiment. Evaluate selected clusters, memory and downstream GPU cost before changing the renderer. |

Both sizes stay at 124 triangles, so the 32-bit visibility ID is unchanged (25-bit slot, 7-bit triangle; `VisibilityMeshletSlotLimit = 1u << 25`). Adopting 128v later touches `MaxMeshletVertices`, `GeometryPool` sizing, the mesh-shader arrays (`MAX_MESHLET_VERTICES`) and `UsdStageInspector` estimates; T20.1 changes none of them.

The prototype simplification experiment runs A (permissive with sloppy fallback), B (permissive without fallback) and C (regular without fallback) on the same input at 128v/124t. Permissive fallback and border dilation stay off. Compare effective triangles and retained area together, including early terminal groups. A vs B isolates enabling sloppy fallback, B vs C isolates permissive simplification. The callback does not report which groups used fallback.

Simplification parameters that matter (each is a measured knob, not a guess):

| Parameter | Effect | Sweep |
|---|---|---|
| `simplify_permissive` | Collapses across attribute discontinuities except protected ones; the main lever for foliage and UV seams | on (default), off + fallback |
| `simplify_fallback_sloppy` (+ `error_factor_sloppy` 2) | Rescues stuck groups at a visible quality cost; counts as "stuck rescued" | on (default), off |
| `simplify_threshold` | Group counts as stuck above this ratio; default 0.85 is looser than the 35 % gate (0.65) | 0.85, 0.65 |
| `simplify_ratio` | Per-level target; 0.5 default | 0.5, 0.6 |
| `partition_size` | Clusters per group (default 16); drives level count and border length | 8, 16 |
| `cluster_spatial` / `cluster_fill_weight` | Flex vs spatial clusterization; fill and BVH quality | off (default), on 0.5 |
| `simplify_dilate_borders` | Compensates area loss on open borders, intended for foliage. **It mutates positions in place**, so simplified clusters would carry their own positions | **off, not swept** (D6). Revisited only if measurements show shared vertex data is insufficient (risk 5) |
| `simplify_error_edge_limit`, `simplify_error_clamped` | Cap error by edge length to drop sub-pixel triangles | default, edge limit on |

#### 2.6 Outputs and mapping to the gate

Reported in the existing text window, plus one CSV-style block at the end for `docs/benchmarks/cluster-lod-validation.md`.

| Output | Form | Gate criterion |
|---|---|---|
| Per prototype (top N, then totals): triangles and clusters at level 0, level count, triangles per level, reduction per level, stuck and rescued groups, build ms, area retention per level, node count and bytes | Table per variant | ≥ 35 % per level; no stalled level |
| Per camera x bucket x threshold: in-frustum instances, current-generator candidates (existing meshlet counts), DAG level-0 candidates, **selected clusters**, selected triangles | Table | Single-command margin; compared with the T20.5 prediction (±20 %) later |
| Margin | `capacity / max over cameras of selected clusters per bucket`, with `capacity = min(device mesh-task total group limit, bucket slice of the visible budget)`. Also the per-view total against the 4,194,304 default budget and the 2^25 slot limit | ≥ 2x in every reference view. The per-bucket device limit is the hard part; the budget part is informational because T20.6 resizes budgets |
| Foliage area loss | `1 - area(selected triangles) / area(level 0)` for masked-bucket prototypes, per level and at the level the J2 camera mostly selects | ≤ 10 % at the mid-distance level. Geometric area is a proxy; alpha coverage is verified visually in T20.5/T20.7 (Q17) |
| Memory | Reported as seven separate rows (D5), all levels vs level 0 only, per variant, per prototype (top N) and totals: **vertices** (shared buffer; 32 B each, unchanged because dilation is off), **indices** (the existing triangle index buffer, unchanged), **cluster vertex references** (`uint32` each), **local triangles** (3 B each), **cluster metadata** (bounds, cone, group and refined ids, ranges), **DAG** (groups: simplified bounds, error, cluster range), **BVH** (`clodBuildHierarchy` nodes). Plus a total and a ratio to level 0 for the cluster-local rows (references + local triangles + metadata) and one for everything added. Sizes use the stated per-element byte counts of the CPU structures; the GPU layout is decided in T20.4 | Target ≈ 2x, experimental (D4); not a pass/fail until the numbers are read |
| Cluster size | Max triangles and vertices observed; assertion ≤ 128 triangles | Compatible with the visibility ID |

**The memory gate and the reduction gate are in tension.** With a per-level ratio r, the total over all levels is 1/(1 − r) times level 0: exactly 2.0x at r = 0.5 in the limit, plus the terminal tail and stuck leftovers, and up to 2.86x at the gate's own r = 0.65. A strict ≤ 2x can only pass with r ≤ 0.5 and no leftovers. Per D4 both numbers stay experimental targets (≥ 35 % per level, about 2x memory) and the simulation reports both with the seven-way memory breakdown; the memory gate is revised only after that footprint is read, not before.

#### 2.7 Acceptance criteria (revised by D14 and D15)

Two layers; neither lowers a gate, the Jungle side is just a single view for now.

| Layer | Criterion | How it is measured |
|---|---|---|
| T20.1 gate | DAG builds for the heaviest prototypes; per-level reduction and stall check; cluster size ≤ 128 triangles; memory in the seven categories (D5); cut simulation margins | 2.6. Margins are computed for the 5 Bistro cameras plus the one Jungle camera. The Jungle number is **one view, not a worst case over cameras**; reports must say so. Targets stay experimental (D4); the verdict is a joint review |
| New system, Jungle camera at 2560x1440 (D15) | The complete scene is rendered | Effective path is the cluster path, not the instance fallback (`raster_path` column, 4.2) |
| | No geometry lost to overflow | `overflow_flags` = 0 and dropped = 0 in every sampled frame, requested = accepted per bucket (4.2) |
| | Acceptable frame rate | `FrameTotal` mean and p95 under a target set from the step-3 baseline (Q19) |
| | Image correct | Visual comparison against the current renderer's output; not numeric |

The current renderer's Jungle frame time is measured under overflow (geometry dropped, per your description; **to be measured** in step 3). It therefore understates the cost of the full scene: the baseline must always be reported next to its dropped counts, and a frame time with non-zero overflow is never compared to a complete-frame time as if they were equal work.

### 3. Constraints respected

- One cluster generator: the T20.1 builder is DAG level 0 for T20.2; the current `BuildMeshletsForSubmesh` and `MeshProcessing` keep running unchanged and nothing is replaced yet. The simulation never writes into `MeshSource`, `GeometryPool` or a cache file.
- The raster BVH stays independent of RT BLAS/TLAS: T20.1 only counts node bytes; no acceleration-structure code is touched.
- No streaming, no software raster, no format or shader change, no `NativeMeshFile` change (T20.3).
- Vendored meshoptimizer is read-only and stays at 1.3 (D3). Border dilation stays off, so all levels index the shared vertex data (D6).
- No alternative foliage representation (cards, impostors, alpha-aware simplification) until triangle-based simplification limits are measured (D9).
- Source rules: no builds, runs or benchmarks by Claude; all runtime steps are Adrian's.

### 4. Steps (one small reviewable commit each; plan → diff → Adrian tests → next)

| # | Commit | Validation (Adrian) |
|---|---|---|
| 1 | **Complete (reduced scope, D14).** Jungle reference camera: data only, `JungleRuins_Fixed.benchmark.yaml` with one camera (4.1). `ReferenceCamera` / `SetReferenceCameras` move to step 6 | Done: sidecar parses as intended, `Bistro.benchmark.yaml` untouched (verified from `git status`). Not reported: far-extent check, panel "Go to" check; commit of the scene and sidecar (both still untracked) |
| 2 | CSV `schema_version` 8 in four small sub-steps (4.2): effective path, overflow and demand per bucket, memory and budget header lines, counter-semantics and width. Shader change only if you opt in | See 4.2 per sub-step |
| 3 | **Adrian runs** checklist 1.3, then captures the baseline (Bistro 5 cameras, Jungle cameras), writing `docs/benchmarks/t20-baseline.md`. No code | Checklist all pass (or failures logged and fixed first); Jungle overflow state recorded, expected |
| 4 | Wire clusterlod: scoped `demo/` include path (D3), `ClusterLodImplementation.cpp`, Premake regeneration | Debug and Release build; zero functional change |
| 5 | `ClusterHierarchyData` + `BuildClusterHierarchy` for one prototype, invariants and determinism hash, per-level stats printed to the log for one Bistro mesh and one Jungle tree | Invariants pass; stats plausible; build time noted; Debug asserts quiet |
| 6 | `ReferenceCamera` + `SetReferenceCameras` (first consumer), cut simulation + instance gather + button, worker thread, thresholds, margin and area/memory outputs, node counts | τ → 0⁺ sanity; cut coverage invariant; Bistro level-0 candidate triangles match the existing report's totals; UI stays responsive |
| 7 | **Adrian runs** the variant sweep (A/B, parameter table) on Bistro, then Jungle heaviest prototypes, then the full scene; results into `docs/benchmarks/cluster-lod-validation.md`; gate verdict. No code | Gate table filled; if it fails, the plan is revisited before T20.2 |

Steps 1–3 (baseline) and 4–6 (validation code) are independent and can interleave; step 7 needs both. Each step appends to the Progress section with what changed and what validation is pending.

#### 4.1 Step 1 in detail: Jungle reference cameras (complete; scope reduced to one camera by D14)

Everything below was written for five cameras; with one camera, procedure steps 3-5 apply once and J2-J5 are skipped. Closing state: sidecar verified from the file; far-extent visual check and the commit of `JungleRuins_Fixed.cscene` + sidecar remain on Adrian's side and are listed again in step 3.

**Problem.** The baseline and the cut simulation need repeatable Jungle views; only Bistro has them. The T20 Jungle numbers cannot be compared across steps without fixed cameras.

**Why data only.** The existing panel already saves, loads and runs cameras from a sidecar, and the `--benchmark` CLI uses it. A `ReferenceCamera` type and `SetReferenceCameras` would have no consumer until the step-6 simulation, so they are built there, shaped by what that consumer needs.

**Affected files.** No source files, shaders or Premake. One new tracked file: `Cerberus-Editor/Resources/Scenes/JungleRuins_Fixed.benchmark.yaml`. `Bistro.benchmark.yaml` must stay untouched. `docs/tasks/T20-hierarchical-geometry.md` Progress gets the step's entry in the same diff.

**How the existing machinery works (verified, `Cerberus-Editor/src/Panels/BenchmarkPanel.cpp` unless noted).**

| Behavior | Consequence for step 1 |
|---|---|
| `GetSidecarPath` (line 180) takes the open scene's asset path and replaces the extension with `.benchmark.yaml` | The sidecar only gets the right name if the scene was opened as `JungleRuins_Fixed.cscene` |
| `LoadCameras` (194) runs from `SetSceneContext` (266) and reads `Name`, `Position`, `Yaw`, `Pitch`, `FOV`, `Near`, `Far` with defaults | The file is plain YAML; a hand-edited file works |
| "Save current camera as benchmark camera" (933) appends a camera called `Camera N` from the live camera and calls `SaveCameras` at once | No rename UI. Names are fixed by editing the YAML |
| `SaveCameras` (236) rewrites the whole file from the in-memory list | A hand edit made while the editor has the scene open is lost on the next Save or Delete click |
| The live camera is built with FOV 45, near 0.1, far 1000 at startup (`EditorLayer.cpp:143`). The editor menu bar has **Camera > Near Clip / Far Clip** (`EditorLayer.cpp:1604`, `SetClipPlanes`, far up to 1,000,000), not persisted, so it resets every launch; there is no FOV control | Set Far Clip to 10000 in that menu **before** saving cameras; the saved Far then comes from the live camera and no YAML edit is needed. FOV stays 45 |
| "Go to" (914) restores position, yaw and pitch only (`SetPose`) | The editor view after "Go to" uses the live FOV and far, not the saved ones. With the live far at 10000 (menu) and FOV fixed at 45, the editor view equals the saved camera, except for the viewport aspect (the run uses 2560x1440) |
| `ApplyCurrentCamera` (376) builds the run camera from the saved FOV, near and far | A benchmark run uses the saved values, so far edited in the YAML applies to runs but not to the editor preview |
| Far clip also bounds frustum culling (`FlyingCamera.h` comment, line 22) | A far value smaller than the farthest tree silently shrinks the baseline |

**Cameras to author.** Names and intent as in 1.1; all FOV 45 (vertical, same as Bistro and comparable between scenes). Pick poses by measurement where the geometry report offers one:

| Camera | How to choose the pose |
|---|---|
| J1 Near | Forest-floor eye height, nearest trunks and foliage dominating the view; accept it when most visible instances are the closest of their tree |
| J2 Mid | A sightline where the bulk of the visible forest is far enough to be mid-distance; the foliage-area gate is read from here |
| J3 Horizon | Among two or three candidate poses, keep the one with the most "frustum candidate slots" in the geometry report (main view). The report counts them on the CPU, so this needs no GPU timing |
| J4 Shadow-heavy | Low sun or behind the camera so the cascades cover the most casters; judged by eye or by the shadow-view counts if the stats show them (**hypothesis**) |
| J5 Overview (optional) | Elevated, whole forest in view; decide at authoring time whether it is worth a fifth camera (4 or 5 are both accepted) |

**Procedure (Adrian).**

1. Open the scene as `JungleRuins_Fixed.cscene` (the `--scene` option exists in `EditorApplication.cpp`; the accepted path form is not checked). Confirm the log or window shows it is the Hybrid scene (`Renderer: Hybrid` in the file, verified).
2. Set the renderer to the configuration you want recorded for the baseline and leave it for the whole authoring session (settings are pinned and written down in step 3, not here).
3. Menu bar **Camera > Far Clip = 10000** (Near Clip stays 0.1), before flying anywhere: the geometry report, the editor view and every saved camera then use the same far. Fly to each pose, click "Save current camera as benchmark camera". Do not delete or re-save afterwards unless intended.
4. Close the editor (or reload the scene without saving cameras) and edit the YAML: set `Name` to `J1 Near`, `J2 Mid`, and so on; check that `Far: 10000` and `FOV: 45` are in every entry.
5. Reopen the scene: the panel must list the cameras by name; check "Go to" for each.
6. Commit `JungleRuins_Fixed.cscene` (untracked today) together with the sidecar so the baseline is tied to a fixed scene. Which of the two Jungle scenes to keep is yours to decide.

**Far clip (decision for you).** Bistro's 1000 stays. For Jungle the scene extent is not known (**hypothesis**: hundreds of units, since the scene's saved editor camera sits near (213, 474, -808)). Proposal: `Far: 10000` for all Jungle cameras, the `FlyingCamera` header default, so far-plane culling never hides geometry from the baseline. If you prefer something tighter, J3 must still exceed the distance to the farthest instance.

**Pitfalls.**

- Yaw values may be unwrapped (Bistro has 763.49); harmless, the pose is the same.
- Do not edit the YAML while the scene is open in the editor (see `SaveCameras` above).
- Changing the scene after the cameras are fixed (moving or deleting instances) invalidates the framing and every baseline number; re-author the cameras instead.
- A camera whose view is mostly sky or a single wall will pass every check and produce a useless baseline; look at each one in the editor.
- `--benchmark` runs each camera in three Hybrid submodes with warm-up plus sample frames (default 120 + 300); five cameras are fine, but that is the cost to expect in step 3.

**Validation (Adrian).** (1) The panel lists 4-5 named cameras; "Go to" reproduces each framing. (2) `git status` shows only the new sidecar and the scene file you chose to commit; `Bistro.benchmark.yaml` is not modified. (3) No benchmark run is required here; the first run happens in step 3.

**Review checklist for the diff (mine, after you finish).** Five or four entries; unique, descriptive names; FOV 45, Near 0.1, Far as decided; finite and distinct positions; no cameras inside geometry or looking at the sky (judged from your screenshots or description, since I cannot see the scene); no other file changed.

**Optional, not proposed now.** A rename field and a "Go to applies FOV/near/far" option in the panel would remove the YAML edit and the editor/run mismatch. Both are editor changes unrelated to this gate; leave them unless you want them as a separate small change.

#### 4.2 Step 2 in detail: benchmark CSV schema 8 (four sub-steps, each reviewed before the next)

**Problem.** The Jungle baseline has to show whether geometry was lost and which path actually ran, and today the CSV cannot. Verified causes:

| # | Finding | Evidence |
|---|---|---|
| F1 | `granularity`, `cone_culling` and `shading` come from UI toggles, and only in the Compact submode. `Shading` is `UsesDeferredShading()` | `BenchmarkPanel.cpp:599-609`, `:422` |
| F2 | The effective decisions live elsewhere: meshlet path = `meshletRangeBufferAddress != 0` (`m_MeshletDrawCapacitySupported` evaluated per frame), mesh-shader args need `SupportsMeshShaders()`, deferred shading also needs `m_MeshletDrawCapacitySupported`, HZB = `m_UseHZBOcclusion && initialHZBHistoryValid` | `HybridDeferredSceneRenderer.cpp:1715, 1772-1788, 3059, 2028` |
| F3 | Overflow flags, per-bucket requested/accepted/dropped, candidates and HZB-occluded counts exist (UI only). The CSV keeps only frustum/cone culled and discards `occludedByHZB` | `:3125-3210`, `BenchmarkPanel.cpp:605-607` |
| F4 | Stats buffer: 14 `uint32` regions per (view x bucket): 0 visible instances, 1 visible instance triangles, 2 accepted meshlet draws, 3 frustum, 4 cone, 5 HZB-occluded, 6 deferred, 7 dropped after retest, 8/10 candidates low/high (64-bit), 9 overflow flags (bit 0 retest, bit 1 visible), 11 queued retest, 12 requested visible, 13 requested retest | `SceneVisibility.cpp:183`; reads at `:1429-1430, 1474-1531, 3158-3173`; writes in `InstanceCull.comp`, `InstanceCullOcclusionRetest.comp`, `MeshletCull.comp` |
| F5 | **`submitted_triangles` is not the rasterized triangle count in the meshlet path.** It is region 1, written only by `InstanceCull.comp:100` as the whole `IndexCount / 3` of each instance that passes instance culling. No meshlet shader writes it. It is an upper bound that ignores meshlet frustum/cone/HZB culling and overflow | `GetSubmittedGeometry` `:1421-1435`; shader grep of `Culling/*.comp` |
| F6 | Counter widths: `RendererFrameStatistics`, `RGPassTiming` and the pass fields are `uint32_t`. The pass value is a modular difference (`after - before`), so it cannot wrap unless one pass's total reaches 2^32. One view's visible-instance triangles are bounded by the scene total, so a wrap is possible **only if `total_triangle_count` >= 2^32** (the same condition the UI warns on). The panel sums in `double`. Candidates are already 64-bit; accepted-meshlet counts are bounded by the visible budget (default 4,194,304) | `CommandList.h:15-24`, `RenderGraph.cpp:938-945`, `:3571` |
| F7 | `GeometryPool::Stats` already has vertex-reference and local-triangle bytes, and `SceneVisibility::AllocationStats::GetPayloadBytes()` exists; neither reaches the CSV | `GeometryPool.h:125-126`, `SceneVisibility.h:181` |
| F8 | Stats are one delayed frame (frame-in-flight readback), read once at the end of each camera/submode window, while timings are means. An overflow in one sampled frame would be missed | `BenchmarkPanel.cpp:577-609` |

**Architecture.** The renderer exposes plain snapshots of what actually happened; `BenchmarkPanel` samples them every frame, accumulates (OR, peak, min) and writes them. The CSV never re-derives a decision from a toggle. Snapshot structs are data, no new objects. The UI overflow panel reads the same snapshot so the UI and the CSV cannot disagree.

**Schema 8 rules.** Column names `granularity`, `cone_culling`, `shading` keep their position and change meaning to *effective*; new columns are appended at the end; `# schema_8_changes` documents both. Header lines are appended; none are removed, so existing tools keep parsing (the consumers have not been checked, see validation).

##### 2.1 Effective configuration

- Hybrid stores the selected configuration per frame slot. `GetCompletedRenderConfiguration()` exposes the previous use of that slot. `RasterPath::Invalid` skips unavailable samples.
- Schema 8 keeps the first 24 columns in order. Hybrid culling, compaction, granularity, cone culling and geometry shading come from the first valid sample in each camera/submode window. Shading can be `None` if neither geometry shading path registered.
- Append `raster_path` (Instance, MeshletIndexed, MeshletMeshShader), `hzb_occlusion` (initial test with valid history), `requested_path_honored` and `path_changed_during_sampling`. Cone and HZB are empty for instances. Other renderers leave the four new fields empty.
- Off and ZeroInstance request Instance. Compact uses the requested path captured at run start. Any raster mismatch clears the honored flag for that window. Any effective setting change marks the window mixed and sets the run header flag. Mixed windows omit both meshlet rejection counts and should be excluded from comparisons.
- Adrian validates Debug on Bistro across submodes, indexed and mesh shader paths, HZB and cone toggles, an intentional instance run and a fallback. Check slot alignment after warm-up and reset between windows.

##### 2.2 Visibility demand and overflow

- **Files and functions.** `HybridDeferredSceneRenderer.h/.cpp`: new `struct VisibilityDemandSnapshot` (valid flag, overflow flags, per-bucket 64-bit candidates, requested and accepted for P1 and P2, capacity, retest requested/queued, frustum/cone/HZB culled) and `GetVisibilityDemandSnapshot() const`, built from `m_CullStatsCache`, `m_RetestCullStatsCache`, `m_CompletedMeshletCapacityDiagnostics` with the logic now in `UI_VisibilityDemand` (`:3125`). `UI_VisibilityDemand` is changed to read the snapshot (same text and numbers). `BenchmarkPanel.cpp::EndFrame` accumulates per sampled frame; `FlushCurrentCameraStats` writes.
- **Columns (appended).** `overflow_flags` (OR over samples; bit 0 retest, bit 1 visible), `meshlets_requested_peak`, `meshlets_accepted_min`, `meshlets_dropped_peak` (totals over buckets, 64-bit), `meshlets_dropped_peak_b0..b3`, `frustum_candidates_peak`, `meshlets_culled_by_hzb`. Existing `meshlets_culled_by_frustum/_cone` keep their meaning (last completed sample) and are documented as such. Columns are repeated on every row of a camera/submode, as the existing meshlet columns are.
- **Meaning.** "Complete frame" = `overflow_flags` 0 and `meshlets_dropped_peak` 0 in the sampled window. Dropped = requested - accepted, the same definition as the UI. Values are empty when the snapshot is invalid (instance fallback).
- **Pitfalls.** The snapshot is a delayed frame; the first frames after a camera or submode change are warm-up and are excluded because sampling starts after warm-up (existing). Peak and OR use all sampled frames so one bad frame is not hidden (F8). Keep UI behavior identical: this is a refactor of one function, so it is its own review.
- **Validation (Adrian).** (1) Bistro default budgets: `overflow_flags` 0, dropped 0 in Compact meshlet runs. (2) Lower the visible budget in the UI until "INCOMPLETE FRAME" appears, then run: CSV `overflow_flags` and `meshlets_dropped_peak` non-zero and consistent with the UI's per-bucket "accepted / requested". (3) UI panel text before and after the refactor is identical for the same camera.

##### 2.3 Memory and budget header lines

- **Files.** `BenchmarkPanel.cpp::WriteCSV` header block; small accessors on `HybridDeferredSceneRenderer` (`GetVisibilityMemoryStats()` returning payload bytes and the planned budgets from `m_CompletedMeshletCapacityDiagnostics` / `m_CompletedVisibilityAllocations`), the device limit via the existing `properties.maxMeshWorkGroupTotalCount` (`Device.cpp:491`, `:1639`).
- **Lines added.** `geometry_pool_meshlet_vertex_reference_used_bytes` / `_capacity_bytes`, `geometry_pool_meshlet_local_triangle_used_bytes` / `_capacity_bytes` (from `GeometryPool::Stats`, F7), `visibility_payload_bytes`, `planned_visible_slots`, `planned_retest_work_items`, `planned_bucket_slots_b0..b3`, `max_mesh_work_group_total_count`. Together with the existing vertex, index and meshlet-bounds lines this gives the per-category memory that D5 asks for on the current format.
- **Pitfalls.** Header values are read at run end (as the existing memory lines are); they describe the scene state at that time. Hybrid only; other renderers write nothing for these lines.
- **Validation.** Meshlet metadata uses 52 bytes per meshlet (bounds and both range tables). Vertex references and local triangles are separate allocations. Check used bytes against each capacity and the sum of bucket slots against planned visible slots. Payload covers one completed frame slot across views. Omit payload and plan fields when completed meshlet diagnostics are unavailable.

##### 2.4 Counter semantics and width (D8)

- **Evidence first (Adrian, no code).** Read `total_triangle_count` from the header of the last Jungle CSV, or the UI line "Visible instance triangles (main view): x / total" with GPU culling on. This decides the options below (F6).
- **Always done, no behavior change.** `BenchmarkPanel.cpp` header: `triangle_counters_wrap_possible: true|false` (`total_triangle_count >= 2^32`), and rewrite the `# submitted_semantics` line to state F5: under Hybrid GPU culling `submitted_triangles` is the sum of whole-instance triangles of instances passing instance culling, an upper bound of rasterized triangles, not meshlet-accepted. The column keeps its name.

| Option | What | Cost | When |
|---|---|---|---|
| A | Flag + documentation only | None | Total triangles < 2^32 |
| B | Widen the CPU chain to `uint64_t`: `RendererFrameStatistics`, `RGPassTiming`, `RenderGraph` pass fields and the panel; `RecordSubmittedGeometry` sums 64-bit | Touches RHI command list and RenderGraph structs, no shader | Total triangles >= 2^32 |
| C | New 64-bit GPU counter of triangles of accepted meshlets: `MeshletCull.comp` accumulation, two more regions (14, 15), `CountRegionCount` in `SceneVisibility.cpp:183`, readback and shader layout | Shader and buffer-layout change; one extra atomic per accepted meshlet or per subgroup (cost unmeasured) | Only if you want true rasterized triangles |

Recommendation: A now; B only if the evidence says so; C not in Step 2. The acceptance and the T20.5 prediction (±20 %) compare cluster counts, and accepted meshlet draws (region 2) are already counted, bounded by the visible budget, and cannot wrap, so C is not needed for them. Decision in Q20.

- **Validation (Adrian).** Header shows the flag and the corrected semantics line; no numeric change in any column versus the previous sub-step.

**Order and gates.** 2.1 -> 2.2 -> 2.3 -> 2.4. Each is a separate diff and a separate commit; each ends with its Progress entry and Adrian's go-ahead. `schema_version: 8` and `# schema_8_changes` are written in 2.1 and extended by later sub-steps.

**Compatibility check (Adrian, before 2.1).** Tell me which tools read the CSV (Power BI, scripts, `tools/`); I have not searched for consumers. Appending columns and header lines is safe for positional readers only if none index by header count.

**Running cost warning.** A Hybrid run sweeps three submodes with warm-up plus sample frames each (defaults 120 + 300). If the current renderer is very slow in Jungle, lower warm-up and sample frames in the panel for these validation runs (both are editable fields); use the full values for the baseline in step 3.

### 5. Risks

1. **Foliage may stall the DAG (an experimental question, D9).** Disconnected quads share no edges, so edge-collapse simplification may stall or lean on the sloppy fallback (error x2); this is a hypothesis until measured. The ≥ 35 % target and no-stall check are at risk for the masked bucket, which may also dominate cluster counts. The sweep measures it. No foliage-specific representation is designed or built before the measurement; if the numbers show a limit, that goes to Adrian as a plan change at the gate.
2. **Level 0 changes.** Flex clusterization differs from the current greedy generator. After T20.2 the existing paths see different cluster counts and fill, so their numbers must be re-baselined then, not compared against this baseline.
3. **128v adoption has downstream cost** (mesh-shader arrays and limits, pool sizing, estimates). Only decided after the data.
4. **Estimate uncertainty and counters.** The 0.7–1.7 M range depends on forest extent; 32-bit triangle counters may wrap in Jungle's baseline.
5. **Dilation breaks the shared-vertex assumption.** It is off (D6). If results show area loss that only `simplify_dilate_borders` fixes, simplified clusters would need their own positions, so levels above 0 could no longer index the shared vertex buffer, conflicting with "reuse the compacted geometry format" (T20.2/T20.4). That would be decided at the gate with measured memory in hand.
6. **Area proxy** (geometric area) is not alpha coverage; a pass here does not prove foliage looks right.
7. **Build time and peak memory** for many prototypes are unknown; measure in step 5 before step 6 assumes it is cheap.
8. **Submodule path:** if the fork reorganizes `demo/`, the scoped include (D3) breaks; the fallback is to copy the header with its licence then.

### 6. Questions

Resolved by the decisions table: former questions 1 (D1), 2 (D2), 3 (D4/D5), 4 (D3), 10 (D6), 11 (D7). Question 5 is answered by moving the camera plumbing to step 6 (confirm below).

Still open (Q20 and Q21 block sub-step 2.4 and 2.1 respectively):

12. ~~Jungle `Far` clip~~ resolved by D10.
13. Camera plumbing in step 6: engine-side `ReferenceCamera` + `SetReferenceCameras` filled by `BenchmarkPanel` (proposed), or an engine-side YAML loader? Decide before step 6.
14. Worker thread from the first multi-prototype commit (proposed) or inline with a prototype cap first? Decide before step 5.
15. "Visibility buffer memory" in T20.6 and the baseline: the 14.7 MB render target, the SceneVisibility payload buffers, or both (proposed: both, reported separately)?
16. Gate capacity: use the `maxMeshWorkGroupTotalCount` printed at startup for the 3080 (hard per-bucket limit), with the default 4,194,304 visible budget as informational. Agreed?
17. Foliage area: geometric proxy now and alpha coverage judged visually in T20.5/T20.7, or alpha-aware CPU sampling (needs CPU access to textures, not checked)?
18. ~~Which Jungle scene file stays~~ resolved by D13.
19. "Acceptable frame rate" for the Jungle camera: a number (for example a ms target at 2560x1440), or set it from the step-3 baseline? Needed before T20.5, not before step 3.
20. Counter width (4.2 / 2.4): option A (flag and documentation), with B only if `total_triangle_count` >= 2^32, and C (true accepted-meshlet triangles) out of Step 2. Agreed? Please send the Jungle `total_triangle_count`.
21. CSV consumers: which tools or scripts read the benchmark CSV (needed before 2.1)?

## Progress

- **T20.1 step 1 (Jungle reference camera): complete, 2026-12-17, scope reduced to one camera (D14).** Data only, no source change. `JungleRuins_Fixed.benchmark.yaml` holds one camera: FOV 45, near 0.1, far 10000 (file contents verified). `Bistro.benchmark.yaml` unchanged (verified from `git status`). Not confirmed: far-extent visual check from this camera, panel "Go to" check. Not done: committing `JungleRuins_Fixed.cscene` and the sidecar (both untracked); the camera is still named `Camera 1`. The other four cameras are future coverage.
- **T20.1 step 2.1 implemented (2026-12-18).** Schema 8 exports per-window effective configuration and requested settings in the header. Both Jungle scenes and the camera sidecar were included in bb7e6a9. Static review only. Debug build, runtime sample alignment and CSV validation pending. Power Query still expects legacy headers. Visibility demand and overflow remain in step 2.2.

- **T20.1 step 2.1 reviewed (2026-12-18).** Adrian's Bistro captures with mesh shaders and indexed rendering show the expected effective paths and matching pass sets across the sweep. Fallback and mixed windows remain untested.
- **T20.1 step 2.2, snapshot extraction (2026-12-18).** Hybrid exposes completed visibility demand to the existing UI. Counts describe the main view and overflow flags cover all views and both phases. Debug build and UI parity checks pending, including forced overflow. CSV aggregation follows review.

- **T20.1 step 2.2.2 (2026-12-18).** BenchmarkPanel accumulates one completed snapshot per sampled meshlet frame, resets per camera/submode and copies window statistics into pending rows. Missing readbacks leave timing samples intact and invalidate coverage. The existing frustum and cone columns use the last snapshot for stable, fully covered meshlet windows. New CSV columns follow separately. Pending Debug build and manual checks for transient overflow, missing readbacks and reset between windows.

- **T20.1 step 2.2.3 (2026-12-18).** Adrian confirmed the 2.2.2 build. Schema 8 now appends ten visibility fields to each row. Stable meshlet windows require full readback coverage. Empty fields cannot establish zero overflow. Flags include all views, while counts cover the main view. Pending build and Bistro CSV checks with normal and reduced budgets, including bucket peaks and empty instance fields.

- **T20.1 step 2.3 (2026-12-18).** Added Hybrid pool usage, capacities, device mesh workgroup limit and completed visibility budgets to the CSV header. Release x64 built successfully. The editor responded and exited normally on the default scene. The log repeated the existing Assimp material errors. Adrian will validate the CSV together with 2.2.3. No benchmark was run.

- **T20.1 step 2.4 (2026-12-18).** Implemented option A. The CSV compares the 64-bit scene triangle total against UINT32_MAX and explains whole-instance counts and repeated submissions across passes. Release x64 built and the editor responded and exited normally on the default scene. The same Assimp material errors remain. Combined CSV validation pending. No Jungle capture was available to decide on widening. If the flag is true, audit the 32-bit InstanceCull producer as well as CPU sums before relying on triangle counts.

- **T20.1 step 5.5.1.** Added the on-demand CPU prototype report for 64v/124t and 128v/124t. Each variant builds and validates the hierarchy, checks repeatability, and reports per-level statistics, BVH8 nodes and estimated payload by category. Build time includes topology and geometry validation.

- **T20.1 step 5.5.2.** Adrian confirmed Debug and Release builds for 5.5.1. The Hybrid geometry report now lists distinct loaded source/submesh pairs from the top 25 rows. The editor copies one selected submesh before launching the CPU comparison. A single worker owns its input, and the UI collects the result for display, logging and clipboard export. Closing the window keeps the job alive. Renderer teardown may wait for completion. Pending Debug and Release builds, manual inspection of a Bistro mesh and a Jungle tree, repeat hashes, copy/reopen and renderer switching checks.

- **T20.1 prototype validation follow-up.** The Bistro building (submesh 805) passed at 64v. The 128v building and both variants of the opaque flowers (458) failed cluster sphere validation. The log identified the failing clusters but did not measure the discrepancy. Rounding during the float sphere fit is a hypothesis. The CPU builder now expands positive culling radii as needed using double-precision distances from the stored center, reports the largest adjustment and validates containment without a tolerance. Group LOD bounds are unchanged. Pending Debug and Release builds and reruns on 805, 458 and masked leaves (1564). Jungle Ruins remains unverified.

- **T20.1 prototype simplification experiment.** Added a separate 128v/124t A/B/C comparison to the Hybrid diagnostics and kept the 64v vs 128v comparison available. The worker runs variants sequentially and reports each configuration and determinism check. Adrian's Bistro masked cypress report (submesh 1568) showed matching hashes for A, B and the earlier 128v reference. C did not improve early-level area retention. Jungle Ruins remains unverified.

- **T20.1 step 5 review.** The CPU builder defaults to 128v/124t with permissive simplification and sloppy fallback (A). The size comparison overrides only the vertex limit for the 64v reference. Documented hierarchy and worker ownership invariants and removed local exception handlers from job launch and result collection. Pending Debug and Release builds and a repeat of both comparisons on the same Bistro cypress to verify unchanged hashes.

## Result
