# T14 — `Render()` readability (Hybrid)

## Spec

`HybridDeferredSceneRenderer::Render()` grew to ~470 lines (frame buffer/bind-group
setup, submission-mode selection, meshlet-draw-capacity computation for Compact
mode, GPU culling dispatch, five-plus RenderGraph pass registrations, and the
Compile/Execute/Submit epilogue) with lambdas capturing 10-15 variables each.
Goal: split it into small, well-named private methods so each concern reads on
its own, with **zero behavior change** — this is a pure readability refactor,
not a redesign. No new persistent pass objects (CLAUDE.md §3: data + functions,
not `IRenderPass`).

Constraint that shapes every step: `RenderGraph::Compile()` folds consecutive
graphics passes that declare the same attachment set into one Dynamic Rendering
scope (see Sky/ForwardGeometry's existing comment in `Render()`), so pass
*registration order* must stay exactly as it is. Extractions move code into
private helpers called in the same order; they don't reorder or merge passes.

### Steps (one per turn: plan → diff → stop; Adrian tests, approves and commits)

0. **Done**: identified the function's structure and this breakdown.
1. Extract the per-frame prologue: `UpdateBuffersAndBindings()` (camera/lighting/
   material/texture-table/environment/composite buffer updates), shadow-cascade
   computation, frame bind-group `Update()` calls.
2. Extract the Compact-mode meshlet-draw-capacity computation and the GPU
   culling dispatch (CullClear/InstanceCull/InstanceCullReadback passes) into a
   method returning a small struct with what the raster passes need
   (`useCompactMode`, `compactionMode`, `argumentRanges`, `argsPerView`,
   `meshletCountViewOffset`, `cullArgsRG`, `cullCountRG`, `indirectBufferArgs`,
   `cullCountBuffer`, `mainViewByteBase`).
3. Extract each graphics-pass registration (PreDepth, the per-cascade Shadow
   loop, Sky+ForwardGeometry, DebugLines, Composite) into private methods
   taking that struct, called in the same order.
4. Extract the debug-culling-line update block.
5. Extract the Compile/Execute/Submit epilogue.
6. Final pass over the result: confirm `Render()` reads as an ordered list of
   calls; update `docs/architecture/` if the pass-registration shape is now
   worth documenting there.

## Progress

### Step 1 — extract the per-frame prologue

Moved three blocks out of `Render()` verbatim, in the same call order, with no
logic change:
- `UpdateBuffersAndBindings()` — the camera/lighting/material/texture-table/
  environment/composite buffer updates, previously an inline scoped block.
- `UpdateShadowCascadesIfNeeded(camera)` — the shadow-cascade computation,
  returning `hasShadowCastingLight` (previously a local `const bool`).
- `UpdateFrameBindGroups(frameIndex)` — the seven `BindGroup::Update()` calls.

`Render()`'s prologue (everything before `m_RenderGraph.Reset()`) now reads as
five calls instead of ~65 lines of inline code. No parameter structs needed
yet — each extracted block only needed `frameIndex` or the camera, already
local to `Render()`.

**Verification done**: diffed to confirm each extracted method's body is
byte-identical to the code it replaced, same call order preserved. **Not
done**: build/runtime validation (left to Adrian, per CLAUDE.md §1).

### Step 2 — extract meshlet-capacity computation + GPU culling dispatch

Moved the Compact-mode meshlet-draw-capacity fallback and the
CullClear/InstanceCull/InstanceCullReadback compute-pass registration (the
largest, highest-risk block: ~140 lines, lambdas capturing up to 12
variables) into `PrepareCullingAndSubmission(frameIndex, useGPUCulling,
hasShadowCastingLight, instanceCount, instanceBufferAddress, drawRanges)`,
returning a new `CullingSubmissionPlan` struct (`UseCompactMode`,
`CompactionMode`, `ArgumentRanges`, `ArgsPerView`, `MeshletCountViewOffset`,
`CullArgsRG`, `CullCountRG`, `IndirectBufferArgs`, `CullCountBuffer`,
`MainViewByteBase`) bundling everything the later raster passes read.

`Render()` now calls it once and re-binds the plan's fields to the same
local names the pass-registration lambdas already captured
(`useCompactMode`, `argumentRanges`, `argsPerView`, …), so none of the
PreDepth/Shadow/Sky+Forward/DebugLines/Composite pass code below it changed
at all — only the ~140-line block feeding them moved into its own method.
Mutates the same members as before (`m_MeshletDrawCapacitySupported`,
`m_LastFrameCullViews`, `m_FrozenMainCullView`, `m_CullStatsCache`,
`m_CullStatsViewCount`) with no change to what or when.

**Verification done**: traced every value the extracted block produces or
reads to confirm it's either a parameter, a member, or a `plan` field in the
new method, and that `Render()`'s re-bound locals keep every downstream
lambda's capture list unchanged. **Not done**: build/runtime validation
(left to Adrian).

### Steps 3-6 — pass registrations, debug lines, epilogue; done together

Adrian asked to finish T14 in one pass instead of stopping after each
remaining step (explicit one-time exception to CLAUDE.md §1's "never the
whole task in one go" rule, confirmed before starting). Steps 3-5 from the
Spec, plus a Step 6 pass to tie the result together:

- **New `FrameRasterResources` struct** (`HybridDeferredSceneRenderer.h`):
  flattens everything the three graphics-pass methods below read -- the
  geometry/instance addressing (`DrawStream`, `VertexBufferAddress`,
  `InstanceBufferAddress`, `IndexBuffer`, `DrawRanges`), the submission flags
  (`UseIndirect`, `UseGPUCulling`), and `CullingSubmissionPlan`'s fields
  copied in alongside them (`UseCompactMode`, `IndirectBufferArgs`,
  `CullCountBuffer`, `CullArgsRG`, `CullCountRG`, `ArgumentRanges`,
  `ArgsPerView`, `MeshletCountViewOffset`, `MainViewByteBase`). One struct
  instead of threading ~15 separate parameters through each pass method.
- **`AddPreDepthPass`**, **`AddShadowPasses`** (loops all cascades
  internally), **`AddForwardGeometryPass`** -- each registers exactly the
  `AddGraphicsPass` call it replaces, byte-for-byte, just reading from
  `resources.*` instead of the old separate locals. The per-lambda capture
  lists collapse to `[this, resources, ...]` (the struct is captured by
  value once instead of listing each field), which is both simpler and not
  a behavior change: the old lambdas already copied every one of these
  values into the closure by value.
- **`AddSkyPass`** -- unchanged body, now takes `sceneColorRG`/`sceneDepthRG`
  as parameters instead of closing over locals.
- **`UpdateDebugCullingLines(frameIndex, useGPUCulling)`** -- the
  `m_DebugVisualizeCulling && useGPUCulling` debug-line-fill block, now
  returning the vertex count instead of writing an out-parameter.
- **`AddDebugLinePass`** -- same `m_DebugVisualizeCulling && useGPUCulling`
  guard moved inside the method (an early return) instead of wrapping the
  call site.
- **`AddCompositePass`**, **`CompileAndSubmitFrame`** -- direct moves, no
  logic change.
- **`Render()`** now reads as: prologue calls (Step 1) -> submission-mode
  computation -> `PrepareCullingAndSubmission` (Step 2) -> fill one
  `FrameRasterResources` -> `AddPreDepthPass` -> `AddShadowPasses` ->
  `UpdateDebugCullingLines` -> `AddSkyPass` -> `AddForwardGeometryPass` ->
  `AddDebugLinePass` -> `AddCompositePass` -> `CompileAndSubmitFrame`. ~470
  lines down to ~98, with pass **registration order preserved exactly**
  (the constraint the Spec calls out: `RenderGraph::Compile()`'s
  same-attachment folding depends on it).

**Why this doesn't cost performance**: every extracted method is called
exactly once per frame (or, for `AddShadowPasses`, the same fixed
`ShadowCascadeCount` loop it already did inline) -- there's no new
per-instance or per-bucket work, no new heap allocation (the one addition,
`FrameRasterResources resources;`, is a stack-local struct of plain
data/handles, copied into a few lambda closures exactly as many of its
individual fields already were before), and no new virtual dispatch (plain
member functions, not `IRenderPass`-style objects, per CLAUDE.md §3). The
non-inlined function-call overhead these methods add is a handful of calls
per frame, not per draw.

**Coding standard check**: full-brace `if`/`for` preserved everywhere moved;
new methods follow the file's existing `Add<Name>Pass`/`Update<Name>`
naming; `FrameRasterResources` is plain data (no logic), matching CLAUDE.md
§3's "data and functions, not persistent pass objects" guidance; includes
unchanged (no new headers needed -- `std::span`/`std::array` already
available via `RenderScene.h`).

**Verification done**: diffed every moved block against its original to
confirm no logic changed, only where it lives and how it's parameterized;
confirmed `RenderGraph.AddGraphicsPass` call order in the new `Render()`
matches the original exactly (PreDepth, Shadow×N, Sky, ForwardGeometry,
DebugLines, Composite); confirmed each lambda still captures the same
*values* as before (now via one `resources` copy instead of listing each
field). **Not done**: build/runtime validation, and confirming the debug
views (culling lines, meshlet coloring) and both Compaction modes still
render identically -- all left to Adrian.

## Result

All 6 steps done. `HybridDeferredSceneRenderer::Render()` went from ~470
lines to ~98, now reading as a short ordered sequence of calls to 11 private
helper methods (3 from Step 1, 1 from Step 2, 7 from Steps 3-5), each named
for the concern it covers. Zero behavior change intended anywhere in this
task -- every extracted block is the original code, moved and
re-parameterized, not rewritten. `docs/architecture/render-graph.md`'s
"whole pipeline, end to end" section already describes Hybrid's registered
passes at the pass level (names, attachments, order), which this refactor
doesn't change, so it needed no update.

**Validation status: implemented; build/runtime validation pending.**
Specifically still needed from Adrian:
- A Debug build compiles clean.
- Hybrid's rendered image is unchanged against the pre-refactor baseline, in
  both Compaction modes (ZeroInstance and Compact) and with GPU Culling
  on/off.
- The two debug views this touched still work: "Debug: visualize culling"
  (frustums + AABBs) and the Compact-mode "meshlet draw capacity exceeded"
  fallback path.
- Vulkan validation stays clean (no new sync/layout messages from the
  RenderGraph pass registrations moving).
