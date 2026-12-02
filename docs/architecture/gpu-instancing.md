# GPU instancing

How Cerberus submits meshlets to the GPU, and why the design changed twice before landing here. Full history and acceptance criteria: `docs/tasks/T13-gpu-instancing.md`. Benchmark: `docs/benchmarks/gpu-instancing.md`.

## 1. Why there was no instancing (T4)

T4 gave every raster instance its own indirect command (`firstInstance = index`, `InstanceCount = 1`), sharing only the underlying geometry (`GeometryPool`'s vertex/index buffers) and per-instance data (`GPUInstanceData`, read via `gl_InstanceIndex`). Hardware instancing — one command drawing many copies — was never used: nothing grouped instances that could share a draw.

## 2. Why a submesh-merge grouping was tried and dropped

T13's first design (v1, superseded) gave matching instances `(MeshSource, Submesh)` a shared `StateBucketId`, cached a device-local group-template buffer, and ran a second compute pass (`Emit Instanced Draws`) to collapse visible instances of a group into one indirect command — the approach Unreal's `FInstanceCullingContext` uses for non-Nanite meshes.

Dropped after measuring it on Bistro: **zero grouping opportunity**, with or without material in the key (3655 instances, 3655 groups — every instance a distinct submesh of the scene's two FBX sources). The added machinery (per-frame `stable_sort`, the second dispatch, the template buffer) cost real CPU/GPU time for a win that never materializes on a scene like this. See `docs/tasks/T13-gpu-instancing.md`'s Step 1 Progress entry for the full comparison table against Unreal and Haar & Aaltonen 2015.

## 3. Why one command per meshlet was replaced by one instanced draw per (view, bucket)

T7 already made meshlets the one draw-indirect unit (`InstanceCull.comp` expanding each visible instance into its meshlets, "Draw by meshlet"), which removed the submesh-merge machinery entirely — no grouping key, no cached state. But it still emitted **one `IndirectDrawCommand` per visible meshlet**: on Bistro (52,124 + 15,497 meshlets) that is tens of thousands of commands per view, and the GPU front-end processes every one of them. No engine surveyed does this:

| Engine | How visible clusters are submitted |
|---|---|
| Ubisoft (Haar & Aaltonen 2015) | Instanced indirect draw, one per material |
| Frostbite (Wihlidal 2016) | Compute compacts surviving triangle indices, then a handful of MDI commands per bucket |
| Nanite (Karis 2021) | One indirect draw (or mesh/primitive shaders) over the whole cluster list; tiny triangles go to a compute software rasterizer |
| Bevy (0.14+) | One instanced, non-indexed draw: `instanceCount` = visible clusters (atomic), `vertexCount` = max triangles × 3; the VS reads its cluster through `instance_index` and discards unused triangles |

Cerberus adopted Bevy's shape. `InstanceCull.comp` appends each visible instance's meshlets into a flat list with **one `atomicAdd` per instance** (not per meshlet — no per-meshlet atomic contention), and a tiny follow-up pass (`BuildClusterDrawArgs.comp`) turns that list's final count into the single `DrawIndirectCommand` each (view, bucket) draws with. Draw count is now fixed (`viewCount × RasterBucketCount`, ≤ 20) regardless of scene size.

**Known cost, not yet measured:** the draw is non-indexed, so there's no post-transform vertex-cache reuse (every triangle re-runs the VS 3 times), and partially-filled meshlets still pay for the triangles they don't have. T12's mesh shaders and Frostbite's index compaction are the alternatives if this turns out to matter; T9's visibility buffer makes it cheaper regardless (the VS would only output position and IDs).

## 4. Data contracts

| Type | Size | Fields | Where |
|---|---|---|---|
| `GPUInstanceData` | 176 B | `WorldTransform`, `NormalTransform`, `WorldBoundingSphere`, `MaterialIndex`, `VertexOffset`, `FirstIndex`, `IndexCount`, `MeshletOffset`, `MeshletCount`, `BucketIndex` | `RenderScene.h` / `Common/InstanceData.glsl` |
| `MeshletRange` | 8 B | `FirstIndex` (local to the owning submesh), `TriangleCount` | `Asset/MeshletData.h` / `Common/MeshletData.glsl` |
| `GPUMeshletBounds` | 32 B | `BoundingSphere`, `ConeAxis`, `ConeCutoff` (submesh-local space; unused until T7's cone culling) | same |
| `VisibleMeshlet` | 8 B | `InstanceIndex`, `MeshletIndex` | `InstanceCulling.h` / `Common/MeshletData.glsl` |
| `DrawIndirectCommand` | 16 B | mirrors `VkDrawIndirectCommand`: `VertexCount`, `InstanceCount`, `FirstVertex`, `FirstInstance` | `DrawStreamBuilder.h` / `Common/IndirectDrawCommand.glsl` |

**Buffers** (per frame in flight, `InstanceCulling`): `VisibleMeshlets` (`viewCount × meshletsPerView` slots, sized for the scene's total meshlet count as a per-view worst case) and `ClusterDrawIndirect` (a fixed `viewCount × RasterBucketCount` slots, one per region, regardless of scene size).

**VS lookup chain** (`Common/ClusterDraw.glsl`, shared by `PreDepth`/`PreDepthMasked`/`Shadow`/`ShadowMasked`/`ForwardPBR`):

```text
gl_InstanceIndex
  -> VisibleMeshlets[slot]            { InstanceIndex, MeshletIndex }
  -> Instances[InstanceIndex]         transform, material, MeshletOffset
  -> MeshletRanges[MeshletOffset + MeshletIndex]   { FirstIndex, TriangleCount }
  -> triangle = gl_VertexIndex / 3
     triangle >= TriangleCount  -> discard (same degenerate position for the 3 vertices)
     else                       -> real index via GeometryPool's index buffer (manual BDA
                                    lookup, Common/IndexBuffer.glsl -- no hardware index
                                    buffer is bound for this draw) -> vertex pulling as usual
```

A degenerate, out-of-frustum position (not `NaN`) marks a discarded vertex: NaN's behavior through hardware clipping is implementation-defined, while a finite position outside every clip plane is well-defined everywhere and still gives the triangle zero area.

## 5. Comparison with other engines (current state)

| | Unreal (non-Nanite meshes) | GPU-driven cluster pipelines (Ubisoft/Frostbite/Nanite/Bevy) | Cerberus |
|---|---|---|---|
| Unit | Cached draw command, grouped by pipeline state | Cluster/meshlet | Meshlet |
| GPU culling output | Compacted instance-ID buffer per cached draw | Compacted visible-cluster list | `VisibleMeshlet` list, one `atomicAdd` per instance |
| Submission | One command per cached draw, instance count written by the GPU | One (or a handful of) MDI/indirect draws per pipeline, clusters as instances or compacted triangles | One non-indexed `DrawIndirect` per (view, bucket), meshlets as instances |
| Per-vertex indirection | Instance ID buffer → instance data | Cluster/instance ID → instance data | Same shape: `VisibleMeshlets[gl_InstanceIndex]` → `Instances[]` |

## 6. Before/after

Not yet measured — Step 6, Adrian's to run. See `docs/benchmarks/gpu-instancing.md`.
