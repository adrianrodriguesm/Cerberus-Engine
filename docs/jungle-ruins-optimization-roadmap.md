# Jungle Ruins optimization checkpoint

## Approved objective (2026-12-14)

Run Jungle Ruins using Cerberus's meshlet rendering pipeline with reasonable GPU memory usage. Preserve existing indexed and mesh shader paths and the 32-bit visibility buffer. Do not change the objective, scope or order without Adrian's explicit approval.

## Work order

1. Engine Settings and GeometryPool: finish the independent settings window, show used/active/required/draft capacities and validate pool fitting. Keep the requested culling statistics UI cleanup separate.
2. Audit and optimize data structures and lookups: measure memory, repeated searches, copies and registration/removal costs; change only demonstrated problems.
3. Compact GPUInstanceData: inspect the current 192-byte layout, data duplication and consumers before selecting a representation.
4. Compact geometry: inspect vertex, index and meshlet formats, precision requirements and consumers before changing them.
5. Optimize visibility and culling: identify the actual capacities and limits that force the fallback, compare solutions and restore meshlet rendering in Jungle Ruins. No pre-approved redesign.
6. Validate and benchmark Jungle Ruins: compare memory, correctness and GPU/CPU workload; use Bistro as a regression reference for both raster paths.

## Existing work

USD import and instancing, stabilization, profiling, workload overlay, configurable GeometryPool and main-view-only retest changes have been delivered. Debug View dropdown is user-validated. Pool fitting and full large-scene meshlet rendering still need runtime validation. Shader permutations are deferred; the per-view HZB condition is uniform within its dispatch.

## Explicitly out of scope

Streaming, geometry LOD, hierarchical culling, shader permutations and a 64-bit visibility buffer. T18 (native binary geometry cache) and the existing functional rendering roadmap remain separate. Do not add these to this checkpoint without explicit approval.

## Workflow

One focused change, compile, validate, benchmark where appropriate, commit. Investigate actual source and measured evidence before proposing a change; distinguish hypotheses from demonstrated bottlenecks. No new task subdivisions or speculative architecture changes without a concrete reason and approval.

## Progress — data structures and lookups

- Mesh registration: removed the unused MeshInstanceMap and redundant instance counter; unregister now erases the contiguous batch range in one operation. Full engine runtime validation pending.
- Raster buckets: removed both persistent per-instance bucket-index arrays. Classification uses a temporary byte per instance during stable scattering; instance upload obtains its bucket directly from the existing draw ranges. No GPU layout or ordering change. Static diff validation only; compile and compare all four raster buckets in indexed and mesh shader modes, including material edits and registration/removal.

- UI follow-up: show average and instantaneous FPS separately at the top of the overlay; disable unchanged GeometryPool rebuilds.
- Triangle statistics: maintain a 64-bit total at registration/removal time, with one count per registered object or batch. The statistics getter no longer traverses every raster instance. Validate filtered submeshes, multi-submesh batches, removal, material and transform edits, and scene reload against previous totals. Full engine build and profiling pending.

## Progress — GPUInstanceData

- Normal transform: all three shader consumers use only the upper-left 3x3 of the inverse-transpose. Store three vec4 columns (mat3x4) instead of four; std430 array stride decreases from 192 to 176 bytes. Preserve float32 coefficients, CPU inverse-transpose, world transform and all geometry fields. Existing mat3 conversions remain unchanged. Static layout checks added; build, shader compilation, indexed/mesh rendering, non-uniform scale, cone culling and memory comparison pending. No new roadmap tasks.

- World transform: store the three float32 rows of the affine matrix as three vec4 columns (mat3x4). Reconstruct the implicit (0,0,0,1) row in a shared shader helper, keeping the previous multiplication expressions and full CPU/RT transforms. The instance stride decreases from 176 to 160 bytes (192 originally). Assert the affine assumption at upload with a small numerical tolerance; projective instance transforms are unsupported. Updated all raster, shadow, material-resolve and meshlet-culling consumers, with CPU size/offset assertions. Static diff validation only; compile shaders and compare both raster paths, shadow maps, non-uniform/negative scales, hierarchy and USD batches; measure GPU times before claiming a performance win.

- Shared submesh geometry: seven uint32 geometry fields are identical across raster instances of a MeshSource submesh. Store them once per referenced submesh (28 bytes), with a 32-bit GeometryIndex in each 128-byte instance. A 16-byte header points to the table at the end of the same frame-slot allocation; no new descriptor, push constant, or independent buffer lifetime. Reuse existing proxy lookup and a scratch submesh index, reset on each rebuild. Preserve material overrides, buckets, transforms and indexed/mesh/RT geometry semantics. Compact-mode frustum rejects skip the new metadata read. Byte capacity includes header and table; reject sizes above the existing uint32 buffer limit rather than truncating. USD inspector's instance-data estimate is still an instance-only estimate, not the shared table or header. Added dependent GPU reads in consumers; compile C++ and shaders, check SPIR-V offsets/strides (header 16, instances 128, geometry 28), compare both raster paths including no-meshlet fallback, material overrides, filtered submeshes, registration/removal and frame-slot rebuilds. Measure GPU pass times before concluding that bandwidth improves. No new roadmap tasks.

## Progress — geometry compacting

- Vertex storage: separate GPU upload format from the full-precision CPU MeshVertex. Pack the nine normal/tangent/binormal components into five uint32 words using FP16; keep position and UV in FP32, retain all three basis vectors independently, and pack directly into mapped staging. GPU vertex stride decreases from 56 to 40 bytes. Shading and RT use the common vertex decoder; depth and shadow shaders load only position and (for masked draws) UV without unpacking the tangent basis. BLAS uses the same updated stride, and CPU submesh bounds read original typed positions. Scene fit and USD estimates use the updated stride automatically. Default pool byte budgets are unchanged; refit to realize an allocation saving. Static review only; compile C++ and shaders, check SPIR-V array stride 40 and offsets, compare Bistro depth/masked silhouettes, GBuffer normals, normal maps, mirrored UVs, indexed/mesh paths, Forward and Path Tracer; compare GPU timings and import/upload cost. FP16 basis quantization is lossy. No index or meshlet format changes in this step.

- Index and meshlet format audit: indexed raster submission binds a common uint32 index buffer; BLAS builds and shader index reads also use uint32 indices. Mixed 16/32-bit indices would require changes across those paths and are deferred pending measured benefit. Meshlet metadata currently occupies 32 + 8 + 12 = 52 bytes per unique meshlet; local triangle corners are already stored as bytes. Preserve culling precision and current formats until measured memory costs justify further compression. User reports the FP16 vertex change appears to work; full A/B and RT validation not yet confirmed.

## Progress — visibility and culling

- Capacity diagnostics: report required per-view draw slots and work chunks, per-bucket draw capacities, and each existing limit when the planner enters the meshlet capacity fallback. No change to capacity checks, allocations, GPU work or the fallback decision. The log is transition-only to avoid flooding slow frames; disable and re-enable Draw by meshlet to repeat it if capacity changes while already in fallback. Values are worst-case planner requests, not measured GPU visibility. Static diff validation only; capture the three warning lines from Jungle Ruins alongside current memory and workload statistics.
