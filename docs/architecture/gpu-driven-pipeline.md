# GPU-driven pipeline

The GPU decides what is drawn: compute passes cull instances and meshlets, write the indirect args and their count, and the raster consumes them without the CPU knowing what is visible. This covers geometry, culling and raster up to the visibility buffer.

## Geometry data

| Piece | What it is | Task |
|---|---|---|
| `GeometryPool` | Global vertex buffer (256 MB) and index buffer (128 MB), first-fit sub-allocation with deferred Free. 56 B vertex (pos, normal, tangent, binormal, uv), read by vertex pulling via BDA | T3 |
| Indices | Relative to the submesh's `BaseVertex`; draws use `GlobalVertexOffset` / `GlobalFirstIndex` | T3 |
| `GPUInstanceData` | World + NormalTransform + WorldBoundingSphere + MaterialIndex + VertexOffset + FirstIndex + IndexCount (160 B). T7 grows it to 176 B with `MeshletOffset`, `MeshletCount`, `BucketIndex` | T4, T7 |
| Buckets | 4 contiguous ranges: opaque/masked × cull back/none. `RasterDrawRange { FirstInstance, Count, StreamOffset, TriangleCount }` | T5 |
| `LocalBoundingSphere` | Sphere derived from the AABB of the vertices each submesh indexes; transformed with `WorldTransform` (which already includes `submesh.Transform`) and radius × largest scale axis | T5 |
| Meshlets | Per submesh, 64 vertices / 124 triangles, built with meshoptimizer; the submesh index buffer is reordered into meshlet order | T7 |

## Culling

`SceneVisibility` owns the instance, meshlet and instance occlusion retest pipelines, with buffers grouped by frame and culling phase. The deferred-instance list and its indirect dispatch command are shared across phases within each frame.

**Views:** `CullView` (176 B) = ViewProjection + 6 normalised planes + flags. View 0 = main camera; 1..N = shadow cascades.

- Planes with Gribb–Hartmann over a Vulkan projection: `GLM_FORCE_DEPTH_ZERO_TO_ONE`, no reverse-Z. **The near plane is `rowZ`**; `rowW + rowZ` is the OpenGL convention (bug fixed in T7 step 0).
- Cascades: `CullView_SkipNearPlane`, so that casters between the light and the cascade keep casting shadows.
- Test: sphere against planes, `dot(n, c) + d < -r` ⇒ culled.

**Stages:**

1. `CullClear` → `FillBuffer` of counts to 0.
2. `InstanceCull` (T6): 1 thread per (instance, view). Modes `Compact` (atomics, default) and `ZeroInstance` (no compaction, deterministic, for validation). In meshlet mode (T7) it emits chunks of up to 64 meshlets and the args of a `DispatchIndirect`.
3. `MeshletCull` (T7): 1 workgroup per chunk, 1 thread per meshlet. Frustum + normal-cone culling (perspective: camera direction; cascades: light direction). **Never** on two-sided buckets; disabled per instance under strongly non-uniform scale. Wave-level compaction.
4. HZB in two phases (T8): draw what was visible last frame, build the depth pyramid, test the rest.

**Output:** a list of visible meshlets `{InstanceIndex, MeshletIndex}`, per (view, bucket). **The list is independent of the raster path:** T7 (VS + MDI), T9 (visibility buffer) and T12 (mesh shaders) all consume it. See "Draw submission" below for how that list is drawn.

**Single accumulated list across both HZB phases:** Initial culling's own `IndirectDrawCommands`/`VisibleMeshlets`/`Counts` *are* the frame's accumulated result. The retest phase (`FLAG_ACCUMULATE_ACCEPTED` in `MeshletCull.comp`) appends every meshlet it accepts into them too, under the same slot numbering Initial already used. The retest phase keeps its own `IndirectDrawCommands`/`Counts` only because Vulkan's indirect-draw offset must be CPU-constant and can't target the growing accumulated list — but every retest draw command still carries the *accumulated* slot as `FirstInstance`, so both PreDepth draws (Initial's and Retest's) resolve `VisibleMeshlets[]` through the one accumulated buffer. There is no separate retest-local `VisibleMeshlets`: a slot is only ever meaningful in the accumulated buffer, which is also what T9's visibility-buffer encoding (`PackVisibilityId`) stores per pixel.

**Synchronisation:** RenderGraph tracks buffers since T6 (`ImportBuffer`, `ReadIndirectArgs`, `WriteTransfer`…). Args and counts are device-local, one per frame in flight. A pass with no writes counts as a root of the graph (readback fix).

### How InstanceCull works

`OutArgs` is one slot per draw command (`IndirectDrawCommand`), one per `(view, instance)`. `OutCounts` is the counter associated with those draws; it is less obvious because it does two jobs at once and packs two different things into the same buffer.

`EnsureCountCapacity` reserves `viewCount * RasterBucketCount * 2` uints: region 1 (visible-instance counters), immediately followed by region 2 (visible-triangle counters), the same size. With `viewCount = 5` (main camera + 4 cascades) and `RasterBucketCount = 4`: 20 + 20 = 40 elements (160 B).

- **Region 1** — visible instances, index `view * RasterBucketCount + bucket`. This is the only region `vkCmdDrawIndexedIndirectCount` ever reads (via `SceneVisibility::GetCountByteOffset(view, bucket) = (view * RasterBucketCount + bucket) * sizeof(uint32_t)`), to know how many compacted draws exist in `OutArgs` for that `(view, bucket)` — the CPU never reads it to decide the draw.
- **Region 2** — visible triangles, same indexing offset by `ViewCount * RasterBucketCount`. Written by a second `atomicAdd` of `instance.IndexCount / 3` alongside region 1's. It is **never read by the GPU for drawing** — it exists purely for the CPU stats readback (`SceneVisibility::ReadVisibleCounts`), which copies both regions after invalidating the mapped memory (the `GPU_TO_CPU` heap is host-visible but not necessarily host-coherent).

Worked example: an instance in bucket 1 (Opaque, two-sided), visible from cascade 0 (`viewIndex = 1`). The shader does `slot = atomicAdd(OutCounts.Values[1*4+1], 1u)` — `OutCounts.Values[5]`. The atomic's *return value* is `slot`: how many other visible instances of `(view=1, bucket=1)` already passed through before this thread: the compacted slot this thread gets within its bucket's region. In parallel, `atomicAdd(OutCounts.Values[20 + 5], IndexCount/3)` accumulates that instance's triangles into region 2's matching slot. In `Compact` mode, `writeIndex = BucketFirstInstance[1] + slot` is where the draw command is written in `OutArgs`; in `ZeroInstance` mode, the instance instead always writes its own fixed slot `OutArgs.Values[viewIndex * InstanceCount + instanceIndex]`, and `slot`/`OutCounts` only feed the stats.

Summary — index vs. offset vs. address vs. value:

- **Element index** in `OutCounts` (what the shader uses): `view * RasterBucketCount + bucket` for instances, `+ ViewCount * RasterBucketCount` for triangles.
- **Byte offset** (what `vkCmdDrawIndexedIndirectCount` uses via `GetCountByteOffset`): that same index × `sizeof(uint32_t)`. Only exists for region 1 — the GPU never needs a byte offset into region 2.
- **Address** (`buffer_reference`): `Cull.OutCounts` in the shader is a GPU pointer built in C++ from `countBuffer->GetDeviceAddress()`; the byte offset above is added to that address outside the shader, in the `vkCmdDrawIndexedIndirectCount` call.
- **Stored value**: a `uint32_t` counter (instances or triangles visible) — never an index or an address.

## Draw submission

Hybrid draws with **indexed** indirect commands, keeping the hardware index buffer and post-transform vertex reuse:

- Instance granularity (T6, default): one `IndirectDrawCommand` per visible instance, `firstInstance` = instance index, `DrawIndexedIndirectCount` per (view, bucket).
- Meshlet granularity (T7): one `IndirectDrawCommand` per visible meshlet, `firstInstance` = visible-meshlet slot; the VS resolves `gl_InstanceIndex` → `VisibleMeshlets[]` → `Instances[]`.

There is no draw-level instancing. Two alternatives were tried in T13 and rejected (`docs/tasks/done/T13-gpu-instancing.md`): grouping instances of the same submesh (Bistro has none to group: 3655 instances, 3655 submeshes) and a non-indexed draw per (view, bucket) with meshlets as instances (Bevy's shape: it lost vertex reuse and paid for padded triangle slots before meshlet culling could remove anything; reverted). **Rule:** the submission path changes only when a profile shows a submission problem, measured against the T6 indexed per-instance path.

## Raster

| Path | How it draws | Status |
|---|---|---|
| VS + multi-draw indirect | One indexed command per visible meshlet, `DrawIndexedIndirectCount` per (view, bucket) — see Draw submission above | T7 |
| Task + mesh shaders (`VK_EXT_mesh_shader`) | A single `DrawMeshTasksIndirect`, each workgroup emits its meshlet; no per-draw cost | T12, optional |
| Software raster | 1 thread per triangle, 64-bit atomics into the visibility buffer | Out of scope: only pays off with pixel-sized triangles, which do not exist without LOD |

Expected risk in T7: ~40k small draws can cost front-end time in PreDepth. If it shows, that is the argument for T12, not something to fix in T7.

## Relation to Nanite

Cerberus implements Nanite's **visibility pipeline** (clusters, GPU culling, two-phase HZB, visibility buffer). It does not implement its **virtualised geometry system**: LOD DAG, software raster for tiny triangles, cluster streaming and compression.

| Piece | Nanite | Cerberus |
|---|---|---|
| Unit | Clusters of ~128 triangles, partitioned with METIS (minimal borders, required by the DAG) | Meshlets of 64 v / 124 t with meshoptimizer (vertex reuse, useful cones) |
| Culling hierarchy | BVH over groups of clusters | Two flat stages: instance → chunks of meshlets |
| HZB in two phases | Yes | Yes (T8) |
| Visibility buffer + deferred shading | Yes | Yes (T9) |
| Continuous LOD (DAG) | Yes, its core | No (v2) |
| Software raster | Yes, tiny triangles | No |
| Hardware raster | Mesh shaders / primitive shaders if the RHI supports them (`r.Nanite.MeshShaderRasterization`, `r.Nanite.PrimShaderRasterization`, both 1 by default), classic shaders otherwise | VS + MDI; mesh shaders in T12 |
| Ray tracing | Against lower-detail proxies | Against the full meshes (`ray-tracing.md`) |

Mesh shaders per platform: Xbox Series X|S yes (DX12 Ultimate); PS5 exposes primitive shaders (API under NDA); PC with a compatible GPU (dev RTX 3080: yes).

Not confirmed from primary sources: what Nanite's hardware raster runs when neither mesh nor primitive shaders exist, and which platforms enable each path.

## References

- Karis, Stubbe, Wihlidal, "Nanite: A Deep Dive", SIGGRAPH 2021 — https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf
- Haar, Aaltonen, "GPU-Driven Rendering Pipelines", SIGGRAPH 2015 — https://advances.realtimerendering.com/s2015/aaltonenhaar_siggraph2015_combined_final_footer_220dpi.pdf
- Burns, Hunt, "The Visibility Buffer", JCGT 2013 — https://jcgt.org/published/0002/02/04/paper.pdf
- Wihlidal, "Optimizing the Graphics Pipeline with Compute", GDC 2016.
- Engel, "The Filtered and Culled Visibility Buffer", GDC Europe 2016.
- UE cvars: https://indxzero.github.io/ue544cvarwiki/articles/r.nanite.meshshaderrasterization · https://indxzero.github.io/ue544cvarwiki/articles/r.nanite.primshaderrasterization
- AMD GPUOpen, "Mesh shaders on AMD RDNA graphics cards"; NVIDIA (Kubisch), "Introduction to Turing Mesh Shaders".
- Code: zeux/meshoptimizer (incl. `clusterlod`), zeux/niagara, ConfettiFX/The-Forge, nvpro-samples/vk_lod_clusters, Bevy virtual geometry.
