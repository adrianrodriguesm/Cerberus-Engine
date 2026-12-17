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
