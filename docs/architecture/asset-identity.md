# Asset Identity and Texture Residency

## Identity

| Concept | Rule |
|---|---|
| Identity key | Case-folded canonical absolute path (`FileSystem::CanonicalizeAssetPath`): resolves `.`/`..`, symlinks, separators, relative vs absolute |
| Internal asset | Lies under `FileSystem::GetProjectRoot()`; stored project-relative with `/` (e.g. `Resources/Textures/a.tif`) |
| External asset | Outside the project root (including engine-root assets); stored as canonical absolute path |
| Resolution | Every file access goes through `FileSystem::ResolveAssetPath`, including the `FileSystem` mutating ops (create/move/copy/rename/delete/exists/explorer) and the Content Browser; never CWD-relative |
| Handle | Random 64-bit `AssetHandle`, persisted in `AssetRegistry.cregistry`; never derived from content |
| Duplicates | `AssetRegistry` keeps every handle (serialized references must keep resolving). Path lookups return the primary handle (first added, lowest numeric on promotion). `FindDuplicateGroups()` reports them |
| Missing files | Registry rows are never dropped because the file is absent; the entry is kept with `PathUnresolved = true` and written back unchanged |

## Reconciliation

`tools/asset-identity-migrate` (see its README) merges duplicate handles offline: it rewrites
references in `.cmaterial/.cscene/.cmesh/.meta/.cinstances` to a surviving handle, backs up
everything first and validates afterwards. Dry-run is the default. Orphaned handles (referenced
but absent from the registry) are not recoverable by the tool; explicit reimport re-resolves
slots whose handle is 0, unregistered or `PathUnresolved`.

## Texture CPU residency

| Layer | Owns |
|---|---|
| `TextureAsset` metadata | width, height, format, mip layout, alpha flag, handle; valid whether or not pixels are resident (`Loaded()` = decoded once) |
| `TextureAsset` pixels | decoded CPU buffer; `CpuPixelResidency::ReleaseAfterUse` (default) frees it when the last `PixelLease` ends, `Persistent` keeps it |
| `PixelLease` | RAII guard from `AcquirePixels()`; re-decodes from disk if released; pixels stay valid while the lease lives |
| `Texture2D` | GPU image only; uploads from the lease directly (no intermediate CPU copy) |

Upload: the staging buffer is created, copied into, submitted with `SubmitAndWait` and destroyed
inside `Texture2D::Invalidate`, so it outlives the GPU transfer; the source lease outlives the whole constructor.
The first decode happens on asset load; the pixels are freed after the first upload (or on `ReleasePixels()`).
Linear and sRGB registrations of the same asset share one decode: a second registration finds the
pixels either still resident or re-decodes them (counted in `texture_cpu_pixel_reloads`).

`TextureCube` takes caller-owned pixels and uploads them straight from that pointer during construction (no copy, no lease).

Not implemented: texture compression, virtual texturing, streaming.

## Diagnostics

`AssetMemoryDiagnostics` writes these to the benchmark CSV header and logs duplicate identities at startup.

| Key | Meaning |
|---|---|
| `texture_cpu_resident_bytes/count` | persistent decoded pixels now |
| `texture_cpu_pixel_reloads` | re-decodes after release |
| `texture_staging_current/peak/total_bytes`, `texture_upload_count` | temporary upload allocations |
| `asset_duplicate_identity_groups/handles` | files registered under more than one handle |
| `texture_gpu_redundant_registrations/base_level_bytes` | GPU textures duplicating another registration of the same file and colour space |
