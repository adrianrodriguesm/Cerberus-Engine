# T4 — GPU instance data + DrawIndexedIndirect (CPU-filled)

## Spec

Task T4 of the GPU-driven plan. PreDepth, Shadow (every cascade) and Forward must draw the whole scene with **one `vkCmdDrawIndexedIndirect` per pass/pipeline**, reading per-instance data from a GPU buffer instead of per-draw push constants. The indirect commands are still filled by the CPU in this task; GPU culling comes in week 2. Follow CLAUDE.md: small, compilable steps, a thin RHI, no raw Vulkan above the RHI.

### Step 0 — precondition: finish T3

Current state (checked in the code): `GeometryPool` exists, and BuildDrawStream uses global offsets, **but raster still uses the fixed-function vertex input**. ForwardPBR.vert, PreDepth.vert and Shadow.vert still declare `layout(location=…) in`, and the pipelines still declare the 5-attribute layout.

Before T4, as a **separate commit**, complete steps 2–3 of [`docs/tasks/done/T3-geometry-pool.md`](T3-geometry-pool.md):

- Vertex pulling through BDA, with a shared include for Geometry.glsl.
- `invariant gl_Position`.
- An empty vertex input on the three pipelines.
- Removal of VertexBuffer/IndexBuffer.

Check that the image is identical and that there are no validation errors. Only then start T4.

### Context (already verified)

- `RenderScene::BuildDrawStream()` iterates `RasterMeshInstances` and emits a DrawStream with VertexOffset/IndexOffset/IndexCount/WorldTransform/MaterialIndex per submesh instance. `GraphicsCommandList::ExecuteDrawStream` turns it into one `vkCmdDrawIndexed` + push constants per draw.
- Push constants: `{ mat4 WorldTransform; uint MaterialIndex; }`, plus `mat4 LightViewProjection` in Shadow. ForwardPBR.vert computes `transpose(inverse(mat3(World)))` per vertex.
- Device.cpp: the feature chain uses separate structs (`VkPhysicalDeviceDescriptorIndexingFeatures`, `VkPhysicalDeviceBufferDeviceAddressFeatures`) plus `VkPhysicalDeviceVulkan13Features`. There is no `multiDrawIndirect`, `drawIndirectFirstInstance` or `drawIndirectCount`.
- GPUBufferUsage has no indirect usage.
- RenderGraph only tracks textures and attachments, not buffers.
- There are per-frame `UniformBufferSet` and `StorageBufferSet` containers (frames in flight).

### Design

1. **Device features (Device.cpp)**
   - `VkPhysicalDeviceFeatures`: enable `multiDrawIndirect` and `drawIndirectFirstInstance` (query and assert support first, as is already done for the other features).
   - `drawIndirectCount` (Vulkan 1.2): **careful with VUID-VkDeviceCreateInfo-pNext-02830**. You cannot chain `VkPhysicalDeviceVulkan12Features` together with `VkPhysicalDeviceDescriptorIndexingFeatures` or `VkPhysicalDeviceBufferDeviceAddressFeatures`. Migrate those two into a single `VkPhysicalDeviceVulkan12Features` (descriptor indexing fields + bufferDeviceAddress + drawIndirectCount), on both the query side and the enable side. Turn on validation and check that the chain is valid.

2. **RHI**
   - `GPUBufferUsage::IndirectBufferUsage` → `INDIRECT_BUFFER | STORAGE_BUFFER | TRANSFER_DST | SHADER_DEVICE_ADDRESS` (compute will write it in week 2).
   - `GraphicsCommandList::DrawIndexedIndirect(Handle<GPUBuffer> args, uint64_t offset, uint32_t drawCount, uint32_t stride)`.
   - `GraphicsCommandList::DrawIndexedIndirectCount(Handle<GPUBuffer> args, uint64_t offset, Handle<GPUBuffer> count, uint64_t countOffset, uint32_t maxDrawCount, uint32_t stride)`.
   - Both update the existing `RendererFrameStatistics` (draw calls, and triangles when known). No raw `VkDrawIndexedIndirectCommand` above the RHI: define a Cerberus struct with the same layout and a `static_assert` on its size (20 bytes).

3. **GPU scene data (RenderScene)**
   - `GPUInstanceData`, std430, with a `static_assert` that matches the GLSL:
     ```
     mat4  WorldTransform;
     mat4  NormalTransform;      // inverse-transpose computed on the CPU; removes the inverse() from the VS
     vec4  WorldBoundingSphere;  // xyz center, w radius; used by culling in week 2
     uint  MaterialIndex;
     uint  VertexOffset;         // global, from GeometryPool
     uint  FirstIndex;           // global
     uint  IndexCount;
     ```
     If MeshSource does not expose bounds, compute the local sphere when the proxy is created (one pass over the vertices), store it in SubmeshSourceProxy and transform it to world space.
   - `m_InstanceBuffer`: a per-frame-in-flight set (reuse `StorageBufferSet` or the equivalent pattern), host-visible, rewritten when the scene or transforms change. If writing it every frame is simpler and does not show up in the profile, do that and leave a TODO about dirty tracking.
   - `m_IndirectArgsBuffer`: per frame, `IndirectBufferUsage`, host-visible, one command per instance: `{ indexCount, instanceCount = 1, firstIndex = global, vertexOffset = global, firstInstance = instanceIndex }`.
   - **Instance ID trick:** `firstInstance = instanceIndex` ⇒ `gl_InstanceIndex` in the VS indexes `Instances[]`. This needs no `shaderDrawParameters`/`gl_DrawID`, and it is why `drawIndirectFirstInstance` is required.
   - Getters: instance-buffer address, args buffer, draw count. The instance order must be stable, and the same for the args buffer and the instance buffer.

4. **Shaders**
   - New push constants, shared by the three passes (Shadow adds its matrix at the end):
     ```
     uint64_t VertexBufferAddress;   // from T3
     uint64_t InstanceBufferAddress; // buffer_reference to GPUInstanceData[]
     // Shadow only: mat4 LightViewProjection;
     ```
   - VS: `GPUInstanceData inst = Instances[gl_InstanceIndex]`, then use `inst.WorldTransform` and `inst.NormalTransform`, and pass `inst.MaterialIndex` flat to the FS. Remove the per-vertex `inverse()`.
   - PreDepth and Forward must still produce exactly the same `gl_Position` (`invariant`, same expression).

5. **Forward renderer**
   - PreDepth: 1 DrawIndexedIndirect. Shadow: 1 per cascade, with the same args and only the LightViewProjection changed. Forward: 1.
   - If materials with a different pipeline exist (masked/blend), make one indirect range per pipeline bucket, ordering the instances by bucket. If they don't exist, one range.
   - **Keep the DrawStream path** behind an ImGui toggle `Submission: Direct (DrawStream) / Indirect`. It is the baseline for the T5 comparison and the write-up. Both paths must produce the same image.

6. **Synchronization**: in T4 the args and instance buffers are written by the host before the submit, which makes them visible to the device without a barrier, as long as each frame in flight uses its own copy. Document that assumption in a comment. **Do not** add buffer tracking to the RenderGraph in this task. Leave a TODO: it will be needed in week 2, when compute writes the args (DRAW_INDIRECT / INDIRECT_COMMAND_READ).

### Steps (compile and test after each one)

1. Device features (Vulkan12Features migration) + IndirectBufferUsage + the two RHI functions. No user yet. **Check: starts with zero validation errors.**
2. GPUInstanceData + instance buffer + VS reading `Instances[gl_InstanceIndex]`, still through DrawStream: each direct draw passes `firstInstance = instanceIndex` and the transform push constant is removed. **Check: identical image.**
3. Args buffer + DrawIndexedIndirect in PreDepth/Shadow/Forward + the Direct/Indirect toggle. **Check: identical image in both modes, and the frame stats show 1 draw per pass in Indirect.**
4. Cleanup: remove WORLD_TRANSFORM/MATERIAL_INDEX from DrawStream if they no longer have users. Leave DrawStream only as the "Direct" path.

### Acceptance criteria

- Sponza + DamagedHelmet + Cerberus gun: forward image identical in Direct and Indirect, and identical to before T4 (screenshot diff). Path tracer unaffected.
- Zero validation errors, including synchronization validation at least once.
- Per-pass GPU and CPU times (RenderGraph panel, or the T2 CSV if it exists) for PreDepth, Shadow ×N and Forward in Direct vs Indirect, at the same cameras. Also the CPU record time of the frame. Report the numbers whatever they are. With Sponza the GPU gain will be small; the clear difference is on the CPU side and in the draw count.
- Short summary: design, files touched, numbers, TODOs (dirty tracking, RenderGraph buffer tracking, per-pipeline buckets if they didn't apply).

### Out of scope

GPU culling, compute writing the args, meshlets, Bistro (that is T5), sharing instance data with the path tracer's RayTracingInstanceData.

## Result

Done. `GPUInstanceData` + per-frame instance/args buffers + `DrawIndexedIndirect` (with the Direct/Indirect toggle) are in place across PreDepth, Shadow and Forward. See [`docs/architecture/gpu-driven-pipeline.md`](../../architecture/gpu-driven-pipeline.md) ("Geometry data" table) for how this fits into the current pipeline, and [`docs/tasks/done/T5-bistro-baseline.md`](T5-bistro-baseline.md) for the measured Direct vs Indirect baseline this task's toggle made possible.
