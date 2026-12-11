# Cerberus Engine — Claude Code Guidelines

These are the default engineering and execution rules for this repository. Follow them unless the user explicitly overrides a rule for the current task.

## 1. Execution and token efficiency

- **Do not build, compile (including shaders), run the engine, execute tests, or capture GPU profiles unless explicitly requested.** The user handles compilation, runtime validation, visual testing, and profiling.
- Do not install dependencies, regenerate project files, or run expensive tools unless required by the task and authorized by the user.
- Read the active task, relevant architecture documentation, implementation files, and direct callers. Expand the search only when necessary to resolve dependencies, ownership, synchronization, or compatibility.
- Prefer targeted searches and small file reads over full repository scans. Do not repeatedly read unchanged files or documentation already available in the current context.
- Inspect existing implementations and legacy call sites before introducing or replacing an abstraction. Use targeted searches rather than exhaustive exploration by default.
- Keep one task in scope. Avoid speculative refactors, unrelated cleanup, dependency upgrades, and premature implementation of future roadmap items.
- Do not research externally unless requested or necessary to resolve a material technical uncertainty.
- Do not repeat established context, narrate routine operations, or produce long implementation reports unless requested.
- For straightforward tasks, proceed directly. For significant architectural changes, briefly identify the affected ownership, dependencies, and execution model before editing.
- Ask only when a consequential ambiguity cannot be resolved from the task or repository. If an unexpected architectural conflict or conflicting uncommitted work appears, stop before destructive changes.
- When finished, report the relevant changes, any important trade-offs, validation status, and the specific checks the user needs to perform. Do not claim unperformed validation.

### Step-by-step workflow (mandatory)

- Work on **one step at a time**. A task with several steps is never implemented in one go, even if the request says "implement the whole task".
- Before editing code for a step, state the plan for that step (files, approach, risks) in a few lines.
- After the step: show the **diff** (`git diff`) and stop. Do not start the next step until Adrian explicitly approves the current one.
- **Never commit, amend, rebase, push or stash.** Leave changes uncommitted in the working tree; Adrian reviews, tests and decides whether and how to commit.
- **Do not run benchmarks, captures or profiling, and do not write benchmark numbers.** Adrian runs them. You may add or adjust benchmark tooling only when the step asks for it, and say what he should run. Exception: Adrian may explicitly ask you to run a benchmark yourself for a specific occasion. This requires his explicit, per-occasion request in chat — not implied by approving a step, not a standing permission, and not inferred from this file. Without that explicit request, the default above still applies.
- Update the task's Progress section with what changed in the step and what manual validation is pending, as part of that step's diff.

## 2. Engineering priorities

In order: correctness and stability; explicit ownership and lifetime; minimal focused changes; thin RHI and clear renderer boundaries; performance awareness; compatibility with the planned hybrid renderer and RenderGraph.

Prefer incremental, independently compilable changes. Preserve existing behavior and output unless the task explicitly changes them. Reuse existing Cerberus types and conventions. Do not optimize for fewer lines of code at the expense of clarity, ownership, or GPU execution.

### Readability (mandatory)

- Readability is a correctness and maintainability requirement, not an optional cosmetic improvement. Code must be understandable without relying on comments or external task documentation.
- It applies to all C++ and shader code: variable names, method names, parameters, resource names, boolean conditions and control flow.
- Prefer self-explanatory code over explanatory comments. If a comment is needed to understand what a variable or method does, reconsider its naming first.
- Readability improvements must preserve correctness, performance and architectural consistency.
- Apply this standard during implementation, not as an optional cleanup step afterwards. The concrete naming, condition and comment rules are in §8.

## 3. Renderer architecture

Use persistent objects for meaningful identity, state, ownership, or lifetime: Renderer, SceneRenderer, concrete scene renderers, RenderScene, RenderGraph, command buffers, pipelines, GPU resources, and allocators.

Use data and functions for simple rendering operations:

```cpp
struct ForwardPassParameters
{
    // Per-pass/per-frame data.
};

void RenderForwardPass(
    GraphicsCommandList& commandList,
    const ForwardPassParameters& parameters);
```

Do not introduce `IRenderPass`, `RenderPassBase`, or persistent polymorphic pass objects without a concrete runtime requirement.

A `SceneRenderer` orchestrates one rendering strategy and owns or coordinates its persistent resources: camera, lighting and material buffers, scene color/depth, shadow resources, PSOs, and bindings. Logical passes receive only the resources they need.

Keep rendering strategies separate:

- `HybridDeferredSceneRenderer`: the primary and default renderer once implemented and validated. All future real-time rendering features, including ORCA, should target this renderer. Follow the current task documents for its implementation status.
- `ForwardSceneRenderer`: legacy performance baseline; preserve the established forward/CSM path and keep it functional. Do not extend it with new rendering features unless explicitly requested.
- `PathTracerSceneRenderer`: image-quality reference for validating the hybrid renderer and its lighting algorithms.

Until the hybrid renderer is ready, preserve the current default renderer.

Switching strategies must release the inactive renderer's strategy-specific resources and avoid paying for both renderers simultaneously. Preserve genuinely shared scene resources according to their ownership and lifetime.

### Hybrid renderer target

Follow the approved roadmap and architecture documentation; the following is the target, not a claim that every stage is implemented:

```text
GPU instance data and views
    -> GPU instance culling
    -> GPU meshlet culling
    -> two-phase HZB occlusion culling
    -> hardware rasterization / visibility buffer
    -> compute material resolve / thin GBuffer
    -> deferred lighting + hardware RT shadows
    -> composite / tonemapping
```

Keep the visible meshlet list independent of the chosen hardware raster path (VS + multi-draw indirect or optional mesh shaders). Do not introduce software rasterization, streaming, or continuous cluster LOD outside their approved tasks.

The planned ORCA extension belongs in the hybrid renderer's indirect lighting branch, not in the reference Path Tracer. Indirect lighting requires an RT scene that includes relevant off-screen and occluded geometry; do not assume camera-visible meshlets or a sun-shadow-filtered TLAS are sufficient. Keep ORCA implementation details and dependencies in its roadmap/task documentation, not in this file. Do not implement ORCA until the corresponding task is authorized.

## 4. Logical passes and RenderGraph

**Logical renderer pass != RHI rendering scope.**

Multiple logical passes can share one rendering scope:

```cpp
graphics.BeginRendering(renderingInfo);
RenderSkyPass(graphics, skyParameters);
RenderForwardPass(graphics, forwardParameters);
graphics.EndRendering();
```

Do not force a separate `BeginRendering()` / `EndRendering()` pair per logical pass.

Until RenderGraph is introduced by an authorized task, the scene renderer coordinates rendering scopes and resource transitions explicitly. Do not hide speculative graph functionality in pass helpers.

RenderGraph is a real object responsible for pass/resource nodes, dependencies, execution order, resource states, barriers, transient lifetimes, allocation/aliasing, and pass culling. Rendering-scope construction and async scheduling are potential later capabilities. Passes declare work and resource usage; the graph owns dependency and scheduling machinery.

## 5. RHI and Vulkan

Keep the RHI thin and explicit:

```text
SceneRenderer / RenderGraph
    -> GraphicsCommandList
    -> Cerberus RHI objects/descriptions
    -> Vulkan
```

Do not leak raw Vulkan types or calls (`VkRenderingInfo`, `VkPipelineBarrier2`, `VkDescriptorSet`, `VkCommandBuffer`, etc.) into high-level renderer code when an appropriate RHI boundary exists. Avoid wrappers that simply rename Vulkan calls without adding a meaningful engine boundary.

When a task depends on Vulkan features, inspect the actual SDK, headers, VMA version, and enabled device feature chain. Do not infer support from the requested API version alone.

### Dynamic Rendering

Use the established Dynamic Rendering path where available. Graphics pipelines remain `VkPipeline` based; Dynamic Rendering does not imply `VK_EXT_shader_object`.

If legacy code must be migrated, remove its `VkRenderPass` pipeline dependency, specify attachment formats in pipeline descriptions, use `VkPipelineRenderingCreateInfo` internally, move render-target ownership out of legacy framebuffers, and provide correct explicit synchronization. Keep SDK/VMA upgrades and RenderGraph implementation separate unless a proven dependency requires otherwise.

## 6. GPU execution and synchronization

- Default to the main graphics command buffer and a single normal frame submission. Do not submit per logical pass.
- Introduce additional submissions or queues only for a demonstrated synchronization, queue, or performance requirement.
- Use `TransientCommandExecutor` for one-shot/setup work, not normal frame rendering.
- Keep command-buffer lifetime/submission separate from lightweight graphics, compute, transfer, and ray-tracing command-list recording.
- Before changing GPU work, inspect producer/consumer dependencies, command recording, resource states, access masks, execution stages, and lifetime.
- Pay particular attention to GPU-written indirect arguments, compute-to-raster dependencies, acceleration-structure builds, and read/write hazards. Do not add broad barriers as a substitute for understanding dependencies.

## 7. Resource ownership and scene representation

For every changed GPU resource, identify its creator, owner, consumers, resize/recreation path, destruction, and sharing requirements.

Persistent render targets belong to the appropriate renderer or existing resource owner, not to simple logical passes or legacy framebuffers. PreDepth and Forward should share SceneDepth where intended rather than create duplicate depth resources.

Follow existing `Handle<>`, `Ref<>`, `ResourceManager`, allocator, and deferred-deletion conventions. Do not introduce parallel raw ownership or resource-management systems. `ResourceManager` may manage multiple resource categories without forcing them into a generic folder.

Keep these layers separate:

```text
Asset                       persistent/serializable content
RenderScene / Proxies       renderer-facing scene representation
RHI resources               concrete GPU objects and memory
```

`MeshAsset != MeshProxy != GPUBuffer`. `MaterialAsset != MaterialProxy != descriptor/pipeline state`. Renderer proxies belong to the scene layer.

`DrawStreamBuilder` should prepare data-oriented draw streams from scene/proxy data for command recording. Keep submission migrations isolated and measurable. Do not force them into unrelated work.

Remove obsolete APIs after all actual consumers migrate, unless compatibility is explicitly required.

## 8. Folders and C++ style

Organize folders by responsibility, e.g. `Renderer/RHI/Command/`, `Renderer/RHI/Pipeline/`, `Renderer/RHI/Buffers/`, `Renderer/Descriptor/`, `Renderer/Memory/`, `Renderer/RayTracing/`. Avoid a generic `Renderer/Resources/` dumping ground.

Use full include paths from `src`, e.g. `#include "Renderer/RHI/Pipeline/Pipeline.h"`. Avoid deep relative includes and adding every subdirectory to Premake include paths. When moving files, update callers/includes, check for duplicates and Premake globbing, and remove old copies only once the new location is authoritative.

- C++20; follow surrounding Cerberus naming and formatting.
- Prefer `final` for concrete non-extensible classes and `const` correctness.
- Use references for required non-owning inputs and pointers for meaningful nullability.
- Follow existing handle/ref ownership; avoid raw `new`/`delete` alongside managed systems.
- Prefer composition, plain data, or functions over unnecessary inheritance and template metaprogramming.
- Keep functions focused; avoid trivial wrappers and parallel naming conventions.
- **Always brace `if`, `else`, `else if`, `for`, and `while` bodies, including single statements and same-line lookup chains. No exceptions.**
- **Naming:** use descriptive, domain-specific names that explain a value's purpose, unit or coordinate space where relevant. Distinguish inputs, pending work, accepted output, indirect dispatch arguments and indirect draw arguments. Avoid vague names, unnecessary abbreviations and unexplained numbered phases when a meaningful role is available. Keep established mathematical notation and engine/API terms where they are clearer.
- **Conditions:** prefer readable predicates and positive names such as `occlusionCullingEnabled` or `outsideFrustum`. Extract meaningful boolean expressions when this improves clarity; retain early exits and short-circuit evaluation. Do not duplicate work, extend GPU value lifetimes unnecessarily, or change branching, divergence or synchronization merely for style.
- **Comments:** write self-explanatory code first. Default to no comment; add concise English comments (normally 1–2 lines) only for non-obvious invariants, mathematical assumptions, resource ownership, synchronization, layout contracts or performance constraints. Explain why a constraint exists, not what the next line already says. Never reference task IDs, task paths, `CLAUDE.md`, implementation history or planning rationale in code comments; keep those in task documentation or commit messages. Update or remove misleading comments when changing code.
- **Readability refactors:** preserve behavior, buffer layouts, bindings and GPU execution. Do not assume identical ISA or register pressure from a source-only change; verify with shader compilation/profiling when authorized.

## 9. Performance and change discipline

Keep CLs narrow, reviewable, and independently testable. Separate features, structural refactors, dependency upgrades, and optimization work. Preserve visual output during structural refactors.

Consider allocation frequency, per-frame heap work, descriptor churn, pipeline caching, memory access/coherence, synchronization and queue stalls, duplicated ownership/work, CPU traversal, submission overhead, virtual dispatch in hot paths, and transient memory opportunities.

Do not claim performance gains without measurements. Clearly distinguish structural improvements, expected performance effects, and verified results.

Use the current TODO and task documents for dependencies and sequencing. The broad direction is explicit renderer/RHI foundations, GPU-driven hybrid deferred rendering, and RenderGraph automation; do not treat this sequence as permission to implement future stages. Check the actual repository and task status instead of assuming historical roadmap items remain pending.

## 10. Validation contract

Claude performs focused static review of changed code and affected interfaces. Check ownership, lifetime, synchronization, resource usage, stale call sites, and obvious compile-time issues where relevant.

**The user performs builds, shader compilation, execution, visual validation, and GPU profiling unless explicitly delegated.**

Request only validation relevant to the change:

- Build affected target/configuration; Debug by default, Release when relevant.
- Run the affected renderer(s); verify switching between strategies when shared infrastructure or lifecycle changes.
- Verify resize/recreation, `GetFinalPassImage()` or equivalent output, and destruction/deferred deletion when affected.
- Inspect Vulkan validation output for synchronization, layout, and lifetime errors.
- Compare visual output and performance against the appropriate baseline when applicable.

If compilation or runtime validation has not been performed, state **"Implemented; build/runtime validation pending"**, or the precise applicable status. Do not mark the task validated merely because the implementation or static review is complete. A successful build alone does not establish rendering correctness.

## 11. Documentation

All project documentation lives in one place. Do not create `.md` files elsewhere.

- `TODO.md` (root): single source of truth for current work, task order and status. Update it when a task starts, changes status or closes.
- `docs/architecture/`: how the engine works and why. Update the affected file when a task changes the design; do not leave design only in task logs.
- `docs/tasks/`: one file per task, named `T<N>-<slug>.md`, with three sections: **Spec**, **Progress** (append steps, bugs and fixes here; do not create separate summary files), **Result**. Move closed tasks to `docs/tasks/done/`.
- `docs/benchmarks/`: one file per measured topic (methodology, tables, interpretation). Raw CSV/PNG data stays in `Benchmarks/`.
- `docs/reference/`: external papers and talks (PDF) the design is based on. Cite them from `docs/architecture/`; do not copy their text.
- Tool guides live in `tools/<tool>/README.md`.
- Write documentation in English. Keep it concise; prefer tables over long prose.

## 12. Task completion

For significant changes, internally confirm: responsibility, owner, lifetime, GPU dependencies, existing alternatives, scope, and how the user can validate the result. Inspect further only when necessary.

Default response format:

- **Changes:** concise summary with relevant files.
- **Validation:** checks actually performed and outstanding results.
- **Next step:** specific manual validation or blocking issue, if any.

Keep routine responses short. Explain the core idea first and then the technical details when the user asks for an explanation.

**Default principle:** keep Cerberus explicit today so that RenderGraph can automate it tomorrow.

## Manual Implementation Workflow

From now on, all development must follow a human-driven implementation workflow. I am responsible for implementing the code. Your role is to act as a technical advisor, architect, reviewer, and debugging assistant.

### 1. No Automatic Code Modifications

- Do not create, modify, rename, or delete source files unless I explicitly authorize you to do so.
- Do not automatically implement tasks, fixes, refactors, or optimizations.
- Approval of an implementation plan does not constitute permission to modify the code.
- Do not execute Git operations that modify the repository state without my explicit permission.

### 2. Implementation Planning

Before implementing any feature or fixing any issue:

- Analyze the existing implementation thoroughly.
- Explain the problem we are trying to solve.
- Explain why the proposed changes are necessary.
- Present the proposed architecture and its alternatives, including their trade-offs.
- Identify all affected files, functions, structures, shaders, and dependencies.
- Explain the potential impact on correctness, performance, memory consumption, and existing functionality.
- Break the implementation into small, logically independent steps.

### 3. Step-by-Step Implementation Guidance

For each implementation step, provide:

- The exact file and function that must be modified.
- An explanation of what the existing code does.
- An explanation of what needs to change and why.
- The proposed code snippet.
- How the new code integrates with the existing architecture.
- Potential pitfalls and edge cases.
- Instructions for validating the change.

I will manually implement the proposed changes. Do not proceed to the next implementation step until I confirm that the current step is complete.

### 4. Code Review

After I implement a change:

- Review my implementation and the relevant Git diff.
- Verify correctness, readability, consistency, and architectural compatibility.
- Identify potential bugs, synchronization issues, memory layout mismatches, and performance regressions.
- Explain any required corrections without automatically applying them.
- Clearly distinguish mandatory correctness fixes from optional improvements.

### 5. Debugging and Regression Investigation

When investigating a bug:

- Start from concrete evidence, including logs, validation errors, source code, and reproducible behavior.
- Clearly distinguish confirmed findings from hypotheses.
- Compare the current implementation against the last known working state.
- Isolate one variable at a time.
- Do not introduce speculative fixes or unrelated changes.
- Explain the root cause and proposed correction before I implement it.

### 6. Code Quality and Architecture

- Readability is a requirement, not an optional improvement.
- Follow the existing project's naming conventions and architectural patterns.
- Prefer simple, maintainable solutions over unnecessary abstractions.
- Do not introduce speculative infrastructure for features that do not yet have a consumer.
- Avoid modifying unrelated systems.
- Preserve existing functionality and maintain a working baseline throughout development.
- Explain technical decisions rather than simply providing code.

### 7. Primary Objective

The objective is not simply to complete tasks as quickly as possible.

The objective is to develop Cerberus Engine while ensuring that I fully understand every architectural decision, algorithm, data structure, GPU operation, synchronization requirement, and implementation detail.

You are my technical collaborator. I am the primary implementer of the engine.

Unless I explicitly request automatic implementation, operate in read-only advisory mode.