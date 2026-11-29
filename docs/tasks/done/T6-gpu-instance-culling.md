# T6 — HybridDeferredSceneRenderer skeleton + RenderGraph buffer tracking + GPU instance frustum culling + DrawIndexedIndirectCount

## Spec

Task T6 opens week 2 of the GPU-driven plan. The GPU decides which instances are drawn: a compute pass culls each instance against the view frustum (camera + every shadow cascade), writes compacted indirect args plus a count, and PreDepth/Shadow/Forward consume them with `DrawIndexedIndirectCount`. Meshlets are NOT part of this task (that is T7). Follow CLAUDE.md: small, compilable steps, a thin RHI, no raw Vulkan above the RHI.

### v2 adjustments (2026-11-23) — read first; they override the rest where they conflict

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

### Precondition

T5 has to be closed, or at least its benchmark (`--benchmark`, 4 cameras, CSV) has to work. Without it T6 cannot be measured. If the benchmark is not done yet, stop and say so.

### Context (already verified in the code)

- `RenderScene`:
  - Instances are ordered into 4 contiguous buckets: `GetRasterBucketIndex(masked, twoSided)`, with `RasterDrawRange { FirstInstance, Count, StreamOffset, TriangleCount }`.
  - `BuildIndirectArgs(frameIndex)` fills, from the CPU, one `IndirectDrawCommand` per instance with `firstInstance = instanceIndex`. These go into host-visible per-frame buffers.
  - `GPUInstanceData` is 160 B (World, Normal, WorldBoundingSphere, MaterialIndex, VertexOffset, FirstIndex, IndexCount) and has no free space.
- RHI: `DrawIndexedIndirect` and `DrawIndexedIndirectCount` exist; `IndirectBufferUsage` exists. `ComputeCommandList` only has BindPipeline/BindDescriptorSets/SetPushConstants/Dispatch.
- **RenderGraph only tracks textures** (`RGTextureHandle`, `RGAccessKind` = ReadTexture/WriteColor/WriteDepth/ReadWriteStorageImage; barriers through `Image::InsertImageMemoryBarrier`). There are no buffers in the graph.
- Forward: 4 pipelines per pass (opaque/masked × back/none), shadow cascades with their own LightViewProjection.

### Design

#### 1. Buffers in the RenderGraph

- `RGBufferHandle` (same pattern as `RGTextureHandle`).
- `RenderGraph::ImportBuffer(Handle<GPUBuffer>, const char* name, RGAccessState initialAccess)`.
- New builder accesses:
  - `ReadBuffer(handle, stages)` → SHADER_READ.
  - `WriteBuffer(handle, stages)` / `ReadWriteBuffer(handle, stages)` → SHADER_WRITE (| READ).
  - `ReadIndirectArgs(handle)` → stage DRAW_INDIRECT, access INDIRECT_COMMAND_READ.
  - `WriteTransfer(handle)` → stage TRANSFER, access TRANSFER_WRITE (for vkCmdFillBuffer).
- Barriers: the same per-resource access-history logic as textures, emitting a buffer memory barrier (whole range) through a new RHI method `CommandListBase::InsertBufferBarrier(...)`. Vulkan must not leak into the graph's public API.
- `ComputeCommandList::FillBuffer(Handle<GPUBuffer>, offset, size, value)`.
- Update `docs/architecture/render-graph.md` with a section on buffers.
- Validate with a trivial test: a compute pass that writes a buffer and a graphics pass that reads it as indirect args. Synchronization validation must be clean.

#### 2. Views

- `CullView { mat4 ViewProjection; vec4 FrustumPlanes[6]; uint Flags; }`: view 0 = main camera, views 1..N = shadow cascades. Store it in a small per-frame buffer.
- For cascades (orthographic directional light): **do not cull against the near plane** (or push it back towards the light). Casters between the light and the cascade must still cast shadows. Without this, shadows get lost.
- Planes are extracted from the ViewProjection (Gribb–Hartmann), normalised. Test: sphere against planes (`dot(n, c) + d < -r` ⇒ culled).

#### 3. Culling pass (compute)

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

#### 4. Consumption

- Each pass/bucket: `DrawIndexedIndirectCount(args[view], regionOffset(bucket), count[view], countOffset(view, bucket), maxDraw = range.Count)`.
- Shadow uses its cascade's view, PreDepth and Forward use view 0.

#### 5. Modes and debug (ImGui, also accepted by `--benchmark`)

- `Culling: Off (T4 CPU args) / GPU`. The T4 path stays as the baseline.
- `Compaction: Compact / ZeroInstance`. ZeroInstance does not compact: each instance writes its fixed slot with `instanceCount = 0` if culled, and the draw uses `DrawIndexedIndirect` over the whole range. It is deterministic and serves for validation and for measuring the cost of compaction.
- **Freeze culling view**: freezes view 0's frustum while you move the camera. Draw the frozen frustum as lines if that is cheap. It is the visual proof that culling works.
- Stats: copy the counts to a host-visible readback buffer and read them with 1–2 frames of latency. Show them in ImGui (visible instances per view and bucket, culled %), and in the benchmark CSV: `instances_visible`, `triangles_submitted` = the sum of IndexCount/3 over visible instances. That sum needs a second atomic counter of triangles per view; add it to the same count buffer.

### Steps (compile and test after each one)

1. Buffers in the RenderGraph + `InsertBufferBarrier` + `FillBuffer` + the trivial test. No changes to rendering. **Check: identical image, validation clean.**
2. CullViews + the culling pass in `ZeroInstance` mode (deterministic) consumed with `DrawIndexedIndirect`. **Check: identical image when nothing is outside the frustum; with Freeze, what falls outside disappears; shadows don't lose casters.**
3. `Compact` mode + `DrawIndexedIndirectCount` + stats readback. **Check: same image as ZeroInstance (see the risk about order), visible counts consistent.**
4. Benchmark: add the `culling` and `compaction` columns, and run 4 cameras × {Off, GPU-Compact, GPU-ZeroInstance} × 3 runs.

### Acceptance criteria

- Identical image with Culling Off vs GPU, at the 4 cameras (screenshot diff). Shadows identical, including casters outside the camera frustum.
- Synchronization validation clean on Bistro.
- Numbers per camera:
  - Visible instances and triangles submitted (main view and per cascade).
  - GPU time of `InstanceCull` (it should be very small; report it as is).
  - PreDepth/Shadow/Forward with Off vs GPU.
- Write `docs/benchmarks/instance-culling.md` with the table and 3–5 lines of interpretation. Note it in particular if the camera "street looking at the façade" barely improves: frustum culling does not remove the hidden interior; that is the job of the HZB in week 3, and it is the argument of the write-up.

### Known risks

- **Draw order**: with Compact, atomics change the order between frames. Opaque goes through PreDepth (Less) and then Forward (LessOrEqual), so coplanar surfaces from different instances may flicker. If it shows up, document it and use ZeroInstance as the reference. Do not try to fix it with sorting in this task.
- Cascade culling without the near-plane fix leaves holes in the shadows: check it explicitly.
- Instances with an incorrect bounding sphere (scale or non-uniform transform): check that the radius scales by the largest scale axis.

### Out of scope

Meshlets and cone culling (T7), HZB/occlusion (week 3), GPU-side instance-buffer updates, LOD, culling for the path tracer.

## Progress

### Step 1 — Buffer tracking in the RenderGraph

The formal technical writeup for this feature is in [`docs/architecture/render-graph.md`](../../architecture/render-graph.md) ("Buffers" section). Summary of what was done, why, and what it fixed.

`RenderGraph` could previously only track textures — it had no concept of a "buffer", so it couldn't know that a compute pass wrote one and a later render pass needed to read it, and therefore couldn't insert the right barrier between the two. Step 1 teaches the RenderGraph to track buffers the same way it already tracked textures. Without this, Step 2 (the real culling) would be either incorrect (no barriers, corruption/race conditions) or would need hand-written barriers everywhere, breaking the idea that the RenderGraph owns that.

What was implemented:

- **`RGBufferHandle`**: the buffer equivalent of `RGTextureHandle`.
- **5 new access kinds** (`RGAccessKind`) for buffers, analogous to the texture ones:
  - `ReadBuffer` / `WriteBuffer` / `ReadWriteBuffer` — generic shader read/write.
  - `ReadIndirectArgs` — read as indirect draw arguments (what `DrawIndexedIndirectCount` uses in Step 2).
  - `WriteTransfer` — write via `vkCmdFillBuffer` (to zero counters at the start of the frame).
- **`RenderGraph::ImportBuffer(...)`**: lets a buffer created outside the graph enter the tracking system, same as `ImportImage` already did for textures.
- **`CommandListBase::InsertBufferBarrier(...)`**: the RHI piece that actually inserts the Vulkan barrier (`VkBufferMemoryBarrier`) for a buffer — the equivalent of `Image::InsertImageMemoryBarrier`, but without `VkImageLayout` since a buffer has none.
- **`ComputeCommandList::FillBuffer(...)`**: wrapper for `vkCmdFillBuffer`, needed to zero culling counters every frame (used by Step 2).
- A temporary validation test (since removed): a compute pass writing a buffer and a graphics pass reading it as `ReadIndirectArgs` in the same frame, to confirm in practice that the graph inserts the right barrier and Vulkan does not complain.

All of this lives in parallel to the texture path (not merged into one code path) deliberately: textures and buffers have different rules (layouts, barrier formats), and merging the two paths would have made the code harder to reason about to save little duplication. This follows CLAUDE.md's guidance against introducing abstractions "because they look cleaner" without a concrete need.

**The real bug found** (and much of this session's time): running the validation test, the engine **crashed with no error message**, in Debug or console.

**Root cause**: in `RenderGraph::Execute()`, when several consecutive graphics passes share the same rendering scope (the same Vulkan `vkCmdBeginRendering`/`vkCmdEndRendering` — the "logical pass vs. RHI rendering scope" distinction from CLAUDE.md), the code building that info iterated *all* of those passes' accesses and did `m_Resources[access.Resource.Index]` **without first checking whether that access was a buffer or a texture access**. A buffer access never fills `access.Resource` (it uses `access.BufferResource`), so that index stayed at an invalid value (`UINT32_MAX`), which is an out-of-range access on a `std::vector` — undefined behaviour, which manifested as a silent crash.

This wasn't noticed earlier because the project has two assert macros (`ASSERT` and `CORE_ASSERT`) and the one used at those sites (`CORE_ASSERT`) had its log commented out with a `/* ... */` block comment, which the preprocessor strips *before* the macro expands — i.e. the assert only did `__debugbreak()` with no logging, so it never surfaced the problem.

**Why it mattered to fix now rather than later**: this bug would have surfaced sooner or later as soon as any pass mixed buffer and texture accesses in the same rendering scope — exactly what Step 2 needs (Forward reads an indirect-args buffer *and* writes SceneColor/SceneDepth in the same scope). Finding and fixing it in Step 1, with a minimal test, kept it from showing up later mixed in with the real culling code, where it would have been much harder to diagnose.

**The fix**: move `m_Resources[access.Resource.Index]` inside each `if`/`else if` branch that corresponds to a texture access type, instead of doing it once before both `if`s. That way a buffer access simply doesn't enter either branch and never touches `m_Resources` with an invalid index.

What stayed, what was cleaned up: the bug is permanently fixed in `RenderGraph.cpp`. The temporary validation test (the self-test buffer, the compute pass that filled it, the extra `DrawIndexedIndirect` in Forward) was removed entirely from `HybridDeferredSceneRenderer.h/.cpp` once the system was confirmed working — it does not remain as a permanent feature since it serves no purpose in the real renderer. All temporary diagnostic logging was reverted. `docs/architecture/render-graph.md` was updated with a full "Buffers" section (types, motivation, the 5 `RGAccessKind`s, and an explicit note documenting the bug class found above, so it doesn't repeat at a future call site). Validated with clean Debug and Release builds (0 warnings) and a full Release benchmark run (camera × submission-mode sweep) with no new Vulkan validation errors.

### Steps 2, 3 and 4

Technical summary with real code/API examples (not pseudocode) of what was implemented in each step and why, continuing from Step 1 above. The results/benchmark write-up is in [`docs/benchmarks/instance-culling.md`](../../benchmarks/instance-culling.md) — this section is about *what was built and why*, not the numbers.

#### Step 2 — `CullView` + compute pass in `ZeroInstance` mode + `DrawIndexedIndirect`

The CPU stopped deciding which instances get drawn. Instead, a compute shader (`InstanceCull.comp`) runs **once per (instance, view)** — view 0 is the main camera, views 1..N are the shadow cascades — and decides whether each instance falls inside that view's frustum.

`ZeroInstance` is the simplest possible mode: **every instance always writes its own fixed slot** in the indirect draw-args buffer, visible or not. If culled, it writes `InstanceCount = 0` (that draw command draws nothing but still occupies its slot). There is no compaction or atomics to decide *where* to write — only to decide *whether* to count. It is deliberately the first step: deterministic, easy to validate against the CPU, and a reference before adding the complexity of compaction (Step 3).

The view (frustum) — `CullView` and `BuildCullView`:

```cpp
// Renderer/Culling/InstanceCulling.h
struct CullView
{
    glm::mat4 ViewProjection = glm::mat4(1.0f);
    glm::vec4 FrustumPlanes[6]{};
    uint32_t Flags = CullView_None;
    uint32_t Padding[3]{}; // std430 forces a 16-byte stride per mat4/vec4
};
static_assert(sizeof(CullView) == 176, "CullView must match Common/CullView.glsl's std430 layout");
```

The 6 planes are extracted from the combined view-projection matrix using Gribb-Hartmann (summing/subtracting rows), normalised so that `dot(plane.xyz, point) + plane.w` is a point's signed distance to the plane:

```cpp
// Renderer/Culling/InstanceCulling.cpp
glm::vec4 planes[6] = {
    rowW + rowX, rowW - rowX,  // Left, Right
    rowW + rowY, rowW - rowY,  // Bottom, Top
    rowW + rowZ, rowW - rowZ,  // Near, Far
};
```

Shadow cascades need to **not cull against the near plane**: a caster between the light and the cascade must keep casting a shadow even though it is "behind" that cascade from the light's point of view. That's what the `CullView_SkipNearPlane` flag is for, which the shader respects explicitly instead of relying only on `ComputeShadowCascades`'s push-back.

The shader, `ZeroInstance` mode:

```glsl
// Resources/Shaders/Culling/InstanceCull.comp
if (!culled)
{
    uint slot = atomicAdd(Cull.OutCounts.Values[viewIndex * RASTER_BUCKET_COUNT + bucket], 1u);
    atomicAdd(Cull.OutCounts.Values[Cull.ViewCount * RASTER_BUCKET_COUNT + viewIndex * RASTER_BUCKET_COUNT + bucket], instance.IndexCount / 3u);
    // ... (the compacted write goes here in Compact mode, see Step 3)
}

if (Cull.CompactMode == 0u)
{
    // ZeroInstance: every instance writes its own fixed slot.
    command.InstanceCount = culled ? 0u : 1u;
    Cull.OutArgs.Values[viewIndex * Cull.InstanceCount + instanceIndex] = command;
}
```

The `atomicAdd` on `OutCounts` runs in **both** modes — in `ZeroInstance` its return value isn't used to decide where to write (that's exclusive to Compact), but the resulting counter already serves the Step 3/4 stats with no extra code.

New API (`InstanceCulling`):

```cpp
class InstanceCulling
{
public:
    void UploadViews(uint32_t frameIndex, std::span<const CullView> views);
    void EnsureArgsCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t instanceCount);
    void Dispatch(ComputeCommandList& compute, uint32_t frameIndex,
        uint64_t instanceBufferAddress, uint32_t instanceCount, uint32_t viewCount,
        CullCompactionMode compactionMode,
        const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges) const;
    Handle<GPUBuffer> GetArgsBuffer(uint32_t frameIndex) const;
    static uint64_t GetViewByteOffset(uint32_t view, uint32_t instanceCount);
};
```

It's a class (not free functions) because it has real state with its own lifetime: the compute pipeline and the per-frame-in-flight buffers — consistent with CLAUDE.md section 3 (persistent objects only when there is real identity/state/lifetime).

Consumption — `DrawIndexedIndirect` reuses the same pass function Forward already used (CLAUDE.md: reuse pass functions, don't copy them):

```cpp
// Renderer/SceneRenderer/Forward/Passes/PreDepthPass.cpp
if (parameters.UseIndirect)
{
    if (parameters.UseIndirectCount)
        commandList.ExecuteDrawIndirectCount(...);   // Step 3, see below
    else
        commandList.ExecuteDrawIndirect(drawArea, parameters.IndirectArgs,
            parameters.IndirectDrawCount, parameters.IndirectByteOffset);
}
```

In Step 2, `UseIndirectCount` is always `false`: the indirect draw draws the **full range** of each bucket (`IndirectDrawCount = range.Count`), trusting that culled slots have `InstanceCount = 0`.

**Acceptance check**: identical image to Culling Off when nothing is outside the frustum; with "Freeze culling view" active, what leaves the frustum disappears; shadows don't lose casters.

#### Step 3 — `Compact` mode + `DrawIndexedIndirectCount` + stats readback

`ZeroInstance` still touches (with `InstanceCount = 0`) one slot per instance, visible or not — the GPU still "touches" every draw command even when it draws nothing. `Compact` goes one step further: **only visible instances write**, to a slot allocated atomically within their bucket's region. The args buffer ends up compacted (no gaps) and is consumed with `vkCmdDrawIndexedIndirectCount`, which reads from the GPU how many compacted draws there are — without the CPU ever needing to know.

This is cheaper in theory (fewer real draws emitted), but introduces risks that are documented deliberately and not resolved in this task:

- **Draw-order flicker.** The write order of the atomics changes between frames, so coplanar surfaces from different instances can flicker. `ZeroInstance` stays as the deterministic reference for comparison.
- **Compact measured worse live, not just equal.** The 3-camera benchmark (`docs/benchmarks/instance-culling.md`) shows `ZeroInstance` and `Compact` as statistically indistinguishable, but toggling live in the editor (outside the benchmark) does show a real FPS drop with `Compact`. Most likely cause: the write pattern into `OutArgs`. `ZeroInstance` writes to an address that is a direct function of the thread index (`viewIndex * InstanceCount + instanceIndex`) — consecutive threads write to consecutive memory (coalesced). `Compact` writes to `BucketFirstInstance[bucket] + slot`, where `slot` is the value `atomicAdd` returned — it depends on thread arrival order at the atomic, not the thread index, so the write is scattered, more expensive for the GPU. There is also a real data dependency: the write address can't be computed until the atomic returns `slot`, while in `ZeroInstance` the address is already known ahead of time. Not yet confirmed with an Nsight/PIX capture — pending if a hard number is wanted instead of the live-toggle observation.
- **The shader has a lot of branching and redundant work left to clean up.** `InstanceCull.comp` loops over the 4 buckets with a `for` + `if` per invocation to find its own (lines 64-72) instead of deriving it branchlessly; it fills all 5 fields of `command` (`IndexCount`/`InstanceCount`/`FirstIndex`/`VertexOffset`/`FirstInstance`) even when the instance is culled and that `command` is never written anywhere; and it repeats both `CompactMode` branches once per instance instead of splitting them into separate pipelines/dispatches. Neither mode needs both at once — pending cleanup, not yet measured how much each costs separately.

The shader, `Compact` mode:

```glsl
// Resources/Shaders/Culling/InstanceCull.comp
if (!culled)
{
    uint slot = atomicAdd(Cull.OutCounts.Values[viewIndex * RASTER_BUCKET_COUNT + bucket], 1u);
    atomicAdd(Cull.OutCounts.Values[Cull.ViewCount * RASTER_BUCKET_COUNT + viewIndex * RASTER_BUCKET_COUNT + bucket], instance.IndexCount / 3u);
    if (Cull.CompactMode != 0u)
    {
        // The atomic's return value IS the compacted slot within the
        // bucket's region.
        uint writeIndex = Cull.BucketFirstInstance[bucket] + slot;
        Cull.OutArgs.Values[viewIndex * Cull.InstanceCount + writeIndex] = command;
    }
}
```

It's the same `atomicAdd` that already ran in Step 2 (there it only fed the stats); in Compact, its return value also becomes the write address. No second counter is needed.

The counts buffer serves a double purpose: `EnsureCountCapacity` reserves two contiguous regions of the same size in one buffer — the first is what `DrawIndexedIndirectCount` reads on the GPU (visible-instance count per view/bucket); the second, immediately after, is CPU-readback-only (triangle stats, see Step 4):

```cpp
// Renderer/Culling/InstanceCulling.cpp
// Two regions: visible-instance counters (what DrawIndexedIndirectCount
// reads) followed by visible-triangle counters (CPU-readback only, see
// ReadVisibleCounts).
const uint32_t byteSize = viewCount * RasterBucketCount * 2 * sizeof(uint32_t);
countSpec.Usage = GPUBufferUsage::IndirectBufferUsage; // requires INDIRECT_BUFFER_BIT
```

Consumption — `DrawIndexedIndirectCount`:

```cpp
// Renderer/SceneRenderer/Forward/Passes/PreDepthPass.cpp
if (parameters.UseIndirectCount)
    commandList.ExecuteDrawIndirectCount(drawArea, parameters.IndirectArgs, parameters.IndirectByteOffset,
        parameters.IndirectCount, parameters.IndirectCountByteOffset, parameters.IndirectDrawCount);
```

`parameters.IndirectCount`/`IndirectCountByteOffset` come from `InstanceCulling::GetCountByteOffset(view, bucket)` — the same buffer the compute shader just filled with atomics, with the CPU never reading it to decide the draw. `IndirectDrawCount` stays `range.Count` as the cap (Vulkan's `maxDrawCount`).

New API:

```cpp
void EnsureCountCapacity(uint32_t frameIndex, uint32_t viewCount);
void ClearCounts(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;
void CopyCountsToReadback(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;
std::span<const uint32_t> ReadVisibleCounts(uint32_t frameIndex, uint32_t viewCount) const;
static uint64_t GetCountByteOffset(uint32_t view, uint32_t bucket);
```

`ClearCounts` runs in a separate `CullClear` pass (before `InstanceCull`), because zeroing counters is a `vkCmdFillBuffer` (`WriteTransfer`), a different access kind than the `ReadWriteBuffer` the culling dispatch uses — the `RenderGraph` needs to declare both separately to insert the right barrier between them.

**Acceptance check**: same image as `ZeroInstance` (except for the already-documented order risk), consistent visible counts.

#### Step 4 — Benchmark: `culling`/`compaction` columns + two bugs found

The benchmark (`BenchmarkPanel`) already swept Forward between Direct/Indirect. For Hybrid, the sweep is different — three submodes instead of two, with Indirect submission fixed (GPU culling requires it):

```cpp
// Cerberus-Editor/src/Panels/BenchmarkPanel.h
enum class HybridCullingSubmode { Off, ZeroInstance, Compact };
```

```cpp
// Cerberus-Editor/src/Panels/BenchmarkPanel.cpp — EndFrame()
if (m_HybridCullingSubmode == HybridCullingSubmode::Off)
    m_HybridCullingSubmode = HybridCullingSubmode::ZeroInstance;
else if (m_HybridCullingSubmode == HybridCullingSubmode::ZeroInstance)
    m_HybridCullingSubmode = HybridCullingSubmode::Compact;
else
{
    m_HybridCullingSubmode = HybridCullingSubmode::Off;
    ++m_CurrentCameraIndex; // only advances camera here
}
```

Each CSV row now carries two new columns, independent of `mode` (fixed to `"Indirect"` for Hybrid throughout the sweep):

```cpp
// CSVRow
std::string Culling;    // "Off" / "GPU"
std::string Compaction; // "" / "ZeroInstance" / "Compact"
```

```cpp
// WriteCSV() — schema_version bumped 3 -> 4
out << "camera,pass,type,mean_ms,...,submitted_instances,submitted_triangles,culling,compaction\n";
```

And the pre-existing `submitted_instances`/`submitted_triangles` columns (previously always equal to the CPU's full range) now report the **real post-culling number** when the run uses GPU culling:

```cpp
// Renderer/SceneRenderer/Hybrid/HybridDeferredSceneRenderer.cpp
void HybridDeferredSceneRenderer::GetSubmittedGeometry(
    bool useGPUCulling, uint32_t view, uint32_t bucket, const RasterDrawRange& range,
    uint32_t& outInstances, uint32_t& outTriangles) const
{
    if (useGPUCulling && !m_CullStatsCache.empty())
    {
        outInstances = m_CullStatsCache[view * RasterBucketCount + bucket];
        outTriangles = m_CullStatsCache[m_CullStatsViewCount * RasterBucketCount + view * RasterBucketCount + bucket];
        return;
    }
    outInstances = range.Count;      // without GPU culling: the CPU's full range
    outTriangles = range.TriangleCount;
}
```

`m_CullStatsCache` is exactly what `InstanceCulling::ReadVisibleCounts` returns — the stats readback Step 3 built, read once per frame in ImGui and reused here for the benchmark.

**Bug #1 — the readback pass culled itself.** Running the benchmark with GPU culling, `submitted_instances`/`submitted_triangles` always came out 0, even though the image visibly showed culling working. Root cause: `RenderGraph::Compile()` decided which passes to keep via a backward search from "roots" — and until this point, a pass was only a root if it **wrote** something. The `InstanceCullReadback` pass (the GPU→CPU `vkCmdCopyBuffer` feeding `ReadVisibleCounts`) only **reads** a buffer (`ReadTransfer`); it never writes anything the graph tracks. Result: nothing "depended" on it per the reachability algorithm, so it was marked unreached and culled — its `vkCmdCopyBuffer` simply never got recorded, leaving the readback buffer with whatever it had before (typically zero, having never been written). Fix — any pass with no write accesses also becomes an unconditional root, not just the ones that write:

```cpp
// Renderer/RenderGraph/RenderGraph.cpp — Compile()
// A pass is a root -- always kept, never culled -- if:
//  - it writes something; or
//  - it has NO write accesses at all. Nothing can "depend" on a pure
//    reader (DependsOnPasses only points from a pass to its own
//    prerequisites, never the reverse), so the backward walk would
//    never reach it -- it would always be culled incorrectly. Its only
//    reason to exist is an external side effect the graph doesn't
//    track (e.g. InstanceCullReadback's GPU->CPU copy, into a host
//    buffer that is never an imported resource).
std::vector<bool> kept(passCount, m_PassCullingEnabled ? false : true);
if (m_PassCullingEnabled)
{
    for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
    {
        kept[passIndex] = true;
        toVisit.push_back(passIndex);
    }
    // ... backward walk unchanged
}
```

Why it matters to document well: today this is a no-op (no pass is actually culled yet, since the graph has no transient resources of its own), but as soon as one exists, any other read-only pass with an external effect (another readback, a debug `vkCmdCopyBuffer`, ...) would fall into the same hole if the general rule hadn't been fixed.

**Bug #2 — readback memory not invalidated before reading it.** Fixing bug #1 wasn't enough for the numbers to come out right — they were still 0 (or garbage), even though the `vkCmdCopyBuffer` was now being recorded. Root cause: the readback buffer uses `VMA_MEMORY_USAGE_GPU_TO_CPU` — host-visible, but not necessarily host-coherent. Waiting on the frame-in-flight fence guarantees the GPU copy is done in GPU memory, but not that those bytes are already visible to a CPU `memcpy` over the mapped pointer: without explicitly invalidating the range, the CPU can keep seeing an old cached copy (usually all zeros). Fix:

```cpp
// Renderer/Memory/ResourceAllocator.h/.cpp — new method
void ResourceAllocator::InvalidateMemory(VmaAllocation allocation, VkDeviceSize offset, VkDeviceSize size)
{
    vmaInvalidateAllocation(s_Data->Allocator, allocation, offset, size);
}
```

```cpp
// Renderer/Culling/InstanceCulling.cpp — ReadVisibleCounts()
uint8_t* source = allocator.MapMemory<uint8_t>(readbackBuffer->Allocation);
// The GPU_TO_CPU heap is host-visible but not necessarily host-coherent --
// without this the CPU can read stale data (typically all zeros) even
// though the GPU copy has already finished.
allocator.InvalidateMemory(readbackBuffer->Allocation, 0, slotCount * sizeof(uint32_t));
std::memcpy(m_VisibleCountsScratch.data(), source, slotCount * sizeof(uint32_t));
```

Both bugs were diagnosed by adding temporary logging (`[T6-DIAG] frameIndex=... empty=... [0..3]=...`) and running the `--benchmark` CLI directly until real, consistent counts appeared; the logging was fully removed once each fix was confirmed (no trace left in the final code).

**Result**: with both bugs fixed, the benchmark ran 4 cameras × {Off, GPU-ZeroInstance, GPU-Compact} × 3 runs in Release, with real counts per view/bucket and GPU times per pass. The full analysis (tables, interpretation, the note that the improvement comes from cascade 0 and not the main view) is in [`docs/benchmarks/instance-culling.md`](../../benchmarks/instance-culling.md).

T6 (GPU instance frustum culling) is closed. Explicitly out of scope (per the task doc): meshlets and cone culling (T7), HZB/occlusion (week 3), LOD, culling for the path tracer. Re-validation of its numbers (near-plane convention bug) happened in T7 step 0 — see [`docs/tasks/T7-meshlets.md`](../T7-meshlets.md).

### Aside (not part of T6): mesh-import bugs found while adding overhead to the benchmark scene

While adding Stanford meshes (Bunny/Dragon/Happy Buddha) to the Bistro scene to generate more geometry load, two import bugs unrelated to culling turned up, worth recording as permanent engine fixes:

**Vertex explosion from `aiProcess_GenNormals`**: raw Stanford PLY meshes have no normals of their own. `aiProcess_GenNormals` (flat normals, one vertex copy per face) multiplied Dragon from 437,645 to ~2.6M vertices, exhausting `GeometryPool`'s fixed budget (intentional, see `docs/tasks/done/T3-geometry-pool.md`) and causing a silent crash via `CORE_ASSERT` → `__debugbreak()`.

```cpp
// Asset/Assets/MeshAsset.cpp — GetMeshImportFlags()
uint32_t flags =
    aiProcess_CalcTangentSpace |
    aiProcess_Triangulate |
    aiProcess_SortByPType |
    aiProcess_GenSmoothNormals |   // before: aiProcess_GenNormals
    aiProcess_GenUVCoords |
    aiProcess_JoinIdenticalVertices |
    aiProcess_ValidateDataStructure;
```

`aiProcess_GenSmoothNormals` computes one normal per original vertex (averaged across adjacent faces) instead of duplicating vertices per face — this avoids the multiplication entirely for any source without its own normals.

**Stale `MeshSource` handle**: Happy Buddha's `.cmesh` pointed at a `MeshSource` handle (`5580375068599813949`) that didn't exist in `AssetRegistry.cregistry` — the real registered handle for that `.ply` was a different one (`11990747204907236876`). Fixed directly in the `.cmesh` (a local, non-versioned file).

## Result

Done. `HybridDeferredSceneRenderer` has a working GPU instance-culling path (frustum, both `ZeroInstance` and `Compact` modes) consumed via `DrawIndexedIndirectCount`, with the RenderGraph now tracking buffers. Results and benchmark numbers are in [`docs/benchmarks/instance-culling.md`](../../benchmarks/instance-culling.md). A near-plane convention bug found afterwards (OpenGL vs Vulkan clip-space) was fixed during T7 step 0's validation pass — see [`docs/tasks/T7-meshlets.md`](../T7-meshlets.md).
