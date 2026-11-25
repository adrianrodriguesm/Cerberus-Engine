# T2: Reproducible benchmark capture with CSV export

Read `CLAUDE.md` first. This CL adds measurement infrastructure only. Rendering output must not change.

## Why

Every later step of the GPU-driven renderer (indirect draws, meshlet culling, HZB occlusion, visibility buffer, mesh shaders) has to be judged against numbers taken the same way. Today per-pass GPU times exist only as a live ImGui table.

## What exists today (verify before building on it)

- `RenderGraph::Execute()` wraps every surviving pass in a GPU timestamp query pair (`Pass::GPUTimeQueryID`), and `RenderGraph::OnImGuiRender()` reads them back through `CommandBuffer::GetExecutionGPUTime()`. Results lag the recording frame by about one submission.
- `CommandBuffer` also records a whole-frame GPU time (query index 0/1) and `PipelineStatistics`.
- `Profiler` holds the last frame's CPU scope tree and has a runtime enable switch that also gates the GPU queries.
- `RenderScene::GetTotalTriangleCount()` gives scene complexity.
- Both scene renderers (`Forward`, `PathTracer`) own one `RenderGraph` each.
- `Bistro.cscene` exists locally (git-ignored).

## Deliverable

A "Benchmark" action in the editor that, for the currently loaded scene and active scene renderer:

1. Forces a fixed render resolution (default 1920x1080) through `SetViewportSize`, independent of the editor viewport panel size, and restores the previous size afterwards.
2. For each saved benchmark camera: sets that camera, waits a warm-up of W frames (default 60), then records N frames (default 300).
3. Accumulates, per render-graph pass and for the frame total: mean, median, min, max and p95 GPU time in ms. Also mean CPU frame time.
4. Writes one CSV per run to `Benchmarks/<yyyy-mm-dd_hhmmss>_<scene>_<renderer>.csv` at the repo root.

### Benchmark cameras

- Three (or more) fixed cameras per scene: position, orientation, FOV, near/far.
- Store them in a sidecar file next to the scene (for example `Bistro.benchmark.yaml`), not inside the `.cscene` format. This keeps the scene serializer untouched.
- Editor UI: "Save current camera as benchmark camera", list, delete, "Go to".

### CSV layout

Header block as `# key: value` comment lines: scene name, renderer type, resolution, total triangle count, mesh instance count, GPU name and driver version as reported by Vulkan, present mode, build configuration, git commit hash if cheaply available, warm-up and sample frame counts.

Then one row per (camera, pass):

```
camera,pass,type,mean_ms,median_ms,min_ms,max_ms,p95_ms,samples
```

Include a `FrameTotal` row per camera. Culled passes are omitted. Merged passes keep their own row.

## Design constraints

- The accumulation must read per-pass times through a small data accessor on `RenderGraph` (for example a span of `{name, type, gpuMs}` for the last resolved frame). Do not parse ImGui state, and refactor `OnImGuiRender()` to use the same accessor so there is one source of truth.
- Handle the one-frame result lag explicitly: a sample is only counted for a frame whose queries are resolved, and the first frames after a camera change are discarded by the warm-up.
- Pass identity is the pass name string. Names repeat across frames; shadow cascades must stay distinguishable (check how they are named today).
- Benchmark state is an editor-level object with a clear owner. It is not a new `SceneRenderer` responsibility and not a render pass.
- No per-frame heap allocation in the sampling path beyond amortised vector growth.
- Present mode must not cap the frame rate during a run. Report in the PR how v-sync is currently configured; if it caps, add the minimal switch to disable it for the run.
- Profiling must be forced on during the run and restored afterwards.
- The Path Tracer must be measured in its real-time (denoised) mode, not while reference accumulation is converging. State in the CSV header which mode was active.

## Out of scope

- Changing any pass, pipeline or barrier.
- Automated command-line benchmark runs (later, if needed).
- Charts, comparisons between runs, or any analysis tooling.
- Adding `Benchmarks/` output files to git. Add the folder to `.gitignore`; Adrian decides which CSVs to commit.

## Validation (CLAUDE.md section 18)

- Debug and Release build.
- Forward and Path Tracer both render the same image as before this CL.
- Forward <-> PathTracer switching and viewport resize still work after a run (resolution is restored).
- No new validation-layer messages.
- Two consecutive runs on the same camera in Release give `FrameTotal` means within about 3% of each other. If not, report the variance and its likely source instead of hiding it.

## Done when

- `Benchmarks/` contains a Forward CSV and a Path Tracer CSV for Sponza and for Bistro, each with three cameras, captured in Release.
- The PR description states the measured numbers for `FrameTotal` per camera and any pass whose timing looked unstable.
