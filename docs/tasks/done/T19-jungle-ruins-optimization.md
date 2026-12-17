# T19 — Jungle Ruins optimization (data structures, geometry memory, GPU visibility)

This file merges two documents that described the same work: the Jungle Ruins optimization checkpoint (`docs/jungle-ruins-optimization-roadmap.md`, approved 2026-12-14) and `O3 — Scalable SceneVisibility`. Their content is kept below unchanged, except for heading levels.

## Result

Closed 2026-12-17 (Adrian); all changes are committed. Delivered: configurable GeometryPool and Engine Settings, leaner registration and bucket data, `GPUInstanceData` from 192 to 128 bytes with a shared per-submesh geometry table, FP16-packed vertex basis (56 to 40 bytes per vertex), main-view-only retest, bounded visibility outputs with overflow flags and diagnostics, and single-command mesh-task submission per bucket (the multi-command experiment was reverted).

Not done here, moved to T20.1: runtime validation of the items marked "pending" below and the Bistro/Jungle Ruins benchmark, which becomes the baseline for T20. Geometry LOD and hierarchical culling, out of scope for this task, are T20.

## Part 1 — Jungle Ruins optimization checkpoint

### Approved objective (2026-12-14)

Run Jungle Ruins using Cerberus's meshlet rendering pipeline with reasonable GPU memory usage. Preserve existing indexed and mesh shader paths and the 32-bit visibility buffer. Do not change the objective, scope or order without Adrian's explicit approval.

### Work order

1. Engine Settings and GeometryPool: finish the independent settings window, show used/active/required/draft capacities and validate pool fitting. Keep the requested culling statistics UI cleanup separate.
2. Audit and optimize data structures and lookups: measure memory, repeated searches, copies and registration/removal costs; change only demonstrated problems.
3. Compact GPUInstanceData: inspect the current 192-byte layout, data duplication and consumers before selecting a representation.
4. Compact geometry: inspect vertex, index and meshlet formats, precision requirements and consumers before changing them.
5. Optimize visibility and culling: identify the actual capacities and limits that force the fallback, compare solutions and restore meshlet rendering in Jungle Ruins. No pre-approved redesign.
6. Validate and benchmark Jungle Ruins: compare memory, correctness and GPU/CPU workload; use Bistro as a regression reference for both raster paths.

### Existing work

USD import and instancing, stabilization, profiling, workload overlay, configurable GeometryPool and main-view-only retest changes have been delivered. Debug View dropdown is user-validated. Pool fitting and full large-scene meshlet rendering still need runtime validation. Shader permutations are deferred; the per-view HZB condition is uniform within its dispatch.

### Explicitly out of scope

Streaming, geometry LOD, hierarchical culling, shader permutations and a 64-bit visibility buffer. T18 (native binary geometry cache) and the existing functional rendering roadmap remain separate. Do not add these to this checkpoint without explicit approval.

### Workflow

One focused change, compile, validate, benchmark where appropriate, commit. Investigate actual source and measured evidence before proposing a change; distinguish hypotheses from demonstrated bottlenecks. No new task subdivisions or speculative architecture changes without a concrete reason and approval.

### Progress — data structures and lookups

- Mesh registration: removed the unused MeshInstanceMap and redundant instance counter; unregister now erases the contiguous batch range in one operation. Full engine runtime validation pending.
- Raster buckets: removed both persistent per-instance bucket-index arrays. Classification uses a temporary byte per instance during stable scattering; instance upload obtains its bucket directly from the existing draw ranges. No GPU layout or ordering change. Static diff validation only; compile and compare all four raster buckets in indexed and mesh shader modes, including material edits and registration/removal.

- UI follow-up: show average and instantaneous FPS separately at the top of the overlay; disable unchanged GeometryPool rebuilds.
- Triangle statistics: maintain a 64-bit total at registration/removal time, with one count per registered object or batch. The statistics getter no longer traverses every raster instance. Validate filtered submeshes, multi-submesh batches, removal, material and transform edits, and scene reload against previous totals. Full engine build and profiling pending.

### Progress — GPUInstanceData

- Normal transform: all three shader consumers use only the upper-left 3x3 of the inverse-transpose. Store three vec4 columns (mat3x4) instead of four; std430 array stride decreases from 192 to 176 bytes. Preserve float32 coefficients, CPU inverse-transpose, world transform and all geometry fields. Existing mat3 conversions remain unchanged. Static layout checks added; build, shader compilation, indexed/mesh rendering, non-uniform scale, cone culling and memory comparison pending. No new roadmap tasks.

- World transform: store the three float32 rows of the affine matrix as three vec4 columns (mat3x4). Reconstruct the implicit (0,0,0,1) row in a shared shader helper, keeping the previous multiplication expressions and full CPU/RT transforms. The instance stride decreases from 176 to 160 bytes (192 originally). Assert the affine assumption at upload with a small numerical tolerance; projective instance transforms are unsupported. Updated all raster, shadow, material-resolve and meshlet-culling consumers, with CPU size/offset assertions. Static diff validation only; compile shaders and compare both raster paths, shadow maps, non-uniform/negative scales, hierarchy and USD batches; measure GPU times before claiming a performance win.

- Shared submesh geometry: seven uint32 geometry fields are identical across raster instances of a MeshSource submesh. Store them once per referenced submesh (28 bytes), with a 32-bit GeometryIndex in each 128-byte instance. A 16-byte header points to the table at the end of the same frame-slot allocation; no new descriptor, push constant, or independent buffer lifetime. Reuse existing proxy lookup and a scratch submesh index, reset on each rebuild. Preserve material overrides, buckets, transforms and indexed/mesh/RT geometry semantics. Compact-mode frustum rejects skip the new metadata read. Byte capacity includes header and table; reject sizes above the existing uint32 buffer limit rather than truncating. USD inspector's instance-data estimate is still an instance-only estimate, not the shared table or header. Added dependent GPU reads in consumers; compile C++ and shaders, check SPIR-V offsets/strides (header 16, instances 128, geometry 28), compare both raster paths including no-meshlet fallback, material overrides, filtered submeshes, registration/removal and frame-slot rebuilds. Measure GPU pass times before concluding that bandwidth improves. No new roadmap tasks.

### Progress — geometry compacting

- Vertex storage: separate GPU upload format from the full-precision CPU MeshVertex. Pack the nine normal/tangent/binormal components into five uint32 words using FP16; keep position and UV in FP32, retain all three basis vectors independently, and pack directly into mapped staging. GPU vertex stride decreases from 56 to 40 bytes. Shading and RT use the common vertex decoder; depth and shadow shaders load only position and (for masked draws) UV without unpacking the tangent basis. BLAS uses the same updated stride, and CPU submesh bounds read original typed positions. Scene fit and USD estimates use the updated stride automatically. Default pool byte budgets are unchanged; refit to realize an allocation saving. Static review only; compile C++ and shaders, check SPIR-V array stride 40 and offsets, compare Bistro depth/masked silhouettes, GBuffer normals, normal maps, mirrored UVs, indexed/mesh paths, Forward and Path Tracer; compare GPU timings and import/upload cost. FP16 basis quantization is lossy. No index or meshlet format changes in this step.

- Index and meshlet format audit: indexed raster submission binds a common uint32 index buffer; BLAS builds and shader index reads also use uint32 indices. Mixed 16/32-bit indices would require changes across those paths and are deferred pending measured benefit. Meshlet metadata currently occupies 32 + 8 + 12 = 52 bytes per unique meshlet; local triangle corners are already stored as bytes. Preserve culling precision and current formats until measured memory costs justify further compression. User reports the FP16 vertex change appears to work; full A/B and RT validation not yet confirmed.

### Progress — visibility and culling

- Capacity diagnostics: report required per-view draw slots and work chunks, per-bucket draw capacities, and each existing limit when the planner enters the meshlet capacity fallback. No change to capacity checks, allocations, GPU work or the fallback decision. The log is transition-only to avoid flooding slow frames; disable and re-enable Draw by meshlet to repeat it if capacity changes while already in fallback. Values are worst-case planner requests, not measured GPU visibility. Static diff validation only; capture the three warning lines from Jungle Ruins alongside current memory and workload statistics.

## Part 2 — O3 Scalable SceneVisibility

### Scope

Separate candidate work from visible output capacity without silently dropping geometry. Preserve 32-bit visibility IDs, the indexed and mesh-shader paths, and initial/retest accumulation. The geometry pool and CPU instance representation are separate tasks.

### Step 1 — Main-view-only retest resources

Camera HZB must not reject shadow casters. Initial culling still covers all views; only main-view meshlets may enter the occlusion retest. Retest work items, draw arguments, indirect dispatch arguments, mesh-task arguments and debug rejection storage now reserve one view. Count regions keep the existing all-view stride, including accumulated counts; the retest mesh-task argument builder receives that stride separately from its one-view dispatch. No change to per-view meshlet slot limits or the initial worst-case allocation policy.

### Step 2 — Bounded visibility outputs

Initial work items retain worst-case chunk capacity (up to 64 meshlets per item). Visible records and both draw-argument lists use a shared per-view P1/P2 budget, partitioned into contiguous bucket ranges. Main-view retest items have an independent budget. Defaults are 4,194,304 entries for each budget, configurable in Engine Settings and scene review. Physical capacity also depends on device limits, bucket potential and views. Changing settings rebuilds the renderer; no automatic growth or VRAM availability check.

Bounded atomic reservations publish only admitted entries; P2 appends to P1 without exceeding its remaining capacity. Queue reservations bound indirect dispatch lengths. Overflow flags distinguish output and retest overflow and warn that the affected frame may be incomplete. This is the explicitly agreed behavior; no whole-scene fallback on output overflow, automatic resizing, separate visibility-buffer batching, streaming or LOD. Initial queue limits can still trigger the existing fallback. The P2 mesh-task command carries the start offset of the appended slots. The 32-bit visibility ID and all-view count stride remain unchanged.

### Progress

- Meshlet utilization audit: extend the existing on-demand geometry report with actual CPU meshlet vertex/triangle occupancy and near-limit counts for the top 25 groups. For the top five, compare referenced vertices with byte-exact full-vertex and position-only remaps; compare 64v/124t with cone weights 0.25 and 0, and a hypothetical 128v/124t build with weight 0.25 using the same index order. All builds are diagnostic only and never modify resident assets. 128v is not enabled and requires device/shader validation before adoption. Compile and copy a fresh Jungle Ruins report; use the results to decide whether to optimize vertex welding, generation parameters or meshlet size. No per-frame work or renderer changes. Runtime validation pending.

- Local-space cone culling: reuse the existing inverse-transpose normal matrix to transform the perspective camera position or orthographic view direction into submesh-local space. Test the original meshoptimizer sphere and cone, enabling nonuniform positive-determinant transforms. Retain the two-sided exclusion; skip mirrored and near-singular transforms and non-rejecting cones. No GPU instance layout, bounds/frustum, HZB, budget or meshlet generation changes. Static review only; compile and compare cone on/off at a fixed camera, verify nonuniform scale and shadow views against indexed/mesh reference, and compare cone rejects, requested meshlets and MeshletCull time in Jungle Ruins. Runtime validation pending.

- Single-command mesh-task submission restored: one indirect command per view/bucket and phase; bucket capacity is capped by the device dispatch limit. Proportional budgets, overflow diagnostics and P1/P2 count finalization are retained. Runtime validation pending.

- Visibility budget distribution: weight contiguous bucket ranges by registered meshlet occurrences, cap by each bucket's potential and device dispatch limit, and redistribute remaining slots. Small scenes remain bounded by their potential; no change to GPU allocation lifetime, retest budget, shaders or overflow behavior. Report the scene-specific usable slot limit separately from the four-bucket format/device limit; neither is a VRAM guarantee. Static review and patch applicability only. Compile and compare small scenes, Bistro (indexed/mesh shader) and Jungle Ruins with the same budget, checking planned ranges and per-bucket demand. Demand-based allocation remains a separate step.

- On-demand geometry/material report: rank registered source/submesh/material groups by CPU reference main-view frustum candidate slots (or potential slots without a view). Include instance counts, triangles and meshlets per instance, local/world sphere radii, invalid bounds, nonuniform-scale cone-disable counts and effective GPU material/texture binding state. No per-frame traversal, GPU dispatch, readback or allocation policy change. USD material conversion logs unsupported surface/texture sources on import without changing their fallback behavior. Static review only; compile, compare stable-camera CPU candidate estimate with delayed GPU statistics, inspect top tree/terrain groups and compare material bindings with original USD networks. No runtime validation yet.

- Visibility budget diagnostics: preserve requested visible slots before clamping in the existing P1/P2 finalizer, and record the global retest request count after both queue producers finish. Two extra counter regions reuse the existing delayed readbacks. Compare a completed frame with its own planner capacities, show per-bucket requested/admitted/dropped/unused slots, sampled peaks, retained payload sizes and device-local heap limits (optional VK_EXT_memory_budget estimates). No new culling atomics, dispatches, allocation policy or bucket redistribution. Restore Allman braces in the affected visibility code. Static review only; compile and check Bistro with both raster paths, HZB on/off, forced retest, small budgets and the no-overflow invariant, then inspect Jungle Ruins. No performance measurements or runtime validation yet.

- Retest reservation optimization: replace the bounded queue CAS retry loop with a single atomic add of requested items. Clamp each reservation before writing and only extend indirect X/Y for admitted items. The P2 consumer clamps its request count to the actual queue capacity before reading any item. The planner rejects a theoretical retest request count above UINT32_MAX so the counter cannot wrap. Preserve producer/consumer barriers, queue layout, visible-slot CAS, bucket budgets and overflow reporting. Static review only; compile and compare HZB on/off with identical camera, resolution and subgroup settings, verify forced retest and deliberately small retest budgets (including a capacity not divisible by 1024), and check both raster paths with validation enabled. No GPU measurements yet.

- Step 2 prepared. Static review and patch applicability only. The panel reports planned capacity/payload, 64-bit candidate slot counts, admitted P1/P2 results, queued retest items and delayed overflow flags. Validate C++ and shader compilation, Vulkan validation, Bistro indexed/mesh shaders with HZB on/off and forced retest, subgroup compaction on/off, and intentionally small visible/retest budgets (expect an incomplete-frame warning but no invalid writes or indirect dispatch). Then try Jungle Ruins with the default budgets; compare memory and GPU passes. No performance or correctness results yet.

Step 1 prepared. Static review only; user validation pending: build C++ and shaders, compare Bistro with HZB on/off including shadows and forced retest, test indexed and mesh-shader modes, check Vulkan validation and compare memory use with a directional light. Jungle Ruins may still use the instance fallback because initial candidate capacity remains unchanged.

- Scene pool preflight: measure deduplicated CPU-side geometry payload after USD scene import and when opening a saved scene; log required/configured capacities per pool and allocator block usage (all heaps, not device budget). Interactive imports and explicit scene opens pause scene submission and defer pending renderer recreation until the user reviews the existing pool settings, optionally auto-fits the draft, and continues. Default startup logs requirements; benchmark startup is unchanged. The review does not guarantee VRAM availability or solve visibility fallback. Static review only; compile and verify popup, unchanged-capacity continue, resize/rebuild, saved-scene open, USD drag/drop, and first-frame registration on Bistro and Jungle Ruins.
