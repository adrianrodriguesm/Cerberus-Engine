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
2. **Meshlet local data.** Keep meshoptimizer's vertex references and local triangles, GeometryPool tables, per-meshlet offsets/counts, Debug-build equivalence check against the reordered index buffer. No GPU consumer yet. **Check:** equivalence check passes on Bistro, memory reported, image unchanged.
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

*(empty)*

## Result

*(empty until it closes)*
