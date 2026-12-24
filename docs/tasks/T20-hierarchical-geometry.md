# T20 — Hierarchical geometry and continuous cluster LOD

**T20.4 complete · T20.5 in design.** All hierarchy levels are resident. Raster culling still uses the level-zero prefix.

## Spec

### Goal

Render Jungle Ruins correctly and with reasonable performance by replacing the flat meshlet expansion with a per-prototype cluster hierarchy: clusters, a simplification DAG and a BVH used for culling and continuous LOD selection on the GPU. Reference approaches: Nanite, meshoptimizer `clusterlod`.

### Constraints

- Validate the hierarchy on the CPU per prototype. Use GPU traversal and diagnostics to evaluate whole scenes. No CPU camera sweep or duplicate scene-wide selection implementation.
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
| T19 data layouts (128 B `GPUInstanceData`, 32 B packed vertices, shared geometry table) | Reuse | T20.4 |
| Per-prototype instancing | One shared hierarchy per prototype with one root per DAG level | T20.4 |
| Instance culling | Frustum first, two-phase HZB later | T20.5–T20.6 |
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

### T20.1 — Baseline tooling and prototype validation (closed at revised scope)

The CPU diagnostic builds a DAG for a selected submesh, validates topology, geometry and repeatability, and reports reduction, geometric area and memory estimates. Adrian confirmed Debug and Release builds and matching hashes on the Bistro comparison. Use 128v/124t A (permissive with sloppy fallback) as the primary builder configuration. Retain the 64v/124t comparison.

The existing Jungle renderer could not provide a usable complete-scene baseline. Record outstanding baseline checks separately. Jungle coverage, capacity, foliage quality and frame time remain unverified. The former full-scene CPU simulation and prediction gate are retired.

### T20.2 — Production builder and BVH8 (complete)

Reuse `BuildClusterHierarchy` once per prototype. The DAG expresses replacement relationships. A spatial BVH8 for each DAG level accelerates the search for groups. Tree depth and simplification level are independent. Instances share this data.

| Step | Change | Review and validation |
|---|---|---|
| 2.1 | In `ClusterHierarchy.h`, add a CPU node using `ClusterLODBounds`, signed group index and contiguous child range. Store nodes and root count in `ClusterHierarchy`. | Defaults represent an empty forest. Existing reports, hashes and rendering stay unchanged. |
| 2.2 | Reuse the conversion in `ComputeBvhNodeCount` in the builder. Preserve group order, require dense levels from zero and set root count to max level + 1. Call `clodBuildHierarchyBound` and `clodBuildHierarchy` with width 8. Retain only emitted nodes. | Check counts and index conversions before narrowing. Roots occupy the first root-count entries in level order. Compare against the previous diagnostic counts. |
| 2.3 | Validate the forest, extend the deterministic hash and report actual stored node bytes. Remove duplicate full-forest construction from statistics. Keep the level-0-only memory comparison. | Check one-group levels, multiple levels and partial final child blocks. Rebuild twice and compare new hashes. |
| 2.4 | Integrate the validated builder into mesh processing as the single generator. Feed level 0 to the existing paths. | First reconcile the 128v candidate with the current 64v CPU and shader limits, pool sizing and cache compatibility. Review that change separately. Verify all prototype builds, shared borders and level-0 image parity on both raster paths where the baseline is complete. |

**Node invariants.** A leaf references one group of its root's level and has no children. An internal node has group index −1 and 1–8 consecutive children at absolute indices in the prototype's node array. A root may itself be a leaf. Validate ranges, acyclicity, unique reachability, one leaf per group, conservative sphere containment and parent error ≥ child error. Preserve terminal group errors. Check geometric culling bounds separately from simplification bounds before using them to reject geometry.

**Ownership.** The builder converts temporary `clodNode` data to engine-owned CPU records. No meshoptimizer types in public headers. Serialization and GPU packing are separate steps. The raster forest is independent of BLAS/TLAS.

### T20.3 — Hierarchy serialization (complete)

Goal: extend `NativeMeshFile` so the processed geometry and its hierarchy load without rebuilding. Format version, source and build-parameter hashes, atomic writes, page-grouped data so future streaming does not need a format change.

Acceptance: Jungle Ruins loads from cache with no rebuild; bit-exact round trip; source, parameter or version changes invalidate the cache; corrupt or truncated files are rejected and rebuilt; load time measured against a rebuild.

#### Native cache design

The native file may be the only copy of a prototype available at runtime. Keep independently verifiable base geometry and derived hierarchy sections in the same `.usdmesh`. Preserve asset paths, handles, material slots in `.meta` and instance transforms in `.cinstances`. This step targets native files. An automatic cache for raw FBX imports would require a separate policy.

| CMSH v2 section | Proposed contents |
|---|---|
| Header and directory | Magic, format version, file length, fixed-width counts, 64-bit byte offsets and sizes, integrity checks covering the header and directory. Specify byte order and field encodings explicitly. |
| Base geometry | Shared vertices, full-detail triangle indices, submesh ranges, names, transforms, material indices and slot count. Protect the base independently of the hierarchy. |
| Build identity | Hash the geometry consumed by the builder before level-zero reordering. Track builder revision, meshoptimizer version and all effective build settings separately from data checksums. Compare input identity on import or reimport. Offline loading cannot detect edits to an unavailable USD stage. |
| Hierarchy pages | One directory entry per submesh, including empty entries. Store clusters, groups, nodes, root count, vertex references and local triangle bytes. Page ranges describe contiguous array spans with prototype-relative indices. Preserve the first `RootCount` nodes in level order. Load all pages eagerly. |

Store the hierarchy once per prototype. Preserve signed sentinels, float bits and array order. Never serialize vector internals, compiler padding or GPU handles. Derive the flat level-zero meshlet tables from the hierarchy through the existing extraction logic. Validate stored indices against level zero before extraction can overwrite them. Retaining full-detail indices costs disk space but permits a rebuild if the derived section is unusable.

| Step | Reviewable change | Validation |
|---|---|---|
| 3.1 | Define v1/v2 dispatch and the v2 disk contract in `NativeMeshFile`. Keep writing v1 until the reader is ready. | Load an existing v1 asset. Reject unknown versions, overflowing ranges and truncated directories before allocating arrays. |
| 3.2 | Share checked level-zero extraction and hierarchy validation between fresh builds and native loads. | Compare all five flat meshlet arrays, index order and submesh offsets on empty, single and multi-submesh cases. |
| 3.3 | Add the v2 reader and writer, build identity and independent checksums. Validate into temporary CPU data before publication. | Compare every persisted field and `ComputeClusterHierarchyHash` per submesh across a round trip. A valid hit must call neither the simplifier nor the BVH builder. |
| 3.4 | Integrate v1 migration, stale-data repair and safe replacement with the asset serializer. Enable v2 writes after compatibility checks. | Change one setting, damage a page, truncate the file and simulate a failed replacement. Preserve the previous file and handles on failure. |
| 3.5 | Verify cold migration and warm reload with the editor. | Check a small USD scene first, then Jungle Ruins. Log hits, migrations, rebuilds and failures separately. Verify zero warm rebuilds, level-zero parity and load time against rebuilding. |

**Migration.** Validate v1 geometry, discard its derived meshlet tables and build once using its stored triangle order. This order may differ from the original import. Use the migrated result as the round-trip reference. Publish v2 only after a strict reload and same-directory replacement. Rebuild stale or damaged hierarchies from verified base geometry. Refuse an unreadable header, unknown format or newer hierarchy schema. A damaged base requires a trusted source.

**Combined validation.** Close the editor, build Debug and Release, then run `py -3 tools/validate-native-mesh.py --jungle --scene` from the repository root. The default checks use temporary files in both configurations. `--jungle` verifies copies of the local Jungle Ruins native files in Release without rasterizing the scene. `--scene` uses the real editor registry and leaves a uniquely named CacheProbe scene, generated assets and fingerprint for inspection. Check for `PASS native mesh cache`. Full-scene visual checks and comparative loading measurements are separate.

Use `--release-only` to skip Debug and the cross-build byte comparison. The script checks selected binaries for native probe support before launching either editor.

### T20.4 — GeometryPool integration

Goal: make all cluster levels and the hierarchy GPU-resident, shared per prototype, without changing how frames are rendered.

Each submesh descriptor (`GPUClusterHierarchy`, 32 bytes) gives pool-wide element offsets and counts for its clusters, groups and nodes. The first `RootCount` nodes are per-level roots. Within a prototype, `GPUClusterLink` (8 bytes), `GPUClusterGroup` (32 bytes) and `GPUClusterBVHNode` (32 bytes) use relative indices. Preserve signed -1 sentinels. The descriptor has 16-byte C++ alignment and a 32-byte array stride in both C++ and std430.

During preparation, descriptor offsets are relative to the temporary mesh source arrays. Add allocation bases once during GPU upload. Each submesh's level-zero clusters form a prefix of its own cluster range. The flat proxy must use the descriptor's cluster offset and level-zero count because earlier submeshes now include simplified clusters. Preserve original index ranges for raster and BLAS, append simplified indices and keep each `FirstIndex` relative to the original submesh base. Compact geometry offsets are relative to the source allocation.

Measure resident bytes for the seven categories against level 0 and review the experimental 2× target. Verify unchanged level-0 output relative to T20.2.

### T20.5 — Hierarchical culling and continuous LOD on the GPU

Traverse the per-level roots on the GPU with HZB disabled initially. Apply the projected-error rule in §2.4 and existing visibility tests. Emit the shared `VisibleMeshlet` list for indexed and mesh-shader rasterization. Keep the flat path for comparison.

- Provide forced level 0, LOD and cluster coloring, projected-error heatmap, BVH bounds and frozen selection for inspection. Keep diagnostic work opt-in.
- Count visited nodes, selected clusters and triangles, queue overflows and requested, accepted and dropped work by bucket. Compare demand before clamping with actual device and buffer limits. Check readback coverage and counter width.
- Validate forced level 0 against T20.4 on Bistro. Inspect transitions, cracks and foliage at 0.5, 1 and 2 px. Require zero overflow with LOD enabled in the reference views and report the 2× command headroom target. If selection is suspect, compare cluster IDs against an exhaustive GPU scan on a small prototype with identical culling settings.

### T20.6 — Visibility and HZB adaptation

Goal: two-phase HZB on nodes and clusters, shadow views with their own LOD threshold, budgets from measured demand; remove the flat expansion and the unused indexed writes; decide the fallback and indexed path from measurements.

Acceptance: identical image with HZB on and off; zero overflow with HZB and shadows; visibility buffer memory below the baseline; each removed mechanism justified by a measurement.

### T20.7 — Validation in Bistro and Jungle Ruins

Goal: close T20 with numbers and visual comparisons.

Compare Bistro against the baseline for each camera. Validate Jungle at its single saved view against an agreed frame-time target, complete geometry, zero overflow and visual approval. Record foliage coverage, transitions and per-bucket margins. Update benchmarks and architecture documentation.

## Dependencies

T20.1 → T20.2 → T20.3 → T20.4 → T20.5 → T20.6 → T20.7. T11 follows T20 with separate RT acceleration structures.

## Open decisions

1. Confirm production vertex limits before connecting level 0 to rasterization.
2. Review measured capacity and memory, indexed fallback policy and Jungle frame-time target before final acceptance.

## T20.1 design

This section records the diagnostic phase and its original baseline. T20.2 subsequently replaced the standalone meshlet builder with level-zero extraction from the production hierarchy.

Historical design and prototype evidence. The revised roadmap above supersedes the original scene-wide CPU gate. Earlier Jungle workload estimates remain unverified.

#### Decisions (Adrian, 2026-12-17)

| # | Decision | Effect on this design |
|---|---|---|
| D1 | `JungleRuins_Fixed.cscene` is the canonical Jungle scene, provided it is the latest corrected version | Sidecar is `JungleRuins_Fixed.benchmark.yaml`. Check: it is the newer file (modified 2026-12-16 18:47 vs 16:47 for `JungleRuins.cscene`) and differs from it in header camera and entity IDs; whether its content is otherwise corrected is not checkable from the files. |
| D2 | Keep the 5 Bistro cameras | No reduction |
| D3 | Keep meshoptimizer 1.3, add the include path for `clusterlod.h`; do not modify the vendored sources or upgrade | Option (a) of 2.1; no copy of the header |
| D4 | 35 % reduction per level and 2x total geometry memory are experimental targets, not hard constraints | Review prototype estimates and resident GPU memory separately |
| D5 | Report memory separately: vertices, indices, cluster vertex references, local triangles, cluster metadata, DAG, BVH | New memory table in 2.6; the memory gate is not revised until it is measured |
| D6 | Border dilation off initially; preserve shared vertex data across LOD levels | Removed from the default sweep (2.5); only revisited if results show extra vertex data is necessary |
| D7 | Use 128v/124t as the primary CPU candidate and retain 64v/124t for comparison | Isolate simplification settings at 128v. GPU adoption remains open pending raster measurements. |
| D8 | Benchmark counters wide enough not to overflow; diagnostics report the actual rendering path, not the requested one | Step 2 requirements in 1.2 and section 4 |
| D9 | Foliage stays an experimental question; no alternative foliage representation before triangle simplification limits are measured | Risk 1 and section 3 |
| D10 | Step 1 approved. Five Jungle cameras (J1-J5), vertical FOV 45, near 0.1, far 10000 provided it covers the relevant scene extent | Q12 resolved. Extent check added to 4.1: entity translations in the scene span about -3486..4012 on X and -2988..4012 on Y (local values, 1,556 entities, USD-instanced content not counted; **hypothesis** that this approximates world extent), so 10000 covers a camera near the centre but is not guaranteed from a corner |
| D11 | Reference resolution 2560x1440 | Not stored in the sidecar; see D12 |
| D12 | Reuse the benchmark camera and actual viewport for GPU selection | The active view supplies projection and position. No additional camera loader or editor-to-engine camera list. |
| D13 | Keep `JungleRuins.cscene` until `JungleRuins_Fixed.cscene` is validated and committed; remove it afterwards | Q18 resolved |
| D14 | Jungle baseline uses **one** reference camera for now; more cameras after the new architecture works | J2-J5 move to "future coverage" (1.1). Step 1 closed with one camera. Consequence: the Jungle side of every gate is a single view, so margins and counts are one data point, not a worst case over cameras (stated in each report) |
| D15 | Jungle acceptance from that camera: the complete scene is rendered, no geometry lost to overflow, acceptable frame rate | Acceptance criteria in 2.7. "Acceptable frame rate" has no number yet (Q19) |
| D16 | Close T20.1 after CPU prototype validation and proceed to BVH8 | Replace the scene-wide CPU cut and ±20% prediction comparison with GPU diagnostics and measured demand in T20.5–T20.7. |

### 1. Baseline

#### 1.1 Reference cameras

| Scene | State today | Proposal |
|---|---|---|
| Bistro | `Bistro.benchmark.yaml` already has 5 cameras (FOV 45, near 0.1, far 1000); the T9 benchmark uses them | Keep all 5 (D2). From the saved positions (verified): cameras 1-3 are at eye height (y 1.4-3.6, street level), cameras 4-5 are elevated (y 16-19) |
| Jungle Ruins | `JungleRuins_Fixed.benchmark.yaml` exists with **one** camera (verified: `Camera 1`, position (68.86, 607.14, -739.78), yaw -32.35, pitch -33.12, FOV 45, near 0.1, far 10000). | D14: this is the Jungle baseline camera. It is an elevated, downward-looking view (y = 607, pitch -33°); whether it sees most of the forest is not checked (**hypothesis**). Rename it in the YAML if you want a descriptive CSV `camera` value (optional) |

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
- Use the existing benchmark sidecars and `FlyingCamera` at 2560×1440. Verify the actual viewport and projection during GPU capture. The editor's live pose alone does not establish projection parity.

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
| Header | `<meshoptimizer/demo/clusterlod.h>` via the existing vendor include path |
| Does it need a newer meshoptimizer | No. Everything it calls exists in the vendored `meshoptimizer.h`: `buildMeshletsFlex/Spatial`, `partitionClusters`, `simplifyWithAttributes` with `ErrorClamped`, `PreserveFolds`, `Permissive`, `Vertex_Protect`, `computeClusterBounds`, `computeSphereBounds`, `generatePositionRemap`, `optimizeMeshletLevel` |
| How to use it | Header-only: exactly one TU defines `CLUSTERLOD_IMPLEMENTATION` and includes it after `meshoptimizer.h`. Needs `<vector>`/`<algorithm>` (C++17 is fine; the engine is C++20) |
| What upgrading would mean | **Not needed; do not bump during T20.1.** Current level-0 generation calls `meshopt_buildMeshlets` + `optimizeMeshlet` + `computeMeshletBounds` (`MeshletBuilder.cpp`). A bump may change meshlet output (**hypothesis**, heuristics are not guaranteed stable across versions), which would shift the baseline cluster counts, and any `.usdmesh` cache would still hold the old output. If a bump happens later: re-run the geometry report first, and T20.3 must include the meshoptimizer version in the cache hash |
| Level 0 | The default Flex generator can change cluster fill and count relative to `meshopt_buildMeshlets`. Recheck level-0 geometry and capacity before switching. |

#### 2.2 Where the code lives (first version of the T20.2 builder)

```text
Cerberus/src/Asset/ClusterHierarchy/
  ClusterHierarchy.h           CPU clusters, groups and compact geometry
  ClusterHierarchyBuilder.h/.cpp   BuildClusterHierarchy(vertices, triangles, settings) -> ClusterHierarchy
  ClusterLodImplementation.cpp the single CLUSTERLOD_IMPLEMENTATION TU
  ClusterLodValidation.h/.cpp  prototype statistics, hash and comparison report
```

- Each cluster stores its group and refined group IDs, triangle and vertex counts, bounding sphere, normal cone and a `ClusterLocalGeometryRange` into vertex references and local triangle bytes. Cones are computed per cluster with `meshopt_computeMeshletBounds` because `clodBounds` has only a sphere and error.
- Hybrid copies the selected prototype into an on-demand worker. T20.1 builds temporary BVH8 nodes for statistics and discards them. T20.2 retains the nodes.

#### 2.3 Inputs

- **Geometry:** per `(MeshSource, submesh)` prototype from the already-loaded CPU `MeshSource` (vertices, local indices). The report already restricts itself to loaded assets (`IsDataLoaded`); prototypes that are not loaded are counted and skipped, never loaded. Clusters never cross submeshes, as with meshlets today.
- **Attributes for simplification:** position from `MeshVertex`; a scratch array `{normal.xyz, uv}` (5 floats) with weights, and `attribute_protect_mask` on the two UV floats so UV seams are protected (as in meshoptimizer's own `nanite.cpp`). `MeshVertex` is 14 floats with tangent and binormal in between, so a scratch copy is needed for contiguous attributes.
- Instance transforms, materials, buckets and camera data enter at GPU traversal time.

#### 2.4 DAG construction and future GPU selection rule


1. **DAG per prototype:** `clodBuild` with the variant's `clodConfig`; the callback appends groups and clusters, records `refined`, and assigns the group id returned to later clusters. Levels come from `clodGroup::depth`. Terminal groups have error `FLT_MAX`.
2. **T20.5 GPU cut per instance.** Use a conservative scale bound `s` for the transform. Maximum axis length works for orthogonal axes. Validate or bound shear separately. Treat terminal groups as always over threshold before scaling.

```text
cotHalfFovY = 1 / tan(fovY / 2)            (= |P[1][1]|)
centerWorld = M * center_obj ;  radiusWorld = radius_obj * s ;  errorWorld = error_obj * s
distance    = max( |centerWorld - cameraPosition| - radiusWorld , zNear )
errorPx(bounds) = errorWorld * cotHalfFovY * screenHeightPx / ( 2 * distance )
over(bounds)    = errorPx(bounds) > thresholdPx
```

   Cluster `c` in group `g` (`g` = the group `c` is an input to) is **selected** iff
   `over(groups[g].simplified)` AND (`c.refined == -1` OR NOT `over(groups[c.refined].simplified)`).
   All clusters in a group share the first test. The second test depends on each cluster's finer group. BVH internal nodes use conservative bounds to skip subtrees. Leaves still apply the DAG rule. Use cluster bounds for frustum and eligible cone tests. Shadow projection and HZB follow in T20.6.
3. **GPU checks.** Compare 0.5, 1 and 2 px with explicit forced level 0. A zero threshold alone can still accept zero-error simplifications.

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
| `simplify_fallback_sloppy` | Retry when simplification misses the target. Actual fallback usage is unobserved. | on (default), off |
| `simplify_threshold` | Group counts as stuck above this ratio; default 0.85 is looser than the 35 % gate (0.65) | 0.85, 0.65 |
| `simplify_ratio` | Per-level target; 0.5 default | 0.5, 0.6 |
| `partition_size` | Clusters per group (default 16); drives level count and border length | 8, 16 |
| `cluster_spatial` / `cluster_fill_weight` | Flex vs spatial clusterization; fill and BVH quality | off (default), on 0.5 |
| `simplify_dilate_borders` | Compensates area loss on open borders, intended for foliage. **It mutates positions in place**, so simplified clusters would carry their own positions | **off, not swept** (D6). Revisited only if measurements show shared vertex data is insufficient (risk 5) |
| `simplify_error_edge_limit`, `simplify_error_clamped` | Cap error by edge length to drop sub-pixel triangles | default, edge limit on |

#### 2.6 Measurements by stage

| Stage | Output | Review |
|---|---|---|
| T20.1–2 | Prototype counts, reduction, early terminal groups, retained geometric area, node count, build time and repeatability | ≥35% triangle reduction per level is experimental. Check the hard 128-triangle ID limit. |
| T20.1–4 | Vertices, indices, cluster vertex references, local triangles, cluster metadata, DAG and BVH | Compare all levels with level 0. Distinguish CPU payload estimates from GPU allocations. The 2× total memory target is experimental. |
| T20.5–7 | GPU demand and triangles per view, threshold and bucket | Report command capacity divided by peak requested work in matching units. Check bucket budgets and the 25-bit slot limit separately. An overflowing queue invalidates downstream demand estimates. |
| T20.5–7 | Foliage coverage versus forced level 0 | Review the ≤10% mid-distance area-loss target when a suitable view exists. Geometric area alone cannot establish alpha coverage. |

At a fixed retained triangle fraction r, the geometric series approaches 1/(1 − r). For r = 0.65 this is about 2.86× the base triangle count. Shared vertices and metadata change the actual memory ratio.

#### 2.7 Scene acceptance

Use five Bistro cameras and one Jungle view at 2560×1440. The Jungle view is a single sample. Require verified cluster rendering, complete geometry, no cracks, valid counters and zero overflow or dropped work across all phases. Compare requested and accepted work per bucket. Review mean and p95 frame time against an agreed target. Never use an incomplete overflow frame as a complete-image reference.

### 3. Constraints respected

- One cluster generator: the T20.1 builder is DAG level 0 for T20.2; the current `BuildMeshletsForSubmesh` and `MeshProcessing` keep running unchanged and nothing is replaced yet. The prototype diagnostic never writes into `MeshSource`, `GeometryPool` or a cache file.
- The raster BVH stays independent of RT BLAS/TLAS: T20.1 only counts node bytes; no acceleration-structure code is touched.
- No streaming, no software raster, no format or shader change, no `NativeMeshFile` change (T20.3).
- Vendored meshoptimizer is read-only and stays at 1.3 (D3). Border dilation stays off, so all levels index the shared vertex data (D6).
- No alternative foliage representation (cards, impostors, alpha-aware simplification) until triangle-based simplification limits are measured (D9).
- Source rules: no builds, runs or benchmarks by Claude; all runtime steps are Adrian's.

### 4. Steps (one small reviewable commit each; plan → diff → Adrian tests → next)

| # | Commit | Validation (Adrian) |
|---|---|---|
| 1 | Reference cameras saved in sidecars | Five Bistro and one Jungle. Far-extent check outstanding. |
| 2 | CSV `schema_version` 8 in four small sub-steps (4.2): effective path, overflow and demand per bucket, memory and budget header lines, counter-semantics and width. Shader change only if you opt in | See 4.2 per sub-step |
| 3 | Baseline checklist | Partial Bistro evidence. No usable complete Jungle baseline. |
| 4 | Wire clusterlod through the existing include path | Debug and Release builds confirmed |
| 5 | CPU builder and editor prototype diagnostics | Bistro comparison and repeat hashes confirmed. Jungle pending. |
| 6–7 | Retired by D16 | Whole-scene selection and measurements move to T20.5–7. |

#### 4.1 Step 1 in detail: Jungle reference cameras (complete; scope reduced to one camera by D14)

Historical camera authoring procedure. The sidecar was committed with the scene. Only J1 is required. J2–J5 remain future coverage.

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
6. The scene and sidecar were committed together. Keep the older scene pending validation (D13).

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

Option A was implemented. Audit producer widths before relying on counts in large scenes. Accepted counts alone cannot establish demand under overflow.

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
7. **Build time and peak memory** across all prototypes remain to be measured during production integration.

### 6. Questions

D16 retires camera plumbing and multi-prototype CPU sweeps. The prototype worker is implemented. Remaining measurement questions follow.

15. "Visibility buffer memory" in T20.6 and the baseline: the 14.7 MB render target, the SceneVisibility payload buffers, or both (proposed: both, reported separately)?
16. Gate capacity: use the `maxMeshWorkGroupTotalCount` printed at startup for the 3080 (hard per-bucket limit), with the default 4,194,304 visible budget as informational. Agreed?
17. Foliage area: geometric proxy now and alpha coverage judged visually in T20.5/T20.7, or alpha-aware CPU sampling (needs CPU access to textures, not checked)?
18. ~~Which Jungle scene file stays~~ resolved by D13.
19. Agree a Jungle frame-time target before final acceptance. The old renderer has no usable complete-scene measurement.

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

- **T20.1 closed at revised scope.** Adrian confirmed the final Debug and Release builds and matching hashes. Full-scene CPU selection and the prediction gate were dropped by agreement. Jungle validation remains outstanding.

- **T20.2 started — design only.** Reviewed the existing temporary BVH8 construction and documented the per-level root layout, validation plan and GPU debugging strategy. Next is the CPU data model in `ClusterHierarchy.h`. No source changes yet.

- **T20.2.3.2 — BVH8 geometry validation.** Adrian confirmed Debug and Release builds through topology validation. The same traversal now checks finite bounds, nonnegative radii and errors, exact leaf/group correspondence, parent error monotonicity and strict sphere containment in double precision. Failures report the required radius and deficit without changing the hierarchy. These checks cover LOD bounds only. Pending Debug and Release builds and Bistro 64v/128v comparisons on submeshes 805, 458 and 1568. Hash and statistics integration remains in T20.2.3.3.

- **T20.2.3.2 — Conservative internal radii.** Adrian confirmed Debug and Release builds. Strict containment failed on Bistro cypress 1568 (parent 40, child 30) and flowers 458 (parent 0, child 22) across A/B/C. The builder now expands undersized internal spheres in child-first order, processing the reserved roots last. It measures from stored centers in double precision and rounds outward to float. Leaves, centers and LOD errors are unchanged. Strict validation still runs after construction. Pending Debug and Release rebuilds, repeat A/B/C on both prototypes and 64v/128v checks including building 805.

- **T20.2.3.2 reviewed.** Adrian confirmed Debug and Release builds. Bistro A/B/C reports at 128v passed topology, geometry and repeatability checks for building 805, cypress 1568 and flowers 458 after radius expansion. The previous hash excluded BVH nodes.

- **T20.2.3.3 — BVH8 hash and statistics.** The hierarchy hash now includes root and node counts and all node fields, including corrected radii. Statistics count the stored level-zero subtree and use the full node array for total CPU payload estimates. Only the determinism check rebuilds the hierarchy. Earlier hash values are obsolete. Pending Debug and Release builds and repeated 64v/128v comparisons on Bistro to check determinism, counts and memory.

- **T20.2.3.3 reviewed.** Adrian confirmed Debug and Release builds. Bistro cypress and flowers passed the 64v/128v and A/B/C comparisons. The 128v A hashes matched across both reports for each prototype.

- **T20.2.4.1 — Mesh shader output capacity.** Opaque and masked Hybrid PreDepth now declare up to 128 vertices, retaining 124 triangles and 32 invocations per workgroup. The production CPU generator still emits at most 64 vertices. The RTX 3080 reports support for 256 output vertices, 256 output primitives and 128 invocations. Pending shader compilation, Vulkan pipeline validation and Bistro comparison with indexed PreDepth. Actual clusters above 64 vertices require the later level-0 integration.

- **T20.2.4.1 reviewed.** Adrian confirmed visual parity in Bistro with mesh shaders on and off. Both cached mesh shader binaries declare 128 vertices, 124 primitives and 32 invocations. The session log showed no Vulkan validation errors. Rendering clusters above 64 vertices remains pending level-0 integration.

- **T20.2.4.2 — CPU hierarchy storage.** `ProcessedMeshGeometry` carries a vector of hierarchies. `MeshSource` takes ownership by move and exposes a const reference. When populated, entries correspond to submeshes by index. The current import and native cache paths leave the vector empty. No generator, cache format or GPU changes in this step. Pending Debug and Release builds and a Bistro load check.

- **T20.2.4.2 reviewed.** Adrian confirmed Debug and Release builds and successful Bistro loading.

- **T20.2.4.3 — Level-zero extraction.** Added a private helper in `MeshProcessing.cpp` for a hierarchy validated against the same submesh. It checks input ranges and destination capacity before writing, appends level-zero bounds and compact data in matching order and expands local triangles into the existing submesh index range. Meshlet offsets address the mesh source. First indices remain submesh-relative. This transition duplicates level-zero compact data on the CPU. Debug and Release builds pending. The helper is deliberately disconnected until T20.2.4.4. Then check nonzero offsets across multiple submeshes, triangle count and winding, indexed/mesh shader parity and CPU memory.

- **T20.2.4.3 reviewed.** Adrian confirmed Debug and Release builds. Runtime validation of level-zero extraction awaits integration.

- **T20.2.4.4.1 — CPU cluster limits.** Meshlet generation, hierarchy defaults and level-zero extraction share the 128v/124t CPU constants. The offline comparison retains both 64v trials and the production limit at cone weight 0.25. Existing native caches are unchanged. Pending Debug and Release builds, a fresh Bistro import, verification of meshlets above 64 vertices and comparison of indexed and mesh shader PreDepth. Hierarchy generation is still disconnected from production imports.

- **T20.2.4.4.1 reviewed.** Bistro's geometry report confirmed meshlets above 64 vertices and the 64v/128v comparison. Adrian confirmed visual output.

- **T20.2.4.4.2 — Mesh processing failures.** Invalid ranges, out-of-range indices or failed meshlet generation on a nonempty submesh discard the entire processing result. Loading rejects empty geometry before publication. USD stops at the failed standalone mesh or prototype before replacing its mesh files. The editor removes the partial entity tree. Already published assets and resolved materials are not rolled back. Prototypes without geometry keep the existing warning and skip behavior. Pending Debug and Release builds, successful Bistro and USD imports and controlled failures on a later submesh, standalone USD mesh and instanced prototypes. Check that the failed mesh files remain unchanged.

- **T20.2.4.4.3 — Production builder integration.** `BuildProcessedGeometry` now builds and validates one 128v/124t hierarchy per nonempty submesh with configuration A. Empty entries preserve submesh indexing. Extraction populates both raster paths from level 0. Failure discards the entire mesh source without a legacy fallback. The build summary separates all-level counts from level-zero meshlets and triangles. The full hierarchy and a compact level-zero copy remain in CPU memory. Existing native files still bypass processing.

  Pending Debug and Release builds and combined validation with T20.2.4.4.2. Check Bistro's build summaries, triangle totals, nonzero submesh offsets, meshlet allocations and opaque/masked parity across both raster paths. On disposable inputs, force a later submesh to fail and check that the source is rejected and USD import stops before replacing the affected mesh files. Record load time and CPU memory separately from rendering cost.

- **T20.2.4.4.3 reviewed.** Adrian confirmed Debug and Release builds and Bistro rendering with and without mesh shaders. All four sources produced hierarchies and retained their imported triangle counts at level zero.

- **T20.2.4.4.4 — Legacy builder removal.** Removed the unused standalone meshlet builder. Fresh imports use the hierarchy builder exclusively. The geometry report retains its independent meshoptimizer comparison. Pending solution regeneration, Debug and Release builds and controlled failure checks on disposable inputs. Reject a later failing submesh without publishing partial geometry. For standalone USD meshes and instanced prototypes, verify the failed asset files remain unchanged and the editor removes the partial import tree. Retry without fault injection. Earlier successful assets and resolved materials are outside the rollback scope.

- **Failure propagation validation.** The forced failure on Sponza submesh 1 reached the scene loader. Adrian confirmed Sponza rendered again after removing the fault and rebuilding. A temporary Debug-only USD probe now exercises standalone mesh rejection, PointInstancer prototype rejection and recovery in one editor session. Pending manual checks of partial entity cleanup and failed asset preservation, then removal of the probe and fixture.

- **Geometry pool review popup.** The first successful USD probe import was followed by Vulkan render pass compatibility errors before fault injection. Pin the review modal to the main ImGui viewport and center it on opening. Secondary viewport compatibility remains unresolved. Pending Debug rebuild and four consecutive probe imports to verify modal placement, rejection of both failures and recovery.

- **Automated USD failure probe (temporary).** The previous log recorded only one complete import. In Debug, dropping `PropagationProbe.usda` once runs initial import, standalone rejection, prototype rejection and recovery. Each rejection checks the expected reason, scene entity map and failed asset bytes before proceeding. Review the final probe summary separately from Vulkan validation. Pending Debug build and manual drop, then removal of the temporary probe.

- **USD failure propagation validated.** The Debug USD probe passed all four checks. Initial import and recovery each created six entities with one standalone mesh and two batched instances. Injecting invalid indices into the standalone mesh and the prototype produced the expected distinct failures. Each rejection preserved the entity map and the affected `.usdmesh` and `.cmesh` bytes. Adrian's capture showed both successful groups. Removed the probe, fixture and generated test assets. Kept the main-viewport modal placement. Post-cleanup build pending.
- **Separate renderer follow-up.** After the probe passed, Vulkan reported ten image layout violations (`VUID-vkCmdDraw-None-09600`) involving undefined depth and color images expected in read-only layouts. Root cause remains unverified. The earlier secondary viewport render pass error did not recur in this run.

- **Hybrid shadow descriptors.** Without a directional light the graph skips cascade writes and reads. Both hybrid lighting paths now bind the existing white texture in all four slots until cascades are active. The preview skips inactive maps. The first eight reports involved four repeated depth images. Their identity and the relationship to the later color and depth errors remain unconfirmed. Pending Debug validation with no light, light addition/removal and viewport resizing.

- **Path Tracer validation follow-up.** The BLAS builder used a host query reset without enabling `hostQueryReset`. Record the reset for each batch's compacted-size queries on the existing graphics command buffer before the BLAS builds and property writes. Device features, submissions and CPU readback waits are unchanged. Pending Debug validation by switching to Path Tracer on a populated scene, then switching back and repeating. The validation failure is confirmed, but the crash cause is unverified.

- **Path Tracer validation on Bistro.** BLAS compaction completed and the TLAS received 3,655 instances without query reset or image layout errors. Vulkan warned that the persistent descriptor pool lacked acceleration structure descriptors. Added capacity for ten per persistent pool at the current 1,000-set limit. Transient pools are unchanged. Pending Debug validation by switching from Hybrid to Path Tracer twice on Bistro and checking for allocation warnings and errors.

- **ImGui platform window compatibility.** The next Debug run stopped in Hybrid before the descriptor pool check. Detached windows reused the main pipeline with a different render pass dependency count (`VUID-vkCmdDrawIndexed-renderPass-02684`). Aligned the main swapchain dependency and surface format preference with the vendored backend. No backend or semaphore changes. Pending Debug validation with detached panels, resize, redocking and renderer changes. Check acquisition, submission and presentation errors separately.

- **ImGui secondary window synchronization.** The next Debug run no longer reported render pass incompatibility. Acquisition reused a pending semaphore and presentation reused one across different images. Cerberus now waits on the frame slot before acquisition and selects the render-complete semaphore by acquired image. Secondary windows skip presentation after a failed acquisition or submission. Pending Debug validation with multiple detached panels, resize, minimize/restore, redocking and renderer switches. The vendor backend and main swapchain were unchanged in this step.

- **T20.2 closed by Adrian.** Fresh imports use the production DAG and per-level BVH8 builder. Bistro passed level-zero rendering on both raster paths. Sponza and the USD probe covered rejection and recovery. The detached-window Debug run ended normally without Vulkan validation errors. The subsequent Sponza run compacted BLAS and submitted 30 TLAS instances without the descriptor pool warning or Vulkan validation errors. The log confirmed Hybrid to Path Tracer only. Full-scene GPU LOD selection remains future work.
- **T20.3 started in design only.** All 138 local `JungleRuins_Karma` native file headers inspected were CMSH v1. Header inspection does not validate their payloads. No native files have been migrated.
- **T20.3.1.1 — CMSH v2 disk contract.** `NativeMeshFormat.h` defines little-endian records, 16-byte section and page alignment, absolute 64-bit file offsets, prototype-relative ranges and independent integrity and build identity fields. Bump the builder revision for algorithm changes outside the settings and dependency versions. Record sizes and key offsets have compile-time checks. Pending standalone C++20 syntax validation by Adrian. No translation unit includes the header yet. Native I/O remains v1 and automatic rebuilds are pending.

- **T20.3.1.2 — Version dispatch.** Adrian confirmed the standalone v2 header compiles. Native reads now dispatch on the eight-byte CMSH prefix. A successful v1 decode publishes temporary geometry by move. V2 and unknown versions return distinct errors. Writes remain v1. Pending editor build, reload of an existing v1 asset and rejection checks on disposable copies.

- **T20.3.1.3 — Geometry and build settings hashes.** Adrian confirmed Debug and Release builds and a successful USD reload after version dispatch. Reused the hierarchy diagnostic's FNV-1a helpers. Geometry identity covers positions, normals, UVs, ordered local triangles and submesh ranges before level-zero extraction. Settings identity covers the effective clod configuration, attribute layout and weights, UV protection and BVH width. Native I/O does not consume these hashes yet. Pending project regeneration, builds, hierarchy hash regression and input sensitivity checks.

- **T20.3.1.4 — V2 layout validation.** The v2 dispatch checks the file and base ranges, then the hierarchy directory and page coverage before any geometry allocation. Pages follow directory order at the next 16-byte boundary, with no trailing padding. Each submesh owns consecutive descriptors and each typed array has contiguous element ranges starting at zero. Empty entries can use zero or the current page cursor for `FirstPage`. Truncated hierarchy data is reported separately after checking the base layout. This does not establish integrity. Checksums, decoding and repair remain pending. A structurally valid v2 file still returns the unavailable-reader error. Pending Debug/Release builds, v1 regression and valid, truncated, overflowing and overlapping v2 fixtures.

- **T20.3.2.1 — Shared hierarchy validation.** Adrian confirmed Debug and Release builds and a successful USD reload after layout validation. V2 fixtures remain pending. Fresh builds and the new read-only `ValidateClusterHierarchy` entry point share the topology and geometry checks in `ValidateClusterDAG`. Fresh builds still construct the BVH only after DAG validation. Both paths validate the BVH once. Pending builds and a fresh prototype regression. Exercise the public entry point on decoded hierarchies when the v2 reader lands.

- **T20.3.2.2 — Shared level-zero extraction and geometry preparation.** Fresh imports build hierarchies and `PrepareGeometryFromHierarchies` validates decoded ones without rebuilding. Ordered, disjoint index ranges keep in-place extraction independent across submeshes. Both paths check all hierarchies before rewriting indices, preserve empty submesh slots and discard failed results. No extra retained index buffer. V2 writing still needs to capture original triangle order before extraction. Builds pending. Adrian deferred functional checks to the combined cache validation. Compare all five flat arrays, index order and offsets on fresh and decoded geometry, including empty slots and failure in a later submesh.

- **T20.3.3 — V2 serialization and deserialization.** `BuildProcessedGeometry` can optionally return the input triangles for `NativeMeshFile::WriteV2`. The writer stages directories and streams the base and five typed pages per nonempty submesh to an empty seekable binary stream. The reader checks independent checksums, build identity and original geometry hash, decodes all page fragments, validates the DAG and BVH and derives the flat tables. V1 saves refuse to downgrade existing v2 files. Production v2 writes, migration and repair remain pending. Static review only. Combined validation must compare persisted fields, hierarchy hashes, flat arrays and reordered indices, including empty slots, stale settings, corruption, truncation and failed replacement.

- **T20.3.4 — Native cache integration.** USD scene import persists a verified v2 file before registering the mesh source. Reimport compares the base fields and reuses matching hierarchies. Existing handles and material resolution stay with the asset system. Warm reads skip both builders. Migration and repair verify original geometry, hierarchy hashes, flat tables and offsets before a single rename. A failed replacement leaves the destination intact. Added an opt-in editor cache probe and combined validation script. Static review only. Builds and runtime checks pending Adrian.

- **T20.3.5 — Cache validation and closeout.** Release passed migration, repair, rejection and replacement checks. All 138 Jungle Ruins v1 copies migrated and reloaded without rebuilding. The editor round trip passed for Rock and Tree with eight instances and two materials after correcting the working directory and making the temporary USD prototype scope concrete. The script now applies both fixes and checks each prototype on write, reimport and reload. The revised script has not been rerun. Debug lacked the probe, so cross-build byte parity remains unverified. Full-scene rendering and comparative load times were not measured.

- **T20.4 preparation — Cluster range naming.** C++ and GLSL now use `ClusterIndexRange` for conventional indices and `ClusterLocalGeometryRange` for vertex references and local triangle bytes. `LocalTriangleByteOffset` makes the unit explicit. GPU layouts and CMSH field order are unchanged. Adrian confirmed Debug and Release builds and both Bistro raster paths. The latest editor log covers First Scene and does not establish a warm CMSH v2 hit.

- **T20.4.1 — GPU data layout.** Added the four GPU records in `ClusterHierarchyGPU.h` and their GLSL counterparts in `ClusterHierarchy.glsl`. GeometryPool compilation checks sizes, alignments, member offsets and copyability. Adrian confirmed Debug and Release builds and shader compilation. GPU readback validation requires a later consumer.

- **T20.4.2 — CPU upload preparation.** `PrepareClusterGeometryUpload` sizes temporary arrays, packs validated hierarchies in submesh order, preserves empty slots and checks level-zero tables and indices before publishing the result. Vertices remain in the source. Adrian confirmed Debug and Release builds. No renderer caller yet. At integration, check multiple submeshes with simplified levels, an empty slot, a native cache hit, unchanged output on rejected input and level-zero parity on both Bistro raster paths.

- **T20.4.3 — GPU buffers and allocation.** Added GPU-only link, group, BVH node and descriptor buffers. Links share cluster slots. The default metadata budget rises from 64 to 74 MiB to preserve slot capacity. Each new independent budget starts at 1 MiB. All eight free lists share rollback and deferred release logic. Scene measurement and editor auto fit use all-level counts per unique source, independent of flat visibility demand. Adrian confirmed Debug and Release builds and Bistro rendering. The First Scene log showed valid all-level measurements and no rejected registrations. Auto fit, manual edits, recreation and rollback remain unverified.

- **T20.4.4 — GPU data upload.** One checked staging layout covers up to eleven transfers. Validate contiguous descriptor ranges including empty slots, rebase descriptor copies only, flush mapped memory and roll back failed reservations before submission. The existing transient executor owns submission and fence errors. Adrian confirmed Debug and Release builds and Bistro rendering. The First Scene log showed no rejected registrations or transfer errors with flat uploads.

- **T20.4.5 — RenderScene integration.** Registration prepares all levels once per source and submits the complete tables. Submesh proxies use descriptor offsets and level-zero counts. Failed preparation or upload prevents proxy publication and BLAS registration. Adrian verified Debug and Release builds and both Bistro raster paths. Release registration totals matched the CPU counts with no rejected sources. Renderer switching, warm native loads, empty slots and failure recovery remain separate checks.
- **T20.4.6 — Resident hierarchy diagnostics.** Hybrid's geometry report compares seven payload categories against flat level zero and checks all registered descriptors with an on-demand compute shader. GPU checks cover descriptor values, group ranges, local DAG and BVH8 links, bounds and agreement between compact and indexed triangles across levels. They do not exercise LOD selection or prove full graph reachability.
- **T20.4 complete.** Adrian reported Debug and Release builds. Bistro passed GPU validation on 2026-12-24 with 0 of 3,655 descriptors failing and no rejected registrations. All 99,808 clusters (47,168 at level zero), 14,208 groups and 15,265 nodes matched pool counts. Registered geometry occupied 327,736,995 bytes versus 235,405,562 bytes at flat level zero (1.392×, within the experimental 2× target). This excludes unused capacity, staging and RT.
- **T20.5.1 proposed — Raster geometry to hierarchy mapping.** Store the pool descriptor index per shared submesh. Preserve the existing flat path and instance layout. GPU traversal and LOD selection remain pending.

## Result
