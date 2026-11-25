# T6 — HybridDeferredSceneRenderer skeleton + RenderGraph buffer tracking + GPU instance frustum culling + DrawIndexedIndirectCount

Task T6 opens week 2 of the GPU-driven plan. The GPU decides which instances are drawn: a compute pass culls each instance against the view frustum (camera + every shadow cascade), writes compacted indirect args plus a count, and PreDepth/Shadow/Forward consume them with `DrawIndexedIndirectCount`. Meshlets are NOT part of this task (that is T7). Follow CLAUDE.md: small, compilable steps, a thin RHI, no raw Vulkan above the RHI.

## v2 adjustments (2026-11-23) — read first; they override the rest where they conflict

Planning decision: **ForwardSceneRenderer is frozen as the baseline** once T5 is done (CPU args + Direct/Indirect + CSM). From now on, all GPU-driven work goes into a new **`HybridDeferredSceneRenderer`**, which is the renderer that will evolve until the end of the project.

- **Step 0 (new, before step 1):** create `Renderer/SceneRenderer/Hybrid/HybridDeferredSceneRenderer.{h,cpp}`, registered in `SceneRendererType` and selectable in the editor and in `--benchmark`.
  - It starts as a functional copy of Forward's frame: PreDepth, Shadow cascades, Sky, Forward shading and Composite. **Reuse the pass functions** (`RenderXPass(commandList, params)`, as CLAUDE.md requires); do not copy-paste their bodies. If any pass helper lives inside ForwardSceneRenderer.cpp, move it to a shared file without changing its behaviour.
  - It uses the same RenderScene (GeometryPool, GPUInstanceData, buckets).
  - **Check:** the Hybrid image is identical to Forward's, and the benchmark lists both renderers.
- **Where the T6 code lives:**
  - RenderGraph buffers and the RHI (`InsertBufferBarrier`, `FillBuffer`) are shared, as before.
  - The CullView buffer and the culling pass go into a reusable module (`Renderer/Culling/InstanceCulling.{h,cpp}`: data + functions, no inheritance) that any SceneRenderer can call.
  - **Only Hybrid consumes it.** Forward is not touched (beyond what is strictly needed to compile), so it stays as the CPU-args baseline.
- Wherever this document says "PreDepth/Shadow/Forward", read "the Hybrid's PreDepth/Shadow/Forward".
- The `Culling: Off / GPU` toggle lives in Hybrid. "Off" uses the T4 CPU args, so we get an internal A/B, plus the Forward vs Hybrid comparison in the benchmark.

## Precondition

T5 has to be closed, or at least its benchmark (`--benchmark`, 4 cameras, CSV) has to work. Without it T6 cannot be measured. If the benchmark is not done yet, stop and say so.

## Context (already verified in the code)

- `RenderScene`:
  - Instances are ordered into 4 contiguous buckets: `GetRasterBucketIndex(masked, twoSided)`, with `RasterDrawRange { FirstInstance, Count, StreamOffset, TriangleCount }`.
  - `BuildIndirectArgs(frameIndex)` fills, from the CPU, one `IndirectDrawCommand` per instance with `firstInstance = instanceIndex`. These go into host-visible per-frame buffers.
  - `GPUInstanceData` is 160 B (World, Normal, WorldBoundingSphere, MaterialIndex, VertexOffset, FirstIndex, IndexCount) and has no free space.
- RHI: `DrawIndexedIndirect` and `DrawIndexedIndirectCount` exist; `IndirectBufferUsage` exists. `ComputeCommandList` only has BindPipeline/BindDescriptorSets/SetPushConstants/Dispatch.
- **RenderGraph only tracks textures** (`RGTextureHandle`, `RGAccessKind` = ReadTexture/WriteColor/WriteDepth/ReadWriteStorageImage; barriers through `Image::InsertImageMemoryBarrier`). There are no buffers in the graph.
- Forward: 4 pipelines per pass (opaque/masked × back/none), shadow cascades with their own LightViewProjection.

## Design

### 1. Buffers in the RenderGraph

- `RGBufferHandle` (same pattern as `RGTextureHandle`).
- `RenderGraph::ImportBuffer(Handle<GPUBuffer>, const char* name, RGAccessState initialAccess)`.
- New builder accesses:
  - `ReadBuffer(handle, stages)` → SHADER_READ.
  - `WriteBuffer(handle, stages)` / `ReadWriteBuffer(handle, stages)` → SHADER_WRITE (| READ).
  - `ReadIndirectArgs(handle)` → stage DRAW_INDIRECT, access INDIRECT_COMMAND_READ.
  - `WriteTransfer(handle)` → stage TRANSFER, access TRANSFER_WRITE (for vkCmdFillBuffer).
- Barriers: the same per-resource access-history logic as textures, emitting a buffer memory barrier (whole range) through a new RHI method `CommandListBase::InsertBufferBarrier(...)`. Vulkan must not leak into the graph's public API.
- `ComputeCommandList::FillBuffer(Handle<GPUBuffer>, offset, size, value)`.
- Update `docs/RenderGraph.md` with a section on buffers.
- Validate with a trivial test: a compute pass that writes a buffer and a graphics pass that reads it as indirect args. Synchronization validation must be clean.

### 2. Views

- `CullView { mat4 ViewProjection; vec4 FrustumPlanes[6]; uint Flags; }`: view 0 = main camera, views 1..N = shadow cascades. Store it in a small per-frame buffer.
- For cascades (orthographic directional light): **do not cull against the near plane** (or push it back towards the light). Casters between the light and the cascade must still cast shadows. Without this, shadows get lost.
- Planes are extracted from the ViewProjection (Gribb–Hartmann), normalised. Test: sphere against planes (`dot(n, c) + d < -r` ⇒ culled).

### 3. Culling pass (compute)

- Inputs:
  - Instance buffer (BDA or SSBO).
  - The CullView buffer.
  - The 4 bucket ranges (push constants: FirstInstance and Count per bucket, view count).
- 1 thread per instance (64 per group), loop over views. Better: 1 dispatch with `gl_GlobalInvocationID.y = view`.
- Output per view: an args buffer with the same layout as today (each bucket's region starts at `FirstInstance * sizeof(IndirectDrawCommand)` and holds up to `Count` commands), plus a count buffer `uint Count[views * 4]`.
- Compaction: `slot = atomicAdd(Count[view*4 + bucket], 1)`, then write the command to `regionBase(bucket) + slot` with `firstInstance = instanceIndex` (the T4 trick does not change).
- Resources:
  - Args and count buffers become device-local (`IndirectBufferUsage`), **one per frame in flight**. This avoids cross-frame WAR without further tracking; leave a comment explaining it.
  - The instance buffer stays host-written for now.
- Graph passes, in order:
  1. `CullClear`: FillBuffer of the counts to 0.
  2. `InstanceCull`: compute.
  3. PreDepth/Shadow/Forward declare `ReadIndirectArgs` on args and counts.

### 4. Consumption

- Each pass/bucket: `DrawIndexedIndirectCount(args[view], regionOffset(bucket), count[view], countOffset(view, bucket), maxDraw = range.Count)`.
- Shadow uses its cascade's view, PreDepth and Forward use view 0.

### 5. Modes and debug (ImGui, also accepted by `--benchmark`)

- `Culling: Off (T4 CPU args) / GPU`. The T4 path stays as the baseline.
- `Compaction: Compact / ZeroInstance`. ZeroInstance does not compact: each instance writes its fixed slot with `instanceCount = 0` if culled, and the draw uses `DrawIndexedIndirect` over the whole range. It is deterministic and serves for validation and for measuring the cost of compaction.
- **Freeze culling view**: freezes view 0's frustum while you move the camera. Draw the frozen frustum as lines if that is cheap. It is the visual proof that culling works.
- Stats: copy the counts to a host-visible readback buffer and read them with 1–2 frames of latency. Show them in ImGui (visible instances per view and bucket, culled %), and in the benchmark CSV: `instances_visible`, `triangles_submitted` = the sum of IndexCount/3 over visible instances. That sum needs a second atomic counter of triangles per view; add it to the same count buffer.

## Steps (compile and test after each one)

1. Buffers in the RenderGraph + `InsertBufferBarrier` + `FillBuffer` + the trivial test. No changes to rendering. **Check: identical image, validation clean.**
2. CullViews + the culling pass in `ZeroInstance` mode (deterministic) consumed with `DrawIndexedIndirect`. **Check: identical image when nothing is outside the frustum; with Freeze, what falls outside disappears; shadows don't lose casters.**
3. `Compact` mode + `DrawIndexedIndirectCount` + stats readback. **Check: same image as ZeroInstance (see the risk about order), visible counts consistent.**
4. Benchmark: add the `culling` and `compaction` columns, and run 4 cameras × {Off, GPU-Compact, GPU-ZeroInstance} × 3 runs.

## Acceptance criteria

- Identical image with Culling Off vs GPU, at the 4 cameras (screenshot diff). Shadows identical, including casters outside the camera frustum.
- Synchronization validation clean on Bistro.
- Numbers per camera:
  - Visible instances and triangles submitted (main view and per cascade).
  - GPU time of `InstanceCull` (it should be very small; report it as is).
  - PreDepth/Shadow/Forward with Off vs GPU.
- Write `docs/benchmarks/week2-instance-culling.md` with the table and 3–5 lines of interpretation. Note it in particular if the camera "street looking at the façade" barely improves: frustum culling does not remove the hidden interior; that is the job of the HZB in week 3, and it is the argument of the write-up.

## Known risks

- **Draw order**: with Compact, atomics change the order between frames. Opaque goes through PreDepth (Less) and then Forward (LessOrEqual), so coplanar surfaces from different instances may flicker. If it shows up, document it and use ZeroInstance as the reference. Do not try to fix it with sorting in this task.
- Cascade culling without the near-plane fix leaves holes in the shadows: check it explicitly.
- Instances with an incorrect bounding sphere (scale or non-uniform transform): check that the radius scales by the largest scale axis.

## Out of scope

Meshlets and cone culling (T7), HZB/occlusion (week 3), GPU-side instance-buffer updates, LOD, culling for the path tracer.
