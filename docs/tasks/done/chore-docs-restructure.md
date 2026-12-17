# Chore — Centralise the documentation into `docs/`

Documentation-only task. **Do not touch code, shaders or the build.** Use `git mv` so history is kept; one commit at the end (or one per block, if you prefer to review in parts). Do not compile.

## Target layout

```text
CLAUDE.md
TODO.md                      <- status and order of tasks (already written)
README.md                    <- update links
docs/
  architecture/              <- how it works and why (stable)
  tasks/                     <- one file per active task (spec + "Progress" + "Result")
    done/                    <- closed tasks
  benchmarks/                <- one file per measured topic
tools/<tool>/README.md       <- each tool's guide, next to its code
Benchmarks/                  <- raw CSV/PNG data only (no .md)
```

Already written (do not regenerate): `TODO.md`, `docs/architecture/hybrid-renderer.md`, `docs/architecture/gpu-driven-pipeline.md`, `docs/architecture/ray-tracing.md`, `docs/architecture/orca.md`, this file and the "Documentation" section of `CLAUDE.md`.

## Moves (`git mv`, no rewriting)

| From | To |
|---|---|
| `Cerberus/docs/RendererArchitecture.md` | `docs/architecture/renderer-architecture.md` |
| `Cerberus/docs/RenderGraph.md` | `docs/architecture/render-graph.md` |
| `Cerberus/docs/PathTracerDenoiserGapAnalysis.md` | `docs/architecture/path-tracer-denoiser.md` |
| `Cerberus/docs/tasks/T1-repo-hygiene.md` | `docs/tasks/done/T1-repo-hygiene.md` |
| `Cerberus/docs/tasks/T2-benchmark-capture.md` | `docs/tasks/done/T2-benchmark-capture.md` |
| `Cerberus/docs/benchmarks/week2-instance-culling.md` | `docs/benchmarks/instance-culling.md` |
| `docs/benchmarks/week1-baseline.md` | `docs/benchmarks/forward-baseline.md` |
| `docs/benchmarks/bistro-inspection.md` | `docs/benchmarks/bistro-inspection.md` (stays) |
| `docs/benchmarks/bistro-alpha-masking.md` | `docs/benchmarks/alpha-masking.md` |
| `docs/GPUStressTest.md` | `tools/gpu-stress/README.md` |

## Merges (one file per task; keep all technical content, remove duplicates)

Each task file has 3 sections: **Spec** (the original assignment), **Progress** (chronological log of steps, bugs found and fixes) and **Result** (final state, links to its benchmark). Remove repeated text between the summaries; do not lose data, numbers, bugs or decisions.

| Sources | Destination |
|---|---|
| `Claude outputs/cerberus-T3-geometry-pool.md` | `docs/tasks/done/T3-geometry-pool.md` (Spec only; Result = "Done", link to `gpu-driven-pipeline.md`) |
| `Claude outputs/cerberus-T4-instances-indirect.md` | `docs/tasks/done/T4-instances-indirect.md` (same) |
| `Claude outputs/cerberus-T5-bistro-baseline.md` + `docs/benchmarks/t5-redesign.md` + `docs/benchmarks/t5-benchmark-pairs.md` | `docs/tasks/done/T5-bistro-baseline.md`. If `t5-benchmark-pairs.md` describes benchmark methodology, it goes into `docs/benchmarks/forward-baseline.md` instead |
| `Cerberus/docs/tasks/T6-hybrid-gpu-instance-culling.md` + `T6-step1-resumen.md` + `T6-steps2-4-resumen.md` | `docs/tasks/done/T6-gpu-instance-culling.md` |
| `Cerberus/docs/tasks/T6-instancecull-explicado.md` | Its explanation of the shader goes into the "Culling" section of `docs/architecture/gpu-driven-pipeline.md`, as a **"How InstanceCull works"** subsection. Do not duplicate what that section already says |
| `Cerberus/docs/tasks/T7-meshlets.md` + `T7-step0-resumen.md` | `docs/tasks/T7-meshlets.md` (Spec = current T7; Progress = step-0 summary; Result = empty until it closes) |
| `docs/BenchmarkVisualizationGuide.md` | Merge into `tools/benchmark-powerbi/README.md` (it already exists; do not duplicate) |
| `Claude outputs/cerberus-T6-gpu-instance-culling.md` | Do not use: it is an older copy of the T6 spec. Delete |

## Deletions after the moves (`git rm` or removing empty folders)

- `Cerberus/docs/` (should end up empty).
- `Claude outputs/` (whole folder).
- `docs/BenchmarkVisualizationGuide.md`, `docs/benchmarks/t5-*.md` once merged.
- `Benchmarks/` keeps only data (`.csv`, `.png`, run folders). If there is any `.md`, it goes to `docs/benchmarks/`.

## Links

- `README.md`: the 3 links to `Cerberus/docs/...` → `docs/architecture/render-graph.md`, `docs/architecture/renderer-architecture.md`, `docs/architecture/path-tracer-denoiser.md`. Add a line pointing to `TODO.md` and `docs/architecture/hybrid-renderer.md`.
- Search for relative links between docs (`grep -rn "\.md" docs tools README.md TODO.md`) and fix the ones that break with the moves. Also search for references in code comments (`grep -rn "docs/tasks\|docs/benchmarks" Cerberus/src Cerberus/Resources`) and update them; it is a text change in a comment, not a code change.
- `tools/` scripts that write CSVs or reports into `docs/` or `Benchmarks/`: check that their paths still exist.

## Acceptance criteria

- `git status` only shows docs moved/merged/deleted, `README.md`, and comments with paths. No `.cpp/.h/.glsl/.lua` changed except for comments.
- No `.md` left outside `docs/`, `tools/<tool>/README.md`, the root (`README.md`, `CLAUDE.md`, `TODO.md`, `LICENSE`) and `vendor/`.
- No broken link to a moved `.md` (list the ones checked).
- Short summary: final table of moved/merged/deleted files and any content you could not place.
