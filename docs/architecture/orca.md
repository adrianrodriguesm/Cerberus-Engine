# ORCA (indirect lighting extension)

**Status: not defined.** Do not implement without an authorised task (T15 in `TODO.md`).

## Established constraints (CLAUDE.md)

- It belongs in the indirect-lighting branch of the `HybridDeferredSceneRenderer`, **not** in the reference path tracer.
- It needs an RT scene that includes relevant off-screen and occluded geometry. It cannot assume that the camera's visible meshlets or the sun-shadow TLAS (caster volume, `ray-tracing.md`) are enough.
- Its implementation details and dependencies live here and in its task, not in CLAUDE.md.

## Pending definition (Adrian)

- Reference: paper/talk/repo that "ORCA" refers to, and what "sparse paths" means in T15.
- What indirect term it computes (diffuse GI, specular, both) and what it replaces or complements (IBL).
- TLAS requirements: radius, LOD/proxies, update policy (UE uses distance/solid-angle culling + far field; see `ray-tracing.md`).
- Denoiser/accumulation: whether it needs one (the path tracer's A-SVGF is frozen).
- Budget in ms and target scene (Bistro Exterior + Interior).
- Dependencies on T9 (GBuffer) and T10–T11 (ray query, TLAS).
