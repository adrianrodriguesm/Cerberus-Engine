# Ray tracing

Cerberus uses hardware RT in two places: the reference path tracer (already working) and the hybrid renderer's shadows (T11–T12). The RT scene (TLAS) is decided with its own culling: the camera frustum does not work for rays.

## What already exists

- BLAS per submesh built from the GeometryPool (pool address + global `firstVertex` / `primitiveOffset`), compaction, TLAS, SBT, RT pipeline.
- `RayTracingInstanceData` (32 B) for vertex fetch via BDA in the closest-hit (`Geometry.glsl`).
- Alpha flags ready since T5: masked submeshes without `VK_GEOMETRY_OPAQUE_BIT_KHR`. The alpha test in RT is not implemented yet.
- `PathTracerSceneRenderer` with A-SVGF: image reference, frozen.

## Hybrid RT shadows (T11)

- **Ray query inline in compute** (`VK_KHR_ray_query`), not the RT pipeline: it fits the visibility buffer/GBuffer and is simpler. It is not enabled yet in the feature chain.
- 1 ray per pixel towards the sun from the GBuffer depth/normal; a cheap spatial filter. **Does not depend on A-SVGF.**
- Alpha test: loop over `rayQueryProceedEXT` candidates; for each non-opaque candidate, fetch UV, read alpha and commit only if it passes the cutoff. Without this, foliage shadows come out as quads.
- Replaces CSM. Comparison against CSM (Forward) and against the path tracer.

## TLAS culling (T12)

A shadow or reflection ray can hit geometry off-screen or behind the camera. Engines use conservative heuristics and accept some popping.

| Engine | What goes into the RT scene | Published data |
|---|---|---|
| Unreal Engine 5 | TLAS rebuilt every frame; `r.RayTracing.Culling` (modes 1–3, default 3: distance **or** solid angle, in front of and behind the camera); far field with HLODs from 1 km; RT proxies instead of Nanite geometry | Radius 300 m and angle 1° by default (City Sample 150 m / 0.5°); target ≤ 100k active instances for 30 fps on console |
| Battlefield V (Frostbite) | Projected sphere θ = tan(r/d), culled below a threshold; incremental BLAS refit with staggered rebuild; alpha with AnyHit + `IgnoreHit()` | With 4°: 20,200 → 2,800 instances and 64 → 14.5 ms of build; after BLAS work, 1.15 ms. Downsides: popping, missing objects |
| CRYENGINE (Neon Noir) | Only very glossy surfaces trace against meshes; the rest against SVOGI voxels; always low-poly | No distances or thresholds |

**For Cerberus**, since only sun shadows (and maybe short-radius RTAO) are traced:

- Sun shadows: **caster volume** = the camera frustum (up to the shadow distance) swept along the sun direction. Exact within that distance; reuses the logic of the T6 cascades.
- RTAO of radius R: the camera frustum expanded by R.
- Selection on the CPU every frame (3,653 instances in Bistro: microseconds). Measure the TLAS rebuild; if it is expensive, rebuild only when the set changes and update transforms otherwise.
- Metrics: total vs active TLAS instances, ms of build, ms of the shadow pass.
- Alternative on the GPU: `mask = 0` or a null BLAS reference on culled instances (the build still pays for all of them). Real compaction would need an indirect TLAS build; not verified on NVIDIA/Vulkan.

**ORCA:** indirect lighting needs an RT scene with off-screen and occluded geometry. The sun-shadow TLAS (caster volume) **is not enough** for ORCA → `orca.md`.

**Two-sided materials:** ray tracing ignores the material `TwoSided` flag. Every BLAS instance is built with `VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR` (`AccelerationStructure.cpp`) and rays carry no cull flags, so the Path Tracer and any RT shadow ray treat all geometry as double-sided, while the raster paths cull back faces for one-sided materials. One-sided geometry can therefore cast shadows from its back face in RT that the raster path would cull.

## References

- Epic, Hardware Ray Tracing Tips and Tricks — https://dev.epicgames.com/documentation/en-us/unreal-engine/hardware-ray-tracing-tips-and-tricks-in-unreal-engine
- Epic, Ray Tracing Performance Guide — https://dev.epicgames.com/documentation/en-us/unreal-engine/ray-tracing-performance-guide-in-unreal-engine
- Deligiannis, Schmid, "It Just Works: Ray-Traced Reflections in Battlefield V", GTC 2019 — https://developer.download.nvidia.com/video/gputechconf/gtc/2019/presentation/s91023-it-just-works-ray-traced-reflections-in-battlefield-v.pdf
- Crytek, "How we made Neon Noir" — https://www.cryengine.com/news/how-we-made-neon-noir-ray-traced-reflections-in-cryengine-and-more
