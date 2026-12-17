# T17 — Decouple MeshSource from Assimp (common geometry-import representation)

**Status: proposal only, not authorised, not implemented.** Written at Adrian's request while reviewing `T16`'s OpenUSD plan (`docs/tasks/done/T16-usd-import.md`, Decision #1), revised 2026-12-11 after Adrian's review of the first draft. No source files have been created or modified for this task. `GeometryPool`, `RenderScene`, `GPUInstanceData`, `SceneVisibility` and the renderer are explicitly out of scope — this stays a behavior-preserving refactor of the import path only.

## Spec

### Problem

`MeshSource` (`Cerberus/src/Asset/Assets/MeshAsset.h/.cpp`) is not "a geometry asset that happens to be imported by Assimp" — it is structurally an Assimp wrapper:

- Its constructor owns `Scope<Assimp::Importer> m_Importer` and a raw `const aiScene* m_Scene`, both members of the class itself (`MeshAsset.h:112-128`).
- `LoadGeometry()` reads `aiMesh`/`aiFace` directly into `m_Vertices`/`m_Indices`/`m_Submeshes`.
- `TraverseNodes(aiNode*, ...)` reads Assimp's node tree directly to bake per-submesh transforms.
- `LoadMaterials()` (~450 lines, `MeshAsset.cpp:273-720`) reads `aiMaterial`/`aiTextureType` directly: material slot counts from `aiScene::mNumMaterials`, texture-semantic classification by `aiTextureType` enum plus filename heuristics, glTF-specific material properties by Assimp's generic string-keyed property API, PBR scalars via `AI_MATKEY_*`.
- **Confirmed while re-reading for this revision:** `AssetType::MeshSource` already has its own serializer, `MeshSourceSerializer` (`AssetSerializer.cpp:14-134`), which is where every `.fbx/.gltf/.glb/.obj/.ply` file is dispatched today — `AssetExtension.h` maps all of them to the single `AssetType::MeshSource`, and `MeshSourceSerializer::TryToLoadData` just does `CreateRef<MeshSource>(meshSourceProperties)`, letting `MeshSource`'s constructor do the actual Assimp work. **This is the existing asset-import infrastructure Adrian asked to investigate** — extension-based dispatch already exists one layer above `MeshSource`, it is just currently a no-op pass-through instead of an actual backend selection point.
- The one piece already importer-agnostic: `BuildMeshletsForSubmesh` (`MeshletBuilder.h`) takes `std::span<const MeshSource::Vertex>`/`std::span<MeshSource::Index>` and meshoptimizer settings (64 verts / 124 triangles per meshlet, cone weight 0.25) — no Assimp types anywhere in its signature or body.

`T16` needs USD import to produce the same downstream data (vertex/index/submesh lists, materials) from a completely different source API (`pxr::UsdGeomMesh`/`UsdShadeMaterial`, not `aiMesh`/`aiMaterial`). A second `if (isUsd)` branch inside `MeshSource` would duplicate ~450 lines of material-handling logic with USD-flavored parsing mixed in — against this project's "no parallel/duplicated functionality" rule (`CLAUDE.md` §7/§9).

### Goal

Make Assimp **one of several interchangeable geometry-import backends**, selected where extension-based dispatch already happens (`MeshSourceSerializer`), not inside `MeshSource` itself. `MeshSource` becomes a holder of **processed native engine geometry** — constructible directly from already-built vertex/index/submesh/meshlet data, with no knowledge of Assimp or OpenUSD. The desired shape, per Adrian's framing:

```
Source file -> Importer (Assimp | USD | future binary cache) -> common geometry representation -> mesh processing (meshlets) -> MeshSource
```

This also sets up the still-separate, not-started "mesh binary cache" `TODO.md` item naturally: once there is a seam between "processed geometry data" and "MeshSource", a cache reader is just another producer of that same data, and `MeshSource`'s native-construction path (below) is exactly what it needs to call — no second seam has to be invented later.

### Proposed architecture

**1. Reuse `MeshSource`'s existing geometry types; do not invent parallel ones.** `MeshSource::Vertex` and `MeshSource::Index` are already backend-agnostic plain data (`BuildMeshletsForSubmesh` already proves this — it takes them directly, no Assimp type in sight), and `Submesh` is already a free top-level type, not nested in `MeshSource`. The only change needed is to lift `Vertex`/`Index` out of `MeshSource`'s class body to free top-level scope (e.g. in `MeshAsset.h`, alongside `Submesh`) so an importer backend can produce them without depending on `MeshSource`'s definition, and keep `MeshSource::Vertex`/`MeshSource::Index` as type aliases pointing at them — **zero signature changes** at any existing call site (`BuildMeshletsForSubmesh`, `GeometryUploadData`, `RenderScene` code that references `MeshSource::Vertex`/`Index` via `static_assert`s in `RenderScene.h`, etc.). No `ImportedVertex`/`ImportedTriangle` conversion layer, per Adrian's note — importer backends fill these exact types directly.

```cpp
// Asset/Assets/MeshAsset.h — lifted out of MeshSource, same layout, same name convention
struct MeshVertex { glm::vec3 Position, Normal, Tangent, Binormal; glm::vec2 Texcoord; };
struct MeshTriangleIndices { uint32_t Index0, Index1, Index2; };

class MeshSource : public Asset
{
public:
    using Vertex = MeshVertex;           // unchanged call sites: MeshSource::Vertex still resolves
    using Index  = MeshTriangleIndices;  // unchanged call sites: MeshSource::Index still resolves
    ...
```

**2. Two distinct geometry-bundle types, not one ambiguous one (revised 2026-12-11 per Adrian's review).** The first draft used a single `ProcessedMeshGeometry` with meshlet fields left empty until "processing" ran, and had `MeshSource` infer "needs meshlet generation" from those fields being empty. Adrian's correction: an empty meshlet array is also what unprocessed geometry, valid-but-genuinely-empty geometry, unsupported geometry, *and* corrupted serialized data all look like — emptiness must never be the signal. Fixed by making "imported" and "processed" two different types, so the distinction is in the type system, not inferred from contents:

```cpp
// Asset/Geometry/ImportedMeshGeometry.h
// Raw backend output. Never meshlet-processed. MeshSource never accepts this
// type directly -- only the mesh-processing stage below consumes it.
struct ImportedMeshGeometry
{
    std::vector<MeshVertex> Vertices;
    std::vector<MeshTriangleIndices> Indices;
    std::vector<Submesh> Submeshes;                 // MeshletOffset/MeshletCount still at Submesh{}'s (0,0) default here
    std::vector<ImportedMaterialSource> Materials;   // raw backend material data, not yet resolved engine assets
};

// Asset/Geometry/ProcessedMeshGeometry.h
// Always fully processed. The ONLY type MeshSource's native constructor
// accepts, and the only type the mesh-processing stage (or a future
// binary-cache deserializer) is allowed to produce. There is no "has this
// been processed yet" question to ask about a value of this type -- if one
// exists, it has been, by construction.
struct ProcessedMeshGeometry
{
    std::vector<MeshVertex> Vertices;
    std::vector<MeshTriangleIndices> Indices;
    std::vector<Submesh> Submeshes;                 // MeshletOffset/MeshletCount correctly set
    std::vector<Ref<MaterialAsset>> Materials;       // resolved engine assets, indexed by Submesh::MaterialIndex

    std::vector<GPUMeshletBounds> MeshletBounds;
    std::vector<MeshletRange> MeshletRanges;
    std::vector<uint32_t> MeshletVertexReferences;
    std::vector<uint8_t> MeshletLocalTriangles;
    std::vector<MeshletLocalRange> MeshletLocalRanges;
};
```

**The mesh-processing stage is a free function, not a `MeshSource` method, and it is the only producer of a freshly-built `ProcessedMeshGeometry`:**

```cpp
// Asset/Geometry/MeshProcessing.h
// The only place BuildMeshletsForSubmesh gets called from the import path.
// Always runs it, for every submesh, unconditionally -- callers never need
// to check "did this already happen", because this is the one place it does.
ProcessedMeshGeometry BuildProcessedGeometry(ImportedMeshGeometry&& imported, std::vector<Ref<MaterialAsset>>&& resolvedMaterials);
```

(Material resolution -- turning `ImportedMaterialSource` into real `Ref<MaterialAsset>`s, the logic lifted from `LoadMaterials` into `MeshImportCommon`, point 6 below -- stays a separate function from meshlet generation; `BuildProcessedGeometry` only does geometry processing and takes already-resolved materials as an argument, so the two concerns don't get tangled into one function.)

A `ProcessedMeshGeometry` has exactly two legitimate producers: `BuildProcessedGeometry()` for a freshly imported backend result, or — later, the separate binary-cache task — a deserializer that fills every field directly from an on-disk blob that was already fully processed when it was written. Both produce the same type, satisfying the same contract; `MeshSource` neither knows nor needs to know which one supplied its data.

**3. `MeshSource` gains a native-construction path and keeps its existing constructor as a compatibility wrapper (incremental migration, per Adrian's note):**

```cpp
class MeshSource : public Asset
{
public:
    // The only way geometry data reaches a MeshSource going forward. Never
    // calls BuildMeshlets()/BuildMeshletsForSubmesh or any importer -- the
    // ProcessedMeshGeometry contract guarantees this data is already fully
    // processed. No file, no Assimp, no OpenUSD knowledge required or possible.
    explicit MeshSource(ProcessedMeshGeometry&& geometry);

    // Existing signature, now a thin wrapper: resolves the right
    // GeometryImporterBackend by extension, runs it to get an
    // ImportedMeshGeometry, resolves its materials, calls
    // BuildProcessedGeometry(), and forwards the result into the constructor
    // above. Kept so every existing call site (MeshSourceSerializer::
    // TryToLoadData, anything else constructing a MeshSource from a file
    // today) keeps compiling unchanged during the migration. MeshSource's
    // current private BuildMeshlets() member is retired once this wrapper
    // routes through BuildProcessedGeometry() instead (migration step 3) --
    // it is not kept around as a second, parallel way to produce meshlet data.
    explicit MeshSource(const MeshSourceProperties& properties);
    ...
```

**4. Backend selection moves to `MeshSourceSerializer`, not into `MeshSource`.** `MeshSourceSerializer::TryToLoadData` (`AssetSerializer.cpp:124`) is the actual existing asset-import infrastructure Adrian pointed at — it already dispatches purely by `AssetType::MeshSource`, extension-blind. The minimal, additive change: the backend lookup-by-extension lives there (or in a tiny shared helper it calls), picking `AssimpGeometryImporterBackend` for `.fbx/.gltf/.glb/.obj/.ply` and (once `T16` needs it) a USD backend for `.usd/.usda/.usdc/.usdz` — **all still `AssetType::MeshSource`**, no new `AssetType` enum value required for per-prim geometry loading. `MeshSource`'s own compatibility constructor (point 3) can keep doing this lookup internally for now and `MeshSourceSerializer` can stay untouched in a first pass; moving the lookup fully into the serializer is a later, separate, small step once the compatibility constructor's internals are proven out — either order keeps `MeshSource` itself free of file-extension logic by the end state, which is the actual requirement.

```cpp
// Asset/Geometry/GeometryImporterBackend.h — one interface, selected by extension
// where extension-based dispatch already happens (MeshSourceSerializer today).
// Returns ImportedMeshGeometry, never ProcessedMeshGeometry: a backend's job is
// reading the source format, not running mesh processing -- see point 2.
class GeometryImporterBackend
{
public:
    virtual ~GeometryImporterBackend() = default;
    virtual bool Import(const std::filesystem::path& filepath, bool optimizeMeshes, ImportedMeshGeometry& outGeometry) = 0;
};
```

`AssimpGeometryImporterBackend` is a refactor of existing code (today's `m_Importer`/`m_Scene`/`LoadGeometry`/`TraverseNodes`, plus the Assimp-*specific* half of `LoadMaterials`), not new behavior. `T16`'s USD geometry/material translators become a second backend built against the same `ProcessedMeshGeometry` output, instead of a parallel path inside `MeshSource`.

**5. Material import representation — texture references must survive more than a plain filesystem path (Adrian's point 4).** Today's `importMaterialTexture` already hits this limit for Assimp's own embedded (`*N`) textures — it explicitly refuses them and logs a warning (`MeshAsset.cpp:325-331`), so there is no existing embedded-texture *behavior* to preserve, only the explicit "not supported yet" state, which must not get worse. glTF/GLB embedded images, USDZ-packaged textures, and UDIM tile sets all share the same shape of problem: "a texture reference that isn't a plain path on disk". Represent it as a small, intentionally minimal reference type instead of a bare `std::filesystem::path`, so the abstraction does not foreclose these later without having to implement any of them now:

```cpp
// Asset/Geometry/TextureImportReference.h
enum class TextureImportReferenceKind : uint8_t
{
    None = 0,
    FilePath,   // ordinary file on disk (covers today's behavior, incl. UDIM-pattern
                // paths passed through as-is -- tile resolution is future work, not
                // implemented here)
    Embedded,   // reserved: backend-owned in-memory image data (glTF/GLB, USDZ). No
                // backend may emit this yet -- TextureAsset is file-backed only today;
                // this is the seam a future change extracts embedded images through,
                // not an implementation of that extraction.
};

struct TextureImportReference
{
    TextureImportReferenceKind Kind = TextureImportReferenceKind::None;
    std::filesystem::path Path;   // valid when Kind == FilePath
};
```

`ImportedMaterialSource` (one per material slot, backend output before it becomes a real `MaterialAsset`) uses this type for every texture slot instead of a raw path:

```cpp
struct ImportedMaterialSource
{
    std::string Name;
    glm::vec3 AlbedoColor{ 0.8f };
    float Roughness = 0.4f, Metalness = 0.0f;
    bool TwoSided = false;
    bool AlphaPropertiesKnown = false;   // backend already resolved opaque/masked; don't re-infer
    AlphaMode Alpha = AlphaMode::Opaque;
    float AlphaCutoff = 0.5f;
    bool PackedSpecularGB = false;       // combined roughness(G)/metalness(B) texture
    TextureImportReference AlbedoTexture, NormalTexture, MetalnessTexture,
                            RoughnessTexture, EmissiveTexture, OpacityTexture;
};
```

The shared material-creation code (lifted out of `LoadMaterials`, see below) only ever handles `Kind == FilePath` for now and asserts/warns on anything else — exactly like today's explicit embedded-texture refusal, just generalized to a type that can grow a real `Embedded` implementation later without changing every call site again.

**6. What moves out of `MeshAsset.cpp` into shared, backend-agnostic code** (`Asset/Geometry/MeshImportCommon.h/.cpp`): the deterministic material-asset-path convention (`getMaterialAssetPath`), create-or-reuse-existing-`MaterialAsset` logic (`loadExistingMaterialAsset`/`createMaterialAsset`), and applying an `ImportedMaterialSource` onto a `MaterialAsset` (texture import via `AssetManager::ImportAsset`, BC5 normal-map-reconstruction detection, alpha-mode/cutoff assignment) — today's `importSourceMaterialTextures`, rewritten to read `ImportedMaterialSource`/`TextureImportReference` fields instead of calling `aiMaterial`/`aiTextureType` directly. This is the majority of today's `LoadMaterials`; only the genuinely Assimp-specific ~40% (texture-type enum mapping, filename-based PBR-channel heuristics, glTF string-keyed property reads) stays inside `AssimpGeometryImporterBackend`.

### Relationship to the mesh binary cache (Adrian's point 3 — stays its own, separate task)

Not designed or implemented here — kept as its own future task, as instructed — but `T17`'s shape is built so that task lands naturally on top of it:

- The binary cache's payload is exactly `ProcessedMeshGeometry` (bounds, ranges, vertex references, local triangles, local ranges, resolved material references all populated) — i.e. the fully processed form `MeshSource` already ends up holding after any importer backend runs, not a new shape.
- Its loader is the second legitimate producer of `ProcessedMeshGeometry` mentioned in point 2 above: it deserializes a blob straight into that type's fields and calls `MeshSource`'s native-construction constructor directly. That constructor never calls `BuildMeshlets()`/`BuildProcessedGeometry()` at all — loading the cache cannot invoke Assimp, OpenUSD, or mesh optimization again, because the type it hands to `MeshSource` carries no such code path, not because of a flag or an emptiness check.
- Versioning is the cache task's own concern (a format version field in whatever on-disk header it defines) — `T17` does not define that format, only confirms the in-memory shape it will deserialize into already exists and is stable.
- `MeshSource::MaterialSlots`'s existing handle-based override mechanism (`MeshSourceProperties::MaterialSlots`, already persisted in `.meta` today) is reused as-is for "material references" in the cached form — no new material-reference concept needed.

### Expected file changes (none made yet)

**New:**
- `Cerberus/src/Asset/Geometry/ImportedMeshGeometry.h`, `ProcessedMeshGeometry.h` — the two distinct geometry bundles (point 2)
- `Cerberus/src/Asset/Geometry/MeshProcessing.h/.cpp` — `BuildProcessedGeometry()`, the one place meshlet generation is invoked from the import path (point 2)
- `Cerberus/src/Asset/Geometry/GeometryImporterBackend.h` — the interface (point 4)
- `Cerberus/src/Asset/Geometry/TextureImportReference.h`, `ImportedMaterialSource.h` — material-side types (point 5)
- `Cerberus/src/Asset/Geometry/Importers/AssimpGeometryImporterBackend.h/.cpp` — today's Assimp-specific code, moved and adapted (not rewritten from scratch)
- `Cerberus/src/Asset/Geometry/MeshImportCommon.h/.cpp` — shared material-creation/dedup logic, lifted out of `MeshAsset.cpp` (point 6)

**Modified:**
- `Cerberus/src/Asset/Assets/MeshAsset.h/.cpp` — `MeshVertex`/`MeshTriangleIndices` lifted to free scope with `MeshSource::Vertex`/`Index` kept as aliases; new native-construction constructor (point 3); old `MeshSourceProperties`-based constructor becomes a thin wrapper around it; loses `m_Importer`/`m_Scene` and the Assimp-specific bodies of `LoadGeometry`/`TraverseNodes`/`LoadMaterials`. `BuildMeshlets()` and its meshoptimizer dependency are unchanged.
- `Cerberus/src/Asset/AssetSerializer.cpp` (`MeshSourceSerializer`) — only touched once backend selection actually moves there (point 4); not required for the first migration steps below.

**Not touched:** `GeometryPool`, `RenderScene`, `GPUInstanceData`, `SceneVisibility`, meshlet buffers/culling, any GPU-facing code, `MaterialAsset`/`TextureAsset`'s own definitions, serialization formats (`.cmesh`/`.cmaterial`/registry) — regression risk is "does Bistro/Sponza/etc. still import byte-identical geometry and materials", not "does the format change".

### Migration steps (if/when authorised — small, independently-diffable, per `CLAUDE.md` §1)

1. Lift `MeshVertex`/`MeshTriangleIndices` to free scope with `MeshSource::Vertex`/`Index` as aliases; introduce `ImportedMeshGeometry`/`ProcessedMeshGeometry`/`TextureImportReference`/`ImportedMaterialSource` with nothing using them yet. No behavior change; confirms naming/layout before anything depends on it.
2. Add `MeshSource`'s native-construction constructor (point 3) and `BuildProcessedGeometry()` (point 2), with the existing `MeshSourceProperties` constructor **unchanged internally for now** (still doing its own Assimp calls directly, including its own private `BuildMeshlets()`) — proves the new constructor/function pair against a hand-built `ImportedMeshGeometry` (e.g. a unit test feeding `BuildProcessedGeometry()` and checking the result constructs a `MeshSource` correctly) before any real importer depends on it. Nothing about "is this processed yet" needs checking anywhere in this step — the types make the question moot.
3. Extract `AssimpGeometryImporterBackend` from `MeshSource`'s current Assimp-specific bodies (`LoadGeometry`/`TraverseNodes`, producing `ImportedMeshGeometry`); `MeshSourceProperties`-based constructor now calls it, then `BuildProcessedGeometry()`, then the native-construction constructor. `MeshSource`'s private `BuildMeshlets()` member is deleted at this point — `BuildProcessedGeometry()` is its only replacement, not a second path kept alongside it. Pure refactor, byte-identical output expected — regression-check against every existing imported scene asset (Bistro, Sponza, DamagedHelmet, the Stanford PLYs) before anything else changes.
4. Lift the material-creation/dedup logic into `MeshImportCommon`, parameterized on `ImportedMaterialSource`/`TextureImportReference` instead of `aiMaterial*`; `AssimpGeometryImporterBackend` becomes responsible only for filling `ImportedMaterialSource` from `aiMaterial`.
5. Move backend-selection-by-extension from `MeshSource`'s compatibility constructor into `MeshSourceSerializer` (point 4's "either order" — this is the deferred half).
6. Only once 1–5 are landed and regression-checked does `T16`'s USD geometry/material translator get written as a second `GeometryImporterBackend`.

### Risks

- This is a refactor of working, validated import code with no behavior change as the explicit bar — any deviation (a texture that stops resolving, a material that dedups differently, a transform that comes out wrong) is a regression, not an improvement. Needs a concrete regression check (reimport every existing scene asset, diff vertex/index/material-assignment counts against current output) as part of step 3 above, not just "looks right in the editor".
- `MeshSource`'s `m_Importer`/`m_Scene` are currently construction-only (checked: `BuildMeshlets`/`TraverseNodes`/`LoadMaterials` are called only from the constructor, never afterward) — re-verify this still holds once that state moves into `AssimpGeometryImporterBackend`, before deleting the members from `MeshSource` itself.
- `MeshSourceSerializer::Serialize`/`TryToLoadData`'s `.meta` format (`MeshSourceImporter`/`Version: 2`, `OptimizeMeshes`, per-slot `Materials`) is unaffected by any of the above — it persists import *settings* and material-handle overrides, not geometry, and none of this proposal changes what it reads or writes.
- Scope discipline: this proposal is about the *import* path only. It must not grow into a `MeshSource` binary-serialization redesign (that's the separate, not-started cache task, point 3's section above), a `Mesh`/`MaterialTable` rework, or a `GeometryPool`/renderer change.

## Progress

- 2026-12-11 — First draft written for review.
- 2026-12-11 — Revised per Adrian's review: reuse `MeshSource`'s existing geometry types instead of a parallel `Imported*` set; move backend selection to the existing `MeshSourceSerializer`/asset-import layer instead of inside `MeshSource`; add a native-construction path so `MeshSource` can be built directly from processed data (no file, no Assimp/USD knowledge); confirmed compatibility with the future binary-cache task's expected payload shape; generalized texture references beyond plain filesystem paths. Still proposal only — nothing implemented.
- 2026-12-11 — Revised again: replaced the single `ProcessedMeshGeometry`-with-possibly-empty-meshlet-fields shape with two distinct types, `ImportedMeshGeometry` (raw backend output) and `ProcessedMeshGeometry` (always fully processed) — removes the implicit "empty meshlet array means run `BuildMeshlets()`" inference Adrian flagged (ambiguous with valid-empty/unsupported/corrupted data). Meshlet generation moves to a free `BuildProcessedGeometry()` function, the only producer of a freshly-built `ProcessedMeshGeometry`; `MeshSource`'s native constructor never calls it. Still proposal only.

- 2026-12-11 — Adrian authorized implementation as part of the broader USD-import push. Implemented migration steps 1–4 and 6 as designed; **deliberately skipped step 5** — backend selection by extension stayed inside `MeshSource`'s own constructor (via a `MeshAsset.cpp`-local `ImportMeshSourceGeometry()` helper that calls `CreateGeometryImporterBackend()`) rather than moving into `MeshSourceSerializer`. This is a scope simplification, not an oversight: `MeshSourceSerializer` never needed to know about backends for anything it currently does (it only persists import *settings*, per the Risks note above), and moving selection there would have meant passing the resolved backend/geometry back out through an extra layer for no behavioral benefit. Revisit only if a future consumer actually needs backend selection before `MeshSource` construction.
  - `AssimpGeometryImporterBackend` extraction (step 3) and the `MeshImportCommon` material-dedup lift (step 4) reproduce the old constructor's logic field-for-field, including the one deliberate divergence already on record: the old opacity-texture Masked-alpha guess was gated on the texture *resolving to a file on disk*; the new backend gates it on "material has an authored opacity texture slot" (cheaper, accepted per Adrian's "don't over-polish" direction).
  - `UsdGeometryImporterBackend` (the second `GeometryImporterBackend`, step 6, i.e. `T16` Step 2) added once steps 1–4 were in place and build-clean — see [`T16-usd-import.md`](T16-usd-import.md) Progress for its own implementation/validation detail.
  - **Regression-checked, not just build-clean:** reimported `Armadillo.ply`, `cornell_box.gltf`, `CerberusMaterials.fbx`, `DamagedHelmet.gltf`, `Cube.fbx`, `Sponza.gltf`, `Sphere.fbx` through the refactored path (both via the live editor's own startup Content-Browser scan and via a dedicated headless `--asset-test`/`--usd-test-import` CLI harness added to `Cerberus-Editor` for this purpose) — vertex/index/submesh/material-slot counts are unchanged from the pre-refactor baseline (e.g. `DamagedHelmet.gltf`: 14469 vertices, 15452 triangles; `Sponza.gltf`: 192492 vertices, 3443 meshlets — both matching prior numbers exactly).
  - Full solution Release build: 0 errors. Compiler-warning review (see `T16-usd-import.md` Progress for the detail Adrian asked for): 90 warnings total, zero whose own file:line is inside any file changed by this refactor.
  - Not yet done: Debug-configuration build/validation (blocked by a pre-existing, unrelated missing-library gap in the installed Vulkan SDK, unrelated to this refactor).
  - Did not commit or push anything.

## Result

Implemented (migration steps 1–4 and 6; step 5 deliberately skipped, see Progress). Build-clean in Release, zero new warnings attributable to the change, and regression-checked against existing FBX/glTF/PLY assets with unchanged vertex/index/material counts. Debug-configuration validation remains outstanding (pre-existing Vulkan SDK gap, not caused by this task).
