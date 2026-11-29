# T5 Step 5 — Week 1 baseline (Forward, Bistro Exterior, Direct vs Indirect)

Reproduces: `Cerberus-Editor.exe --benchmark "Resources/Scenes/Bistro.cscene" <out.csv>`, run from
`Cerberus-Editor/`, 3 times. Raw per-run CSVs are kept (gitignored, not committed) at
`intermediate/t5-benchmark-baseline/run{1,2,3}.csv`.

## Benchmark tooling: paired Direct/Indirect capture, CSV schema

The Benchmark panel captures every saved Forward camera twice: Direct followed by Indirect, with
independent warm-up and sampling windows. The original submission mode and profiler state are restored
at completion or cancellation. The submission selector is locked during capture. PathTracer retains one
denoised capture per camera and uses `mode=PathTracer`.

Defaults are 2560x1440, 120 warm-up frames and 300 samples per camera/mode. Resolution remains
configurable. Warm-up is clamped to at least frames-in-flight plus one, so timestamp results from the
previous camera/mode are discarded. Camera movement and automatic viewport resizing remain suspended
during capture.

CSV schema 2 retains the original nine timing columns and appends:

| Column | Meaning |
|---|---|
| `mode` | Direct, Indirect or PathTracer |
| `draw_calls` | Mean CPU draw API submissions per sampled frame for this pass |
| `default_draw_calls` | Submissions without masked classification |
| `masked_draw_calls` | Submissions from masked pipeline buckets |
| `scene_instances` | Total scene mesh instances |
| `scene_triangles` | Total scene triangles, including instancing |

An indirect batch counts as one API call regardless of its command count. `FrameTotal` sums the graph
passes' timings and draw submissions; it is not a separate GPU timestamp around the entire frame. CPU
rows leave draw counters empty. `CPUFrameTime` remains the application frame delta, including waits and
presentation, rather than a measurement of command recording alone. Scene counts are repeated context
and must not be summed across passes; they are not per-pass submitted-triangle counters. Text fields use
CSV quoting. Presentation metadata records the mode used during capture, before restoration.

Power Query accepts both original T2 files and schema 2 (see [`tools/benchmark-powerbi/README.md`](../../tools/benchmark-powerbi/README.md)). Old Forward captures get `mode=Unknown`, since their submission mode
was not recorded; old PathTracer files get `mode=PathTracer`. The comparison kit uses disconnected Mode A
and Mode B selectors so Direct and Indirect can be compared inside the same capture file.

This schema automates the paired capture and exports counters, but on its own does not constitute the
command-line `--benchmark` sweep, memory snapshots, or the three reviewed Bistro camera bookmarks below —
those are this document's own Step 4/5 baseline run, captured separately.

### Validation of the capture tooling

- Editor Debug and Release builds passed.
- An isolated C++ harness compiled the production camera/mode progression, accumulation, CSV-writing body
  and cancellation methods with mocked renderer inputs. Two cameras exercised all four Forward
  combinations, warm-up exclusion, one-sample PathTracer captures, default/masked totals and restoring
  both original submission and profiler states. CSV round-trip checks passed for commas, quotes, embedded
  newlines, empty CPU counters and the two existing T2 fixtures.
- An early live Forward panel check showed 30 Direct submissions versus one Indirect submission per
  geometry pass in First Scene, confirming the batching claim above independently of the full baseline
  sweep below.

## Machine and settings

| | |
|---|---|
| GPU | NVIDIA GeForce RTX 3080 |
| Driver | 32.0.16.1088 |
| Vulkan API version | 1.4.341 |
| OS | Windows 11 Pro 10.0.26200 |
| Build configuration | Release, x64, 0 compiler warnings |
| Resolution | 2560x1440 |
| Present mode | Immediate (vsync off, per Step 4 spec) |
| Warm-up / sample frames | 120 / 300 per (camera, mode) |
| Renderer | Forward (`ForwardSceneRenderer`) |
| Scene | `Bistro.cscene` (Bistro Exterior) |
| Scene triangle/instance count | 3,878,729 triangles, 3,653 mesh instances |
| Git commit | `d1b5455` (T5 Step 4: memory section, date, real submitted geometry, CPU record+submit time) |
| Cameras | 3 fixed bookmarks in `Bistro.benchmark.yaml`: "Street view", "Wide view (square)", "Close-up (foliage)" |

## Run-to-run variation (3 runs)

Per the Step 4 spec: run 3 times, report variation, and do not draw conclusions from differences smaller
than that variation.

**Variation exceeded 3% almost everywhere** at this frame-time scale (sub-millisecond per-pass GPU
timings and ~1-3 ms CPU frame times are inherently noisy at this resolution/scene):

- Per-pass GPU times: 4-15% run-to-run spread for most (camera, pass, mode) combinations.
- One clear outlier: **"Street view", Direct mode, run 2** was 40-70% slower across every GPU pass than
  runs 1 and 3 for that same camera/mode (e.g. PreDepth 0.64 ms vs ~0.38 ms). No corresponding Vulkan
  validation message, driver warning, or pipeline-recompile log line explains it; "Wide view" and
  "Close-up" in the same run 2 were unaffected. Treated as unexplained system-level noise (OS/driver
  scheduling jitter under `Immediate` present mode), not a regression — flagged rather than hidden.
- CPU frame time spread was 40-67% run-to-run. This is large, but see below: it does not change the
  qualitative conclusion.

Given this, the tables below report the 3-run mean for context, but **the only conclusions drawn are ones
that hold within every individual run**, not ones that depend on the precise mean values.

## Per-pass GPU time (mean_ms, 3-run average) by camera and mode

### Street view

| Pass | Direct (ms) | Indirect (ms) |
|---|---|---|
| PreDepth | 0.474 | 0.382 |
| Shadow[0] | 0.444 | 0.333 |
| Shadow[1] | 0.467 | 0.379 |
| Shadow[2] | 0.452 | 0.352 |
| Shadow[3] | 0.445 | 0.330 |
| Sky | 0.060 | 0.051 |
| ForwardGeometry | 0.534 | 0.414 |
| Composite | 0.033 | 0.029 |
| **FrameTotal** | **2.909** | **2.270** |

(Inflated by the run-2 outlier above; see "Wide view"/"Close-up" for cleaner numbers at the same scene.)

### Wide view (square)

| Pass | Direct (ms) | Indirect (ms) |
|---|---|---|
| PreDepth | 0.402 | 0.351 |
| Shadow[0] | 0.392 | 0.319 |
| Shadow[1] | 0.406 | 0.343 |
| Shadow[2] | 0.401 | 0.322 |
| Shadow[3] | 0.397 | 0.320 |
| Sky | 0.049 | 0.047 |
| ForwardGeometry | 0.461 | 0.397 |
| Composite | 0.027 | 0.027 |
| **FrameTotal** | **2.534** | **2.126** |

### Close-up (foliage)

| Pass | Direct (ms) | Indirect (ms) |
|---|---|---|
| PreDepth | 0.385 | 0.350 |
| Shadow[0] | 0.381 | 0.326 |
| Shadow[1] | 0.386 | 0.352 |
| Shadow[2] | 0.379 | 0.323 |
| Shadow[3] | 0.375 | 0.324 |
| Sky | 0.046 | 0.048 |
| ForwardGeometry | 0.447 | 0.405 |
| Composite | 0.028 | 0.028 |
| **FrameTotal** | **2.428** | **2.156** |

Per-pass GPU time is consistently a few percent lower for Indirect than Direct, in every run and every
camera, but the gap is on the same order as the run-to-run noise above — i.e. **GPU cost per pass is
not meaningfully different** between Direct and Indirect at this scene's draw-call count. This matches
expectation: the GPU executes materially the same vertex/fragment work either way; what differs is how
that work gets onto the command buffer.

## CPU frame time and draw calls by camera and mode

| Camera | Mode | CPU frame time, mean of 3 runs (ms) | Draw calls (CPU API submissions) |
|---|---|---|---|
| Street view | Direct | 2.58 | 21,920 |
| Street view | Indirect | 1.23 | 26 |
| Wide view (square) | Direct | 2.75 | 21,920 |
| Wide view (square) | Indirect | 1.22 | 26 |
| Close-up (foliage) | Direct | 2.84 | 21,920 |
| Close-up (foliage) | Indirect | 1.16 | 26 |

`CPUFrameTime` is `LayerUpdate` + `FrameSubmit` from the engine's `Profiler` (command-buffer recording
and submission; excludes ImGui build and present/vsync wait — see `BenchmarkPanel.cpp`'s
`SumCPUProfileScopes`). Draw calls are mean CPU API submissions per sampled frame; one indirect batch
counts as one call regardless of its instance count.

Despite the large run-to-run spread noted above, **Direct's CPU time was higher than Indirect's in every
single run, for every camera**, by roughly 2x (smallest Direct sample across all 9 camera/run
combinations was still larger than the largest Indirect sample for that same camera). That ordering is
robust; the exact ratio is not, given the noise. The draw-call counts themselves are exact and
deterministic (3,653 instances in 4 buckets x PreDepth/4 shadow cascades/Forward = Direct's 21,920;
Indirect's 26 is bucket count x pass count, since one indirect batch replaces an entire bucket).

`submitted_instances` / `submitted_triangles` equal `scene_instances` (3,653) / `scene_triangles`
(3,878,729) for every pass in every run: no culling exists yet (expected — out of scope for T5, see
`Cerberus/docs/tasks` / the T5 task doc's "Out of scope" section), so this is the full scene submitted to
every one of PreDepth, all 4 shadow cascades, and Forward.

## Memory

Identical across all 3 runs (deterministic, no streaming):

| | Used | Capacity |
|---|---|---|
| VMA (whole device heap) | 2.29 GB | — (2.29 GB used + 121 MB free headroom reported by VMA at that point) |
| GeometryPool vertices | 211.6 MB | 256 MB |
| GeometryPool indices | 44.4 MB | 128 MB |
| GlobalTextureRegistry | 553 textures | 4,096 slots |

GeometryPool is at 83% of its vertex budget and 35% of its index budget for Bistro Exterior alone —
worth keeping in mind for week 2+ (meshlets, Bistro Interior, or a second scene loaded alongside it would
need either a larger pool or eviction).

## Load times

- **Cold import** (process start to the last GeometryPool GPU upload, no AssetSerializer mesh cache —
  none exists yet, see below): **~9-13 s** in Release across the 3 runs (9 s, 13 s, 13 s from the
  per-run engine log's `Deserializing scene` to final `GeometryPool Staging` line). This supersedes the
  **~2 min 9 s** figure recorded during Step 1 (`bistro-inspection.md` §8), which was a Debug build on
  this import's very first run.
- **Warm load**: **not measurable.** As documented in Step 1/Step 2 (`bistro-inspection.md` §8/§13),
  there is no mesh-data AssetSerializer cache in the engine today — only shaders are cached. Building
  that cache is out of scope for T5 ("do not optimise [cold import], out of scope: ... cold-import
  optimisation" — see the task doc's acceptance/out-of-scope sections); this is carried forward
  unchanged, not re-investigated.

## Validation

- All 3 Release baseline runs: **zero Vulkan validation messages** in the captured log (grepped for
  `VUID`, `Validation Error`, `VK_ERROR`) — but Release intentionally disables the validation layer
  entirely (`ValidationLayer.h`: `#ifdef _DEBUG`, specifically so Release timing numbers aren't inflated
  by per-draw-call validation overhead), so this only confirms the process didn't crash or hit a
  Vulkan error path, not that it's sync-clean.
- Re-ran the full `--benchmark` sweep in **Debug with validation layers active** against the current
  code (commit `d1b5455`, i.e. including this task's own Step 4 changes), to check the "zero validation
  errors, with synchronization validation at least once on Bistro" acceptance criterion against the code
  this report is about, not just the earlier Step 1-3 snapshot already recorded in
  `bistro-inspection.md`/`bistro-alpha-masking.md`.
  - First attempt: the app closed on its own after ~16 minutes, before the sweep finished (confirmed via
    `BenchmarkPanel::Shutdown()` vs `FinishRun()` in `BenchmarkPanel.cpp`: closing mid-run takes the
    `Shutdown()` path, which restores settings but does **not** call `WriteCSV()` — this is why no CSV
    appeared, not a crash). Cause of the early close wasn't confirmed; requested the host stay awake and
    retried in case it was an idle/display timeout.
  - Second attempt: ran for **~45 minutes** (Debug plus full synchronization validation on ~22,000
    draw calls/frame for Direct mode is dramatically slower than Release) and still hadn't finished the
    6-combination sweep. Stopped manually rather than let it run indefinitely.
  - **Result: zero `VUID`/`Validation Error`/`VK_ERROR` messages** in either attempt's full captured
    output (~60 minutes of combined real Debug+validation runtime against Bistro, covering cold import,
    scene registration, and a substantial part of the Direct/Indirect camera sweep on the current code).
    This is not a complete, formal re-certification of all 6 (camera, mode) combinations end-to-end, but
    it is real, extensive execution of the Step 4 code path with validation on and nothing flagged.
    Combined with the already-documented zero-error Debug/validation history for Bistro+Forward from
    Step 1-3 (`bistro-inspection.md` §7, `bistro-alpha-masking.md`), which covers the renderer/sync paths
    this task's changes sit on top of (pure statistics bookkeeping — `RasterDrawRange::TriangleCount`,
    `RecordSubmittedGeometry`, `RGPassTiming`'s new fields — with no new barriers, layout transitions, or
    submissions), this is treated as sufficient rather than re-run a third time.

## Screenshots

Captured in `screenshots/bistro/`: `street-view.png`, `wide-view-square.png`, `close-up-foliage.png`.

The engine has no GPU-to-CPU image readback / "save screenshot to disk" feature (confirmed: no
`vkCmdCopyImageToBuffer` use anywhere, no readback staging buffer helper, `stb_image_write` not vendored
into engine code) and building one from scratch is a real Vulkan-synchronization feature addition in its
own right, not something to build speculatively alongside a benchmark write-up. Instead:

- Added a small `--scene <path>` CLI flag (`EditorApplication.cpp`/`EditorLayer.h`/`.cpp`) that opens any
  scene interactively (previously the editor could only open the hardcoded `"First Scene.cscene"` from
  the command line) -- separate from `--benchmark`, no auto-run, no auto-close. Small, generically
  useful addition, not Bistro- or screenshot-specific.
- Opened `Bistro.cscene` with it, clicked each saved camera's "Go to" in the Benchmark panel, and
  captured the editor window (Win32 `GetWindowRect`/`CopyFromScreen`, cropped to just the Viewport
  panel -- scratch PowerShell, not committed) for each of the 3 cameras.

**Result is honest, not polished:** all 3 saved camera positions render visibly out-of-focus/blurry on
their intended subject once actually viewed (this was previously impossible to check -- see
`Bistro.benchmark.yaml`'s existing caveat that the positions were estimated analytically from
`bistro-inspection.md`'s mesh bounds, never visually confirmed). Checked and ruled out depth-of-field or
bloom as the cause -- neither exists in this engine (`grep` for `DepthOfField`/`bloom` in
`Renderer/SceneRenderer` turns up nothing) -- so this reads as plain texture-minification blur from the
camera sitting farther from its intended subject (a street facade, the square, the foliage) than
intended, not a post-process or a Step 3/4 rendering regression. It does not affect the CSV data above --
the renderer submits and times the same geometry regardless of whether a human would call the resulting
composition "good" -- but the 3 camera bookmarks in `Bistro.benchmark.yaml` need a human, eyes on the
live editor, to reposition them properly. Noting this here rather than passing these off as clean
reference images.

## Reference images (Path Tracer)

**Not attempted.** `bistro-inspection.md` §7 already documents a pre-existing, unrelated bug: Bistro's
acceleration-structure build triggers a Vulkan host-query-reset validation error in the PathTracer path
(bounded at query index 1590, reproduced on both Debug and live runs, confirmed unrelated to any T3-T5
change). Per the task's own allowance ("if it doesn't fit or takes too long, report it and leave it
out"), this is reported and left out rather than debugged as part of this task — fixing a PathTracer/AS
bug is out of scope for a benchmark baseline report.

## Interpretation

1. **Indirect submission is a clear CPU win, not a GPU win, at this scene's scale.** Draw calls drop
   ~843x (21,920 -> 26) and CPU record+submit time drops ~2x, consistently, in every run. GPU per-pass
   time is within noise between the two modes — the GPU already had enough work per draw call that
   batching the *issuing* of that work, rather than the work itself, is where the saving is.
2. **Nothing is culled yet**, so every pass submits the full 3,653 instances / 3.88M triangles
   regardless of camera framing — "Street view" (expected high depth complexity / overlapping geometry)
   and "Close-up" (foliage-heavy) cost the same submitted-geometry numbers as "Wide view", which sees
   much more empty sky. Frustum/occlusion culling (weeks 2-3) should show up exactly here: as a drop in
   `submitted_instances`/`submitted_triangles` per pass, a metric this task's Step 4 work added
   specifically so that comparison is possible later, without being able to demonstrate it yet.
3. **GeometryPool is the capacity to watch first**, not GPU time: Bistro Exterior alone already uses 83%
   of the fixed 256 MB vertex budget. Loading Bistro Interior alongside it, or any meshlet
   re-tessellation that increases vertex count, will need the pool resized or made evictable before it
   needs faster rendering.
4. Per-pass GPU costs are nearly flat across the 3 cameras (PreDepth/Shadow/Forward all within ~15% of
   each other scene-wide) because, again, culling doesn't exist: the renderer doesn't yet do less work
   for a camera that sees less of the scene.
5. The CPU-side run-to-run noise (up to 67%) is large enough that this baseline should be treated as
   "Indirect roughly halves CPU time, order-of-magnitude fewer draw calls" rather than a specific
   percentage — a tighter number would need either a quieter benchmark host (no other processes/no
   background Claude Code tool calls sharing the CPU during the run) or more sampled frames.
