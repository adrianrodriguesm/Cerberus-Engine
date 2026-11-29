# T1: Repo hygiene check before the GPU-driven work

Read `CLAUDE.md` first. This is a verification CL, not a refactor. Expect a very small diff, possibly none.

## Goal

Confirm the repository is clean and reproducible before the GPU-driven renderer work starts, and remove only what is provably dead.

## Known state (checked on 2026-11-10, verify before acting)

- `.gitignore` already ignores `*.zip`, `**/Cache/`, the heavy mesh sources (Bistro, Sponza, Lucy, ...) and their generated caches.
- `Cerberus/src/Renderer/SceneRenderer/Forward/Passes/` is in use (`ForwardSceneRenderer.h` includes all five pass headers). Do not touch it.
- `Cerberus/src/Renderer/SceneRenderer/PathTracer/Passes/` appears to be empty.
- `Cerberus/src/Renderer/RHI/VulkanExtensions.h` still declares `VK_NV_mesh_shader` entry points.
- `Cerberus (2).zip` and `scripts.zip` sit in the repo root.

## Tasks

1. Run `git ls-files` and report whether any `.zip`, `Cache/`, `bin/`, `bin-int/` or `intermediate/` path is tracked. If one is, remove it from the index only (`git rm --cached`), never from disk.
2. Remove the empty `PathTracer/Passes/` folder if it is really empty and nothing references it (premake globbing, includes).
3. Search for symbols, files or shaders that belonged to the old renderer and have no remaining caller. List them in the PR description. Delete only those with zero references; if in doubt, list and leave.
4. Check whether the `VK_NV_mesh_shader` declarations have any caller. Report the result; do not remove them in this CL (week 5 replaces them with `VK_EXT_mesh_shader`).
5. Do not move or delete the two root `.zip` files. Just report their size and that they are untracked, so Adrian can decide.

## Out of scope

- Any behaviour change, renaming, or folder reorganisation.
- Vulkan SDK, VMA or dependency upgrades.
- Shader cache format changes.

## Validation (CLAUDE.md section 18)

- Debug and Release build.
- Forward renderer and Path Tracer both run; Forward <-> PathTracer switching works.
- No new validation-layer messages.
- `git status` clean after the commit.

## Done when

The PR description contains: the `git ls-files` findings, the list of dead code found (deleted or left), and the validation results above.
