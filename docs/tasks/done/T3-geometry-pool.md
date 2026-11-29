# T3 — Global geometry pool + vertex pulling via BDA

## Spec

Task T3 of the GPU-driven plan: replace the per-mesh vertex/index buffers with one global geometry pool, and make PreDepth, Shadow and Forward read vertices through buffer device address (vertex pulling). Follow CLAUDE.md strictly: small, compilable steps, no RenderGraph/indirect-draw work in this task, no raw Vulkan above the RHI.

### Context (already verified in the code)

- `MeshSourceProxy` (Renderer/Scene/Proxies/MeshProxy.h) owns one `VertexBuffer*` + `IndexBuffer*` per mesh, created with raw `new`/`delete`. Each upload uses its own staging buffer + `TransientCommandBuffer::SubmitAndWait()`.
- Vertex layout is interleaved, 14 floats = 56 bytes: Position, Normal, Tangent, Binormal, TexCoord (`MeshSource::Vertex`).
- Indices are uint32 and **relative to the submesh's BaseVertex**. Draws use `vertexOffset = BaseVertex`, `firstIndex = BaseIndex`.
- The path tracer already pulls vertices via BDA: `Resources/Shaders/RayTracing/Geometry.glsl` (`VertexFloatBuffer`, `LoadSurfaceVertex`) and `RayTracingInstanceData` (RenderScene.h) = {VertexBufferAddress, IndexBufferAddress, MaterialIndex, FirstIndex, BaseVertex}.
- The BLAS build (AccelerationStructure.cpp, ~line 160) uses the per-mesh buffer addresses, `firstVertex = BaseVertex` and `primitiveOffset = BaseIndex * 4`, with `maxVertex` computed from the buffer size.
- Raster: `DrawStreamBuilder` emits VERTEX_BUFFER/INDEX_BUFFER changes per mesh. `GraphicsCommandList::ExecuteDrawStream` binds them. Push constants are `DrawStreamPushConstants { mat4 WorldTransform; uint MaterialIndex; }` (68 bytes, static_assert). Shadow adds `mat4 LightViewProjection`.
- The PreDepth/Shadow/Forward pipelines declare the full 5-attribute vertex input layout.

### Design

1. **`GeometryPool`** (new, `Renderer/Scene/GeometryPool.{h,cpp}`, owned by `RenderScene`):
   - Two GPUBuffers: vertices and indices (existing Vertex/IndexBufferUsage flags already include SHADER_DEVICE_ADDRESS, STORAGE, AS_BUILD_INPUT and TRANSFER_DST).
   - Fixed capacity from a config constant (start with 256 MB vertices / 128 MB indices). Assert and log clearly on overflow. No growth in this task.
   - Sub-allocation through a VMA virtual block (`vmaCreateVirtualBlock`). Check the vendored VMA version first. If virtual blocks are unavailable, use a simple first-fit free list with coalescing.
   - `GeometryAllocation Allocate(vertexCount, indexCount)` returns {VertexOffset (in vertices), IndexOffset (in indices), counts, internal handles}.
   - `Upload(allocation, vertexData, indexData)`: staging + `CopyBuffer` into the region through the transient executor (allowed for uploads by CLAUDE.md), followed by a barrier: transfer write → vertex shader read + AS build input read + RT shader read.
   - `Free(allocation)` must go through the existing deferred-deletion path (`PendingMeshSourcesToDestroy` / DeferredResourceDeletionQueue) so a region is never reused while frames in flight still read it.
   - Getters: `GetVertexBufferAddress()`, `GetIndexBuffer()` (Handle<GPUBuffer>), `GetIndexBufferAddress()`, and stats (used/free bytes) for ImGui.
   - Upload batching: if it stays small, add `BeginBatch()/EndBatch()` so one scene load does a single submit instead of one SubmitAndWait per mesh. Otherwise leave it as a TODO.

2. **`MeshSourceProxy`**: replace `VertexBuffer*`/`IndexBuffer*` with a `GeometryAllocation`. Keep indices relative to the submesh, unchanged. Add helpers:
   - `GlobalVertexOffset(submesh) = allocation.VertexOffset + submesh.BaseVertex`
   - `GlobalFirstIndex(submesh) = allocation.IndexOffset + submesh.BaseIndex`
   - Creation goes through RenderScene/GeometryPool (the proxy no longer creates GPU buffers itself). Destruction frees the allocation.

3. **Raster path**:
   - Bind the pool's index buffer once per draw area (it stays a fixed-function index buffer). Bind no vertex buffers.
   - `vkCmdDrawIndexed(indexCount, 1, GlobalFirstIndex, GlobalVertexOffset, 0)`. In the shader, `gl_VertexIndex` already includes vertexOffset, so `LoadSurfaceVertex(pool, gl_VertexIndex)` is correct.
   - Push constants: add `uint64_t VertexBufferAddress` **at offset 0** (8-byte alignment), then WorldTransform and MaterialIndex. Update the static_assert, ForwardPBR.vert, PreDepth.vert and Shadow.vert. Use `GL_EXT_buffer_reference2` and share the vertex-loading code with Geometry.glsl: move `VertexFloatBuffer`/`SurfaceVertex`/`LoadSurfaceVertex` into a common include (e.g. `Resources/Shaders/Common/VertexPulling.glsl`) that the RT shaders include as well. Do not duplicate it.
   - Remove the vertex input layout from those three pipelines (empty vertex input state). Check that Pipeline.cpp handles an empty layout correctly.
   - PreDepth and Forward must produce bit-identical positions: compute `gl_Position` with the same expression in both and mark it `invariant`. Forward keeps the LessOrEqual depth test.
   - DrawStreamBuilder: VERTEX_BUFFER disappears from the per-draw stream. INDEX_BUFFER is set once. VERTEX_OFFSET/INDEX_OFFSET now carry the global offsets. Keep the change minimal.

4. **Ray tracing path**:
   - BLAS: `vertexData = pool vertex address`, `indexData = pool index address`, `firstVertex = GlobalVertexOffset`, `primitiveOffset = GlobalFirstIndex * 4`, `maxVertex = allocation.VertexOffset + meshVertexCount - 1` (not the pool size).
   - `RayTracingInstanceData`: pool addresses + global FirstIndex/BaseVertex. The struct and the shaders need no change.

5. **Cleanup**: when there are no remaining users, delete `VertexBuffer`/`IndexBuffer` (grep the whole repo first; ImGui and the environment baker may use other paths). Do not keep compatibility APIs.

### Steps (compile and test after each one)

1. GeometryPool + MeshSourceProxy migration, with the RT path using the pool (BLAS + instance table). Raster still on the old vertex input, but binding the pool as vertex/index buffer with global offsets. **Check: forward and path tracer images identical to before.**
2. Vertex pulling in PreDepth/Shadow/Forward + common include + empty vertex input. **Check: identical image, no validation errors.**
3. Remove VertexBuffer/IndexBuffer and dead code. ImGui stat for pool usage.

### Acceptance criteria

- Sponza + DamagedHelmet + Cerberus gun: forward and path tracer images identical before/after (screenshot diff), zero validation-layer errors (synchronization validation on, at least once).
- Loading/unloading meshes in the editor several times leaks nothing (pool stats return to the initial value) and does not corrupt geometry still in use.
- Per-pass GPU times (RenderGraph panel / T2 CSV) for PreDepth, Shadow and Forward before vs after, at the same cameras. I expect roughly neutral GPU time; report the numbers whatever they are.
- Short summary: design, files touched, numbers, and anything left as TODO (pool growth, upload batching, vertex compression).

### Out of scope

Indirect draws, instance SSBO (that is T4), meshlets, vertex compression or dropping the binormal (separate task once T3 is measured).

## Result

Done. `GeometryPool` (global vertex/index buffers, first-fit sub-allocation, deferred `Free`) and vertex pulling via BDA are in place across PreDepth, Shadow, Forward and the ray-tracing path. See [`docs/architecture/gpu-driven-pipeline.md`](../../architecture/gpu-driven-pipeline.md) ("Geometry data" table) for where this sits in the current pipeline, and T4/T5/T6/T7's task docs for how later tasks built on it.
