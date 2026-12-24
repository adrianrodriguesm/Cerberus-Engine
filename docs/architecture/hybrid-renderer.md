# Hybrid deferred renderer

`HybridDeferredSceneRenderer` is the product: GPU-driven geometry with a visibility buffer, a thin GBuffer written in compute, and deferred lighting with hardware ray-traced shadows. Every new real-time feature goes here.

## Renderers

| SceneRenderer | Role | State |
|---|---|---|
| `ForwardSceneRenderer` | **Frozen** baseline: CPU args (Direct/Indirect), CSM. Receives no features | Frozen since T5 |
| `HybridDeferredSceneRenderer` | Product. Born in T6 as a functional copy of Forward's frame, reusing the pass functions | Evolving (T6 →) |
| `PathTracerSceneRenderer` | Ground truth for image comparison (reference accumulation). A-SVGF denoiser frozen | No changes |

Only one renderer is alive at a time. What is shared (GeometryPool, GPUInstanceData, buckets, RenderGraph with buffers, culling module) lives outside the renderers; each renderer only owns the wiring of its passes.

## Shared GPU geometry format

The CPU MeshVertex remains the full-precision import and mesh-processing format. GeometryPool packs vertices directly into staging on upload: FP32 position at byte 0, three uint32 words containing independent octahedral SNORM16 normal/tangent/binormal directions at bytes 12/16/20, and FP32 UV at byte 24. The 32-byte std430 stride is shared by raster vertex pulling, mesh shaders, material resolve and ray tracing. BLAS builds continue to read R32G32B32_SFLOAT positions using GeometryPool::VertexStrideBytes. No 16-bit storage or arithmetic feature is required: shaders unpack the uint32 words to FP32 and use the shared OctDecode. Zero or non-finite directions use a reserved code and decode to zero. The format retains basis directions rather than vector lengths; quantization is lossy. All three directions are stored independently to preserve imported basis orientation and avoid requiring orthogonality. Positions, UVs and index topology are unchanged.

### Geometry pool capacity

Hybrid's **Validate GPU hierarchies** diagnostic compares live registered payload bytes with a flat level-zero layout once per source. Cluster metadata includes bounds, both geometry ranges and resident descriptors. DAG bytes cover links and groups. BVH bytes cover nodes. Both columns include shared packed vertices, indices, vertex references and local triangle bytes. Unused capacity, retired regions, temporary storage and RT allocations are excluded.

On request Hybrid creates the validation pipeline lazily. RenderScene supplies independent CPU allocation ranges for each submesh. A transient graphics submission checks the resident buffers by device address with one compute workgroup per descriptor. Each group writes a failure mask into its 80-byte mapped job. The diagnostic waits for completion and invalidates host memory before reading results. Normal frames do not dispatch this check. Raster culling still uses level zero.

Each RenderScene owns one fixed-capacity GeometryPool. A cluster slot reserves 60 bytes across four buffers sharing an element index (32 bytes of bounds, 8 of index range, 12 of local geometry range and 8 of DAG link). Vertices, indices, vertex references, local triangle bytes, groups, BVH nodes and hierarchy descriptors have independent capacities. A failed reservation immediately returns only the regions acquired in that attempt. Previously published regions retire through the deferred deletion queue.

The editor measures all levels per unique mesh source using the same counts as CPU upload preparation. It preserves original indices and budgets one extra 32-bit index per simplified triangle corner. Empty submeshes still need descriptor slots. Auto fit rounds each budget up to whole MiB with a one MiB minimum. It does not check physical memory availability.

RenderScene prepares all cluster levels once per registered mesh source. Instances share its proxy and allocation. Each submesh starts at its descriptor's allocation-relative cluster offset. The proxy exposes only the level-zero prefix to flat culling, so visibility demand remains based on level-zero occurrences. BLAS builds retain the original submesh index ranges. Failed sources are skipped until RenderScene recreation. The scene log reports pool reservations, including any regions awaiting deferred release. The geometry report counts clusters in currently registered sources.

`GeometryPool::AllocateAndUpload` reserves regions and stages one mesh source per graphics submission. The same byte ranges drive host writes and buffer copies. Only vertices and hierarchy descriptors need conversion. The staging copy adds allocation bases to descriptor offsets, leaving prototype-local links and nodes unchanged. Mapped writes are flushed before unmapping. Pre-submit failures roll back the unpublished allocation. The transient executor waits for completion before the proxy receives the allocation.

## Target frame

```text
GPU instance data and views                     (T4, T6)
  -> InstanceCull (compute)                     (T6)
  -> MeshletCull: frustum + cone                (T7)  -> visible meshlet list
  -> two-phase HZB occlusion culling            (T8)
  -> hardware raster to the visibility buffer   (T7 VS+MDI / T10 mesh shaders)
  -> material resolve in compute -> thin GBuffer (T9)
  -> RT shadows: ray query, 1 ray/pixel         (T11, TLAS from T12)
  -> deferred lighting: sun + IBL + shadows     (T9, T11)
  -> sky, composite, tonemap
```

Detail of each stage: `gpu-driven-pipeline.md` (culling and raster) and `ray-tracing.md` (shadows and TLAS). The ORCA extension goes in the indirect lighting branch: `orca.md`.

## Decisions

- **Visibility buffer + thin GBuffer (deferred texturing).** The raster only writes IDs; the GBuffer is written by the resolve in compute. There is no overdraw writing a fat GBuffer and no PSO changes per material in the raster.
- **Thin GBuffer at 1440p:** albedo RGBA8 + octahedral normal RG16 + roughness/metal RG8 + depth (~11 B/px, ~40 MB). It is kept (instead of shading directly in the resolve) because RT shadows, RTAO, their filters and future TAA/SSR/clustered lighting consume it.
- **Lighting:** sun + sky/IBL. Bistro's local lights are v2 (clustered lighting in the deferred lighting).
- **CSM temporary in T9:** sampled in the deferred lighting so the image can be compared against Forward until T11 replaces it with RT shadows.
- **T9 done, gated behind a toggle:** material resolve + deferred lighting are implemented and image-correct (`Shading: Deferred`), but not yet a performance win on Bistro's cameras -- not enough overdraw to amortize the two extra compute dispatches and the GBuffer readback (see `docs/benchmarks/visibility-buffer.md`). Forward stays the default; Deferred is available for scenes/cameras with higher overdraw.
- **Defaults (since T7 step 0):** `m_UseGPUCulling = true`, `m_UseCompactMode = true`.

## Comparisons for the write-up

- Forward (CPU args) vs Hybrid (GPU-driven) per stage, same cameras and CSV.
- CSM (Forward) vs RT shadows (Hybrid) in cost and quality, with the path tracer as reference.
- VS + MDI vs mesh shaders (T10).
