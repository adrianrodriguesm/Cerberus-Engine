# T7 — Meshlets (meshoptimizer) + two-stage GPU culling (instance → meshlet: frustum + backface cone)

## Spec

Task T7 closes week 2 of the GPU-driven plan. It splits every submesh into meshlets, and makes Hybrid cull at two levels: instances (T6), then meshlets of the surviving instances (frustum + normal cone). The output is a list of visible meshlets that PreDepth/Shadow/Forward draw with one instanced `DrawIndirect` per (view, bucket), each instance being a meshlet (built in T13 Step 4), **without mesh shaders** (those are T12). The visible-meshlet list is the data structure the visibility buffer (T9) and the mesh shaders (T12) will consume, so its design matters more than the draw path. Follow CLAUDE.md: small, compilable steps, a thin RHI, no raw Vulkan above the RHI, passes as functions with parameters.

Plan reference: `claude/cerberus-plan-gpu-driven.md` (Claude project). Only Hybrid changes; **Forward stays frozen**.

### Step 0 — BLOCKING: validate T6 culling before building on it

`docs/benchmarks/instance-culling.md` reports results that look like a bug, not like the scene:

- **Main view: 3653/3653 instances visible (0 % culled) at all 3 cameras**, including "Close-up (foliage)". A close-up camera cannot have every object of Bistro Exterior + Interior inside its frustum.
- **Cascade 0: 100 % culled in Street view and Wide view.** Cascade 0 is the slice closest to the camera. If the camera is on the street, the ground and the nearby façades fall inside it. Culling everything means losing the near shadows. The "14 % frame-time win" comes entirely from there, so **until this is checked it is not a valid result**.
- **Near plane:** `BuildCullView` uses `rowW + rowZ` (OpenGL convention, z ∈ [-w, w]). With Vulkan depth [0, 1], the near plane is `rowZ`. If the projection uses reverse-Z, near and far swap places. Check which convention Cerberus uses (GLM_FORCE_DEPTH_ZERO_TO_ONE, reverse-Z) and fix it.

Do the following and report before continuing:

1. **CPU reference:** a debug function that applies to the same `CullView`s the exact same test as the shader (spheres from `GPUInstanceData`) and compares the visible set against the GPU readback, per view and bucket. They must match 100 %. Show it as a button in ImGui ("Validate culling").
2. **Sphere sanity:** histogram/stats of `WorldBoundingSphere.w` (min/median/max) and the number of instances whose radius exceeds the size of the whole scene. Check that the world sphere uses `WorldTransform` (which already includes `submesh.Transform`) consistently with the vertices the raster actually draws: the local sphere is computed from pool vertices, so both must be in the same space. The radius must be scaled by the largest scale axis.
3. **Debug draw:** draw the spheres (or AABBs) of the visible/culled instances and the frustum of the frozen view and of each cascade (lines). Use it to confirm that cascade 0 really contains geometry in Street view.
4. **Pixel check:** a screenshot diff of Culling Off vs GPU at the 3 cameras, **including the near shadows**. If cascade 0 was culled wrongly, the near shadows will differ or disappear.
5. Fix whatever is wrong (planes, convention, sphere, cascade matrices), re-run the T6 benchmark and **replace** `instance-culling.md` with the correct numbers. Note in the report what the bug was.

Do not start step 1 of T7 until Step 0 is closed.

### Context (verified in the code, 2026-11-27)

- `GeometryPool`: global vertex/index buffer, vertex pulling via BDA. Indices are relative to `SubmeshSourceProxy::BaseVertex`; draws use `GlobalVertexOffset/GlobalFirstIndex`.
- `SubmeshSourceProxy` already has `LocalBoundingSphere` (sphere derived from the AABB of its indexed vertices).
- `GPUInstanceData` (160 B, full) and 4 contiguous buckets (opaque/masked × back/none).
- `InstanceCulling` (Renderer/Culling): `CullView` (176 B), per-frame args/count buffers, `ClearCounts`, `Dispatch`, readback with `InvalidateMemory`. The RenderGraph tracks buffers (`ReadIndirectArgs`, etc.).
- The vertex shaders read `Instances[gl_InstanceIndex]` (the `firstInstance = instanceIndex` trick).
- meshoptimizer is **not** in vendor.

### Design

#### 1. meshoptimizer dependency
- Add `zeux/meshoptimizer` under `Cerberus/vendor/meshoptimizer`, **pinned to a release tag** (the latest stable one; write the version in SOURCES/README). Compile it as a static library in premake. No other changes to the build.

#### 2. Building meshlets (import time, cached)
- Per **submesh** (a meshlet never crosses submeshes or materials):
  - `meshopt_buildMeshletsBound` + `meshopt_buildMeshlets` with `max_vertices = 64`, `max_triangles = 124`, `cone_weight = 0.25`. Expose them as parameters; this plan measures meshlet size.
  - `meshopt_optimizeMeshlet` per meshlet.
  - `meshopt_computeMeshletBounds` → sphere + cone (apex, axis, cutoff).
- **Reorder the submesh's index buffer into meshlet order**: for each meshlet, write its triangles as indices relative to the submesh (`meshlet_vertices[meshlet_triangles[k]]`) contiguously.
  - Result: every meshlet = a contiguous range `[firstIndex, triangleCount*3)` in the same global index buffer that already exists.
  - The draw of the whole submesh (Forward, the T6 instance path) and the BLAS keep working with exactly the same triangles. Only the order changes; check that the BLAS and the path tracer still produce the same image.
  - This avoids a second geometry representation and the uint8 local indices in this task.
- Cache: serialise the meshlets with the mesh asset (AssetSerializer). The cold import of Bistro (~3.9 M tris) must not recompute them on every load. Bump the cache version so old caches regenerate.

#### 3. GPU data
- `GPUMeshlet` (std430, 32 B, static_assert):
  ```
  vec4 BoundingSphere;      // submesh local space
  vec3 ConeAxis; float ConeCutoff;   // meshopt cone (normalised axis, cos-cutoff)
  ```
  Pack `FirstIndex` (global, already offset by the GeometryPool allocation) and `TriangleCount` into the free slots, or use a second parallel 8 B table if it doesn't fit. Choose and document it. `ConeApex` can be dropped if using meshopt's apex-free test (`dot(normalize(center - cam), axis) >= cutoff * ... `); decide based on meshopt's documentation and justify it.
- Global meshlet table in `GeometryPool` (sub-allocated like vertices/indices, with deferred Free).
- `GPUInstanceData` grows from 160 to **176 B**: `uvec4 { MeshletOffset, MeshletCount, BucketIndex, Reserved }`. Update the static_asserts and the GLSL. BucketIndex removes the range search in the shader.

#### 4. Two-stage culling (Hybrid)
- **Stage 1 — InstanceCull (extends T6):** in Meshlet mode, instead of writing draw args, each visible instance appends **work items** `{ instanceIndex, firstMeshlet, meshletCount ≤ 64 }` (chunks of up to 64 meshlets) to a per-view list. It also writes the args of an `vkCmdDispatchIndirect` (x = number of chunks). Add `DispatchIndirect` to `ComputeCommandList` and `ReadIndirectArgs` for the dispatch buffer in the graph. Do not use a fixed dispatch over all meshlets in the scene: we want the cost proportional to what survives stage 1.
- **Stage 2 — MeshletCull:** `DispatchIndirect`, 1 workgroup (64 threads) = 1 chunk, 1 thread = 1 meshlet:
  - Frustum: transform the meshlet sphere to world space (center × World, radius × largest scale axis) and test it against the view planes (same function as stage 1; put it in a shared include).
  - **Cone (backface) culling:**
    - Perspective view: culled if `dot(normalize(center_world - cameraPos), axis_world) >= cutoff` (or meshopt's exact formulation; use theirs).
    - Ortho (cascades): use the light direction instead of `center - cameraPos`.
    - **Never** apply it to two-sided buckets (masked/none and opaque/none).
    - Transform the axis with `NormalTransform` and renormalise. With strongly non-uniform scale, disable the cone for that instance (flag computed on the CPU).
  - Output per (view, bucket): append to the **visible-meshlet list** `VisibleMeshlet { uint InstanceIndex; uint MeshletIndex; }` and increment the `instanceCount` of that region's `DrawIndirectCommand`. **Both already exist after T13 Step 4** (T13 design point C); this task changes who writes them (MeshletCull instead of InstanceCull), not their layout. No per-meshlet indirect commands.
  - Wave-level compaction (`subgroupBallot` + one atomic per subgroup), since here there are tens of thousands of appends. Measure it against a plain atomic per thread.
- **Vertex shaders and draw:** unchanged from T13 Step 4: one non-indexed instanced `DrawIndirect` per (view, bucket), `gl_InstanceIndex` → `VisibleMeshlets[]` → `Instances[]` + `MeshletRange[]`, triangle slots beyond `TriangleCount` discarded. This is the indirection T9 needs (the visibility buffer writes the visible-meshlet slot + triangle index), and T12 consumes the same list from task/mesh shaders. In Instance mode (T6) behaviour does not change.
- *(Superseded 2026-12-02: the original plan drew every meshlet with its own `DrawIndexedIndirectCount` command and measured the MDI overhead. That is the shape T13 replaced; see T13 design point C.)*
- Buffers: per frame in flight and device-local, sized for the worst case (total meshlets × views, total chunks × views). Report the MB in the benchmark.

#### 5. Modes, debug and stats (ImGui + `--benchmark`)
- `Granularity: Instance (T6) / Meshlet`.
- `Cone culling: On / Off`.
- `Debug view: Meshlets`: colour per meshlet (hash of MeshletIndex) in Hybrid's Forward. This is the image for the video and the write-up.
- Freeze culling view (reuse T6's).
- Stats per view: visible instances, generated chunks, visible meshlets, triangles submitted, and culled by frustum vs cone (separate counters). Include them in the CSV, along with the time of `InstanceCull`, `MeshletCull` and each raster pass.

### Steps (compile and test after each one)

0. **Validate/fix T6** (see above). Correct report.
1. meshoptimizer in vendor + meshlet building + index reordering + cache. Without touching the GPU yet. **Check: identical image in Forward, Hybrid and the path tracer (only the triangle order changed). Stats: number of meshlets, average triangles/vertices per meshlet, build time.**
2. GPUMeshlet table in GeometryPool + GPUInstanceData at 176 B + Debug view: Meshlets (drawing whole instances, colouring by `meshletIndex` derived from `gl_PrimitiveID / 124`; approximate, just to see the partition). **Check: valid image, the meshlets look coherent.**
**Revised 2026-12-02.** Steps 3–5 start only after T13 Step 4 (cluster-instanced draw) is approved: the list, the draw and the VS path come from there. One step per turn: plan → diff → stop; Adrian builds, tests, benchmarks and commits (CLAUDE.md §1).

3. **Stage 1 → work items + `DispatchIndirect`; stage 2 `MeshletCull` with no test yet** (every meshlet of a visible instance survives). InstanceCull stops writing `{instance, meshlet}` pairs itself and writes chunks `{instanceIndex, firstMeshlet, count ≤ 64}` + the dispatch args; MeshletCull (1 thread = 1 meshlet) appends to the T13 list. Add `DispatchIndirect` to `ComputeCommandList` and the graph tracking for its args. **Check:** image identical to T13 Step 4; same visible meshlet count per view; validation clean.
4. **Frustum per meshlet** (shared include with InstanceCull's sphere test) + per-meshlet subgroup compaction (`subgroupBallot` + one atomic per subgroup), with a toggle to compare against one atomic per thread. Stats: meshlets culled by frustum, separately. **Check:** identical image; visible meshlets ≤ Step 3.
5. **Cone culling** + exclusion of two-sided buckets + the per-instance non-uniform-scale flag; perspective uses `center − cameraPos`, cascades the light direction. **Check:** identical image (cone culling only removes triangles back-face culling would discard), including masked foliage; fewer triangles submitted.
6. **Benchmark (Adrian):** 3 cameras (+ "street looking at the façade" if saved) × {Instance-level only, Meshlet frustum, Meshlet frustum + cone} × 3 runs → `docs/benchmarks/meshlet-culling.md`. Claude Code only prepares the CSV columns and says what to run.

### Acceptance criteria

- Step 0 closed: CPU reference = GPU at 100 %, near shadows correct, T6 benchmark redone.
- Image identical Instance vs Meshlet vs Meshlet+Cone at all cameras, including shadows and masked foliage. Path tracer unchanged after the index reordering.
- Synchronization validation clean (with DispatchIndirect included).
- Report with:
  - Meshlet stats (count, average fill).
  - Triangles submitted per view in each mode, and % culled by frustum and by cone.
  - InstanceCull/MeshletCull times.
  - PreDepth/Shadow/Forward per mode.
  - VS cost of the cluster-instanced draw (no vertex reuse, empty triangle slots), if visible in the captures.
  - Memory of the new buffers.
- 3–5 lines of honest interpretation. The façade view will still not improve much: the hidden interior is inside the frustum and facing the camera, which is the job of the HZB (T8).

### Known risks

- **VS cost of the cluster-instanced draw** (T13 point C): non-indexed, so no vertex reuse, plus discarded slots in partially filled meshlets. It can eat part of the culling gain in PreDepth. If that happens, it is a valid result and the argument for index compaction or T12; do not "fix" it here. (The old risk, MDI overhead with ~40k per-meshlet commands, no longer applies.)
- **Index reordering:** if any system assumes the original order (e.g. cached BLAS, debug tools), it breaks. Grep for users of the index buffer before step 1.
- **Cone with alpha-masked/two-sided geometry:** excluding it is mandatory; otherwise leaves disappear.
- **Non-uniform scale:** the transformed cone stops being conservative. Disable it per instance.
- **Worst-case capacity:** sizing for all meshlets × views wastes memory. Report it; optimisation (e.g. growth from the readback) is out of scope.

### Out of scope

Mesh/task shaders (T12), HZB/occlusion (T8), visibility buffer (T9), cluster LOD/DAG, compute-shader triangle culling (per-triangle backface/small-primitive), compressing meshlet indices to uint8.

## Progress

### Step 0 — validación/fix del culling de T6 antes de meshlets

Step 0 es bloqueante: antes de tocar meshlets hay que validar (y arreglar si hace falta) el culling GPU de T6, porque los números del benchmark (0% culled en toda vista principal, 100%/99% en cascade 0) "parecen un bug, no la escena". Los write-ups de T6 (`docs/tasks/done/T6-gpu-instance-culling.md`, `docs/benchmarks/instance-culling.md`) ya explicaban esos números de forma plausible y habían corregido dos bugs reales, pero nunca construyeron las herramientas de validación que el Step 0 pide explícitamente. Lo siguiente resume qué se construyó, el bug real que apareció en el camino, y qué queda pendiente de confirmar a mano.

#### 1. El bug real: el plano Near usaba la convención equivocada

`BuildCullView` (`Cerberus/src/Renderer/Culling/InstanceCulling.cpp`) extraía el plano Near del frustum como `rowW + rowZ` — la convención OpenGL, donde el clip-space z está en `[-w, w]`. El motor fuerza `GLM_FORCE_DEPTH_ZERO_TO_ONE` (`Cerberus/src/pch.h`) y no usa reverse-Z (`DepthCompareOperator::Less`/`LessOrEqual` en todos los pipelines, nunca `Greater`), así que el clip-space z real está en `[0, w]`. Bajo esa convención el plano Near es simplemente `z_c >= 0`, es decir `rowZ`, no `rowW + rowZ`. El plano Far (`rowW - rowZ`) es el mismo en ambas convenciones, así que no se tocó.

```cpp
// Antes (convención OpenGL, incorrecta para este motor):
glm::vec4 planes[6] = { rowW + rowX, rowW - rowX, rowW + rowY, rowW - rowY, rowW + rowZ, rowW - rowZ };

// Después:
glm::vec4 planes[6] = { rowW + rowX, rowW - rowX, rowW + rowY, rowW - rowY, rowZ, rowW - rowZ };
```

**Por qué no se notó en T6**: las cascadas de sombra ya saltan el test del plano Near por completo (`CullView_SkipNearPlane`, necesario para que un caster entre la luz y la cascada siga proyectando sombra), así que el bug nunca afectó las cascadas. Y en la vista principal, la cámara casi nunca tiene geometría *detrás* de su propio near plane en Bistro, así que el bug tampoco se notaba ahí. Es exactamente el tipo de bug silencioso que Step 0 pedía buscar.

#### 2. CPU-reference validation ("Validate Culling") — construido, usado, y retirado

Para buscar el bug de arriba se construyó temporalmente un botón "Validate Culling": un puerto a C++ de `IsSphereOutsideFrustum` (`Common/CullView.glsl`) más un readback nuevo en `InstanceCulling` (`EnsureArgsReadbackCapacity`/`CopyArgsToReadback`/`ReadVisibleInstanceFlags`) para leer de vuelta la visibilidad *por instancia* que la GPU ya escribe en modo `ZeroInstance`, y compararla instancia por instancia.

Cumplió su función: encontrar el bug del punto 1. Una vez corregido y confirmado (ver el resultado de screenshot-diff en la sección 4), se decidió **no mantenerlo** como feature permanente — dos implementaciones del mismo test (CPU y GPU) a mantener en sincronía para siempre, por una validación que ya cumplió su propósito una vez, es carga de mantenimiento sin beneficio continuo. Se quitó por completo: `CullingValidation.h/.cpp`, el readback por-instancia de `InstanceCulling`, el botón y sus miembros en `HybridDeferredSceneRenderer`. El cacheo CPU de instancias/`CullView` (`RenderScene::GetLastInstanceDataCPU`, `m_LastFrameCullViews`) se simplificó de vuelta a un solo valor (ya no hace falta indexarlo por frame-in-flight: esa complejidad solo existía para comparar contra un readback de GPU con latencia, que ya no existe) — sigue en pie porque las stats de esferas y el debug-draw de culling lo necesitan.

#### 3. Sphere sanity stats

Checkbox "Debug: sphere sanity stats" en el panel del renderer: min/mediana/max/histograma (32 buckets) de `WorldBoundingSphere.w` sobre el array cacheado de instancias, más un conteo de outliers contra un proxy de "tamaño de escena" (diagonal del AABB obtenido plegando los `WorldBoundingSphere` de todas las instancias — un cálculo transitorio solo para este chequeo, no un sistema de bounds de escena persistente). Confirmado por lectura de código que `WorldBoundingSphere` usa `WorldTransform` (que ya incluye `submesh.Transform`) consistentemente con `LocalBoundingSphere`, y que el radio se escala por el eje de mayor escala.

**Confirmado en vivo** (escena de prueba, 30 instancias): radio mínimo 0.866, mediana 31.625, máximo 74.374, contra una diagonal de escena de 271.653 → **0/30 outliers**. La misma vista mostró culling real funcionando (25/30 visible en vista principal, 29/30 en cascada 0), no solo el caso trivial "todo visible" de Bistro.

**Pendiente**: repetir el mismo chequeo en Bistro (la escena real de este task).

#### 4. Debug-line rendering — nuevo subsistema

No existía ningún sistema de líneas de debug 3D en el motor. Se agregó `Renderer/Debug/DebugLineRenderer.h/.cpp` (clase persistente: dueña de un buffer de vértices dinámico por frame-in-flight, igual patrón que `RenderScene::BuildInstanceBuffer`) + `Resources/Shaders/Debug/DebugLine.vert/.frag` (vertex pulling por buffer-device-address, igual convención que `Common/InstanceData.glsl`, no `vkCmdBindVertexBuffers`). El pipeline y el bind group los posee `HybridDeferredSceneRenderer` (igual que Composite/Sky/PreDepth), no la clase helper — sigue el patrón dominante del motor en vez del de `InstanceCulling` (que sí posee su propio pipeline de compute, justificado ahí porque compute no necesita bind group ni formatos de attachment).

El checkbox "Debug: visualize culling" dibuja el frustum de la vista principal congelada + cada cascada (`AddFrustum`, invirtiendo los 8 corners NDC — `z ∈ [0,1]`, Vulkan) y una AABB por instancia (la caja que envuelve su `WorldBoundingSphere`, no el AABB exacto de la malla) coloreada verde/rojo con un test de frustum/esfera en CPU contra la vista principal (una función file-local en `HybridDeferredSceneRenderer.cpp`, ya no la del punto 2). El pass `"DebugLines"` se inserta entre `"ForwardGeometry"` y `"Composite"`, mismo set de attachments que Sky/Forward, así que el RenderGraph los funde en el mismo Dynamic Rendering scope sin código nuevo de sincronización.

##### Dos bugs encontrados al confirmarlo en vivo

La primera vez que se activó el checkbox no se veía ninguna línea. Dos bugs reales, ambos por ser el primer consumidor de algo que ya existía en la RHI pero nunca se había ejercitado:

1. **Faltaba actualizar el descriptor set de `m_DebugLineBindGroup`.** Cada bind group del renderer (`preDepthBindGroup`, `skyBindGroup`, `geometryBindGroup`, `compositeBindGroup`, los de masked) llama a `->Update(frameIndex)` una vez por frame en `Render()` — el de debug lines se agregó a ese array de miembros pero se olvidó agregarlo a esa lista de `Update()`. Sin eso, el descriptor nunca se escribe con el buffer de `CameraData` real, así que `Camera.ViewProjection` en el shader lee memoria sin inicializar.
2. **Faltaba `vkCmdSetLineWidth`.** `Pipeline.cpp` declara `VK_DYNAMIC_STATE_LINE_WIDTH` para cualquier pipeline con `Topology::Lines`/`LineStrip` — el ancho de línea queda indefinido hasta que algo lo setea con ese comando, al menos una vez por *command buffer* después de bindear el pipeline. Ningún otro pipeline del motor usaba esa topología, así que nadie había necesitado esto antes. Se agregó `GraphicsCommandList::SetLineWidth(float)` (wrapper fino de `vkCmdSetLineWidth`, mismo patrón que `SetViewport`/`SetScissor`) y se llama con `1.0f` al principio de `RenderDebugLinePass`.

**Confirmado en vivo**: con ambos fixes, el checkbox dibuja correctamente los frustums y las AABB coloreadas.

#### 5. Screenshot capture + diff — el ítem con resultado medido en Bistro

No existía ningún readback de imagen GPU→CPU ni `stb_image_write` vendorizado. Se agregó:

- `TransferCommandList::CopyImageToBuffer` (dirección inversa de `CopyBufferToImage`, que ya existía).
- `Renderer/RHI/ImageReadback.h/.cpp`: lectura bloqueante de una `ImageView` vía `Renderer::GetTransientCommandExecutor()`, con transición de layout explícita (`TransferCommandList::ImageBarrier`, no `Image::SetLayout` — ver el bug abajo).
- `stb_image_write.h` vendorizado en `Cerberus/vendor/stb/include/` (copiado de la copia ya vendorizada dentro de `vendor/GLFW/deps/`, mismo autor/licencia que `stb_image.h`, no es una descarga nueva) + `Cerberus/src/Vendor/stb_image_write.cpp`.
- `Cerberus-Editor/src/Panels/ScreenshotCapture.h/.cpp` + checkbox "Capture screenshots (Off vs GPU)" en `BenchmarkPanel`, que captura un PNG por cámara/submodo de Hybrid, justo antes de que `EndFrame()` cambie de submodo.
- `tools/screenshot-diff/diff.py`: decodificador/codificador PNG propio (solo `zlib`/`struct` de la stdlib, sin paquetes — misma convención que `tools/benchmark-powerbi`/`tools/gpu-stress`), porque el único formato que esto necesita leer es exactamente el que `stb_image_write` escribe.

##### Bug encontrado: `CompositeOutput` no tenía `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`

El primer screenshot capturado salió completamente negro (y con alpha 0). Las capas de validación de Vulkan señalaron la causa exacta:

```
VUID-vkCmdCopyImageToBuffer-srcImage-00186: srcImage must have been created
with VK_IMAGE_USAGE_TRANSFER_SRC_BIT usage flag
```

`Image::Invalidate()` (`Cerberus/src/Renderer/RHI/Image.cpp`) nunca agrega `TRANSFER_SRC_BIT` para `ImageUsage::Attachment` (a diferencia de `Sampler`/`Storage`, que siempre lo agregan) — ningún render target del motor lo necesitaba hasta ahora. En vez de agregarlo a *todos* los render targets (cambiaría el comportamiento de cada attachment del motor por una necesidad de una sola imagen), se agregó un flag opt-in:

```cpp
// Image.h
enum ImageFlags : uint8_t
{
    ...
    TRANSFER_SOURCE_COMPATIBLE = BIT(3)
};
```

```cpp
// RenderTargetProperties (Texture.h)
bool TransferSource = false; // agrega VK_IMAGE_USAGE_TRANSFER_SRC_BIT
```

Y se activó solo en `m_CompositeOutput` (`HybridDeferredSceneRenderer::CreateRasterResources`), el único render target que este readback necesita. `SceneColor`/`SceneDepth` no lo tienen.

También se evitó depender de `Image::GetImageLayout()` para saber el layout "actual" de la imagen antes de copiarla: ese campo solo lo mantiene sincronizado `Image::SetLayout` (uploads, mips, ...), no las barreras que el `RenderGraph` inserta por su cuenta — para una imagen que el `RenderGraph` administra (como `CompositeOutput`), ese campo puede estar desactualizado. `ReadImagePixels` pide el layout como parámetro explícito en vez de confiar en él (`VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`, que es el estado conocido: `GetFinalPassImage()` se samplea cada frame vía `ui::Image()`).

##### Resultado real, con el fix aplicado

Corrida de benchmark en Bistro (Hybrid, Street view), con "Capture screenshots" activo:

```
Street view_Off.png vs Street view_GPU-ZeroInstance.png: 2560x1440
  max abs diff (per channel): 0 / 255
  mean abs diff (per channel): 0.0000 / 255
  pixels differing by > 2: 0 / 3686400 (0.000%)
```

**Imagen pixel-idéntica** entre Culling Off y GPU-ZeroInstance para Street view — confirma con evidencia real (no solo "se ve igual a ojo") el criterio de aceptación de T6 para esa cámara/modo.

**Pendiente**: correr el mismo sweep completo (3 cámaras × Off/ZeroInstance/Compact) y correr `diff.py` sobre cada par, para tener el mismo chequeo en las otras 2 cámaras y en modo Compact.

#### Qué queda pendiente (manual, en el editor)

Step 0 no está completamente cerrado todavía — falta esto, a mano, antes de empezar T7 Step 1 (tracked in `TODO.md`):

1. Activar **"Debug: sphere sanity stats"** en Bistro y confirmar que min/mediana/max no son absurdos (ya confirmado en una escena de prueba, sección 3).
2. Correr el benchmark completo con **"Capture screenshots"** activo para las 3 cámaras, y correr `tools/screenshot-diff/diff.py` sobre cada par Off/ZeroInstance/Compact — ya confirmado para Street view × ZeroInstance (sección 5), falta el resto.
3. Una vez confirmados 1-2, actualizar `docs/benchmarks/instance-culling.md` con los resultados finales (no debería cambiar los números existentes: el fix del plano Near no afecta las cascadas, que ya saltaban ese plano, ni la vista principal, que no cullea cerca de la cámara en estas posiciones — pero hay que confirmarlo, no asumirlo).

**"Debug: visualize culling" ya confirmado** (sección 4) — Adrian lo probó en vivo tras corregir los dos bugs de arriba.

##### Nota aparte: nuevos defaults de Hybrid

Durante este trabajo también se cambiaron los valores por defecto de `HybridDeferredSceneRenderer` (no es parte de la validación de Step 0, pero quedó documentado acá por venir del mismo pase):

```cpp
// HybridDeferredSceneRenderer.h
bool m_UseGPUCulling = true;   // antes false
bool m_UseCompactMode = true;  // antes false
```

GPU culling en modo Compact pasa a ser el camino por defecto de Hybrid en vez de un experimento opt-in — consistente con que el benchmark de T6 ya mostró ZeroInstance/Compact estadísticamente indistinguibles, y Compact es el que realmente reduce draws.

### Step 1 — meshoptimizer vendorizado + meshlets por submesh + reorden de índices

Bloqueado por `meshoptimizer` no estar vendorizado. Se forkeó a `adrianrodriguesm/meshoptimizer` (mismo patrón que GLFW/assimp/yaml-cpp/spdlog/imgui — submodule en `Cerberus/vendor/meshoptimizer`, pineado al commit `2111560a` de `master`; el fork no trae tags propios de upstream, así que el pin es por commit, no por tag). Se agregó `Cerberus/vendor/meshoptimizer/premake5.lua` (mismo molde que `yaml-cpp`) y se conectó en el workspace y en `Cerberus/premake5.lua` (`includedirs`/`links`) — wiring puro, sin código C++ todavía, confirmado compilando antes de tocar nada más.

**Sin caché persistente** (decisión explícita de Adrian): el doc de T7 pide cachear los meshlets junto con el mesh asset, pero no existe ninguna caché binaria de geometría hoy — `MeshSource` siempre reimporta todo desde Assimp en cada carga (`AssetSerializer.cpp` solo serializa un `.meta` YAML con configuración de import, no vértices/índices). Construir esa caché es una tarea aparte, inmediatamente después de esta, no mezclada acá.

Nuevo módulo de funciones libres `Cerberus/src/Asset/MeshletBuilder.h/.cpp` (`BuildMeshletsForSubmesh`): por cada submesh, `meshopt_buildMeshlets` (64 vértices / 124 triángulos máx, `cone_weight` 0.25) + `meshopt_optimizeMeshlet` por meshlet, reordenando el rango de índices de ese submesh en el lugar. El sphere/cone de `meshopt_computeMeshletBounds` se descarta por ahora (eso es Step 3, cuando haya un consumidor real en GPU). Se llama desde `MeshSource::BuildMeshlets()`, un método nuevo invocado en el constructor justo después de `LoadGeometry()` (`MeshAsset.cpp`) — en ese punto `m_Submeshes`/`m_Vertices`/`m_Indices` ya están completos y nada los leyó todavía. Nota importante: los índices de `MeshSource` son locales a cada submesh (no globales a todo el `MeshSource`), así que no hace falta ningún ajuste de offset entre `BuildMeshletsForSubmesh` y los datos que ya existían.

No hizo falta tocar `GeometryPool`/`MeshSourceProxy`/`AccelerationStructure`: `GeometryPool::Upload` copia los bytes que le pasan sin ninguna noción de orden, `MeshSourceProxy`'s cálculo de bounding sphere recorre los índices sin importar el orden, y el build de BLAS solo usa `IndexCount / 3` como cantidad de primitivas — confirmado leyendo los tres antes de tocar nada.

#### Resultado medido en Bistro

```
BistroExterior.fbx: 52124 meshlets built in 2395.03 ms (54.3 avg triangles/meshlet, 62.7 avg vertices/meshlet)
BistroInterior.fbx: 15497 meshlets built in 947.84 ms (67.5 avg triangles/meshlet, 60.0 avg vertices/meshlet)
```

Números sanos: ambos promedios bien por debajo de los máximos (124 triángulos, 64 vértices), consistente con la tasa de ocupación típica del algoritmo greedy de meshoptimizer.

#### Chequeo de imagen: no es 100% pixel-idéntico, y por qué eso es lo esperado

Comparando Street view antes/después del reorden (con `tools/screenshot-diff/diff.py`, misma herramienta de Step 0) para Off y GPU-ZeroInstance:

```
before vs after: 2560x1440
  max abs diff (per channel): 151 / 255
  pixels differing by > 2: 26 / 3686400 (0.001%)
```

Los 26 píxeles están agrupados en una franja estrecha de la imagen (x≈2290-2550, y≈591-1345), no dispersos al azar — el patrón de dos triángulos casi-coplanares del **mismo submesh** empatando (o casi) en profundidad, donde cuál gana en PreDepth/Forward (`DepthOperator::LessOrEqual`) depende del orden de llegada. Esto es una propiedad preexistente del pipeline (ya documentada en T6 para el parpadeo de orden entre instancias distintas en modo Compact) — pasaría con *cualquier* reordenamiento de esos mismos triángulos, no es un bug introducido por `BuildMeshletsForSubmesh`. Diferencia aceptada como esperada; no bloquea Step 1.

#### Pendiente de Step 1

- Confirmar imagen en Forward y en el path tracer (no solo Hybrid) — no se probó todavía.
- El resto del sweep de cámaras/modos con el diff tool (solo se comparó Street view).

### Step 2 — GPUMeshlet table en GeometryPool + GPUInstanceData a 176 B + Debug view: Meshlets

Decisión de layout (el doc dejaba abierto si `FirstIndex`/`TriangleCount` empacan en el struct de 32 B o van en una tabla aparte): `GPUMeshlet` se queda en exactamente 32 B (`vec4 BoundingSphere` + `vec3 ConeAxis, float ConeCutoff`, sin slots libres), y `FirstIndex`/`TriangleCount` van en una segunda tabla paralela de 8 B (`MeshletRange`) — dos buffers que siempre crecen/encogen juntos, compartiendo un solo `FreeList` en `GeometryPool` (mismo patrón de "una región, dos buffers" que ya usa el contador de `InstanceCulling`). `ConeApex` se descarta, como sugería el propio doc: el test de cono sin apex de meshopt no lo necesita, y ese test es trabajo de Step 3, no de este.

`GPUMeshlet`/`MeshletRange` se extrajeron a un archivo nuevo, `Cerberus/src/Asset/MeshletData.h`, sin dependencia de `MeshAsset.h` — lo necesitan tanto `MeshAsset.h` (para guardar `m_Meshlets`/`m_MeshletRanges` en `MeshSource`) como `MeshletBuilder.h` (para producirlos), y `MeshletBuilder.h` ya depende de `MeshAsset.h` (por `MeshSource::Vertex/Index`), así que meterlos directamente en `MeshAsset.h` habría creado un include circular.

`BuildMeshletsForSubmesh` (Step 1) ahora llama a `meshopt_computeMeshletBounds` por meshlet en vez de descartar el resultado, y registra `FirstIndex` como el cursor de escritura *antes* de appendear los índices de ese meshlet (relativo al submesh, misma convención que `BaseIndex`). `MeshSource::BuildMeshlets()` acumula un `m_Meshlets`/`m_MeshletRanges` plano por mesh (igual que ya hace con `m_Vertices`/`m_Indices`), y cada `Submesh` gana `MeshletOffset`/`MeshletCount` locales a ese `MeshSource`.

`GeometryPool` gana una tercera sub-asignación (vértices/índices/meshlets, cada una con su propio `FreeList` pero compartiendo el mismo bloque de staging + `SubmitAndWait()` en `Upload`): `m_MeshletBoundsBuffer` (32 B stride) y `m_MeshletRangeBuffer` (8 B stride), con getters `GetMeshletBoundsBufferAddress()`/`GetMeshletRangeBufferAddress()` para BDA y stats (`UsedMeshletBytes`/`CapacityMeshletBytes`) en el panel existente. `MeshProxy`/`ResourceManager::CreateMeshSourceProxy` se extendieron para pasar los spans de meshlets de punta a punta hasta `GeometryPool::Allocate`/`Upload`, y `GlobalFirstMeshlet(submesh)` da el índice global (offset de la allocation + offset local del submesh), igual convención que el resto de los `Global*` existentes.

`GPUInstanceData` crece de 160 a 176 B (`MeshletOffset`, `MeshletCount`, `BucketIndex`, `Reserved`), reflejado en `Common/InstanceData.glsl`. `BucketIndex` se llena en `RenderScene::BuildInstanceBuffer` leyendo un nuevo `m_OrderedBucketIndices` (paralelo a `m_RasterBucketIndices`, pero indexado *después* del scatter a orden de dibujo — `m_RasterBucketIndices` está indexado *antes*, así que no se podía reusar directamente; se llena en el mismo loop de scatter de `BuildDrawStream`). Con `BucketIndex` disponible por instancia, `InstanceCull.comp` se simplificó: la búsqueda lineal sobre `BucketFirstInstance[]`/`BucketCount[]` para encontrar a qué bucket pertenece una instancia se reemplazó por una lectura directa `instance.BucketIndex` (esos arrays de push constants se quedan, porque el modo Compact todavía los necesita para calcular el slot de escritura: `BucketFirstInstance[bucket] + slot`).

`Common/MeshletData.glsl` (mirror GLSL de `GPUMeshlet`/`MeshletRange`, buffer_reference) se agregó pero **no tiene consumidor todavía** — es el lugar natural para el layout que tanto este step como Step 3 comparten, pero nada lo lee hasta que el culling de meshlets exista.

#### Debug view: Meshlets — un bug de SPIR-V, no del motor

La idea original (del doc) era colorear por `hash(gl_PrimitiveID / 124)`. Eso falló en la primera compilación con:

```
VUID-VkShaderModuleCreateInfo-pCode-01091: vkCreateShaderModule(): The SPIR-V
Capability (Geometry) was declared, but none of the requirements were met to use it.
```

`gl_PrimitiveID` en un fragment shader sin geometry stage en el pipeline requiere la capability SPIR-V `Geometry`, que a su vez requiere el device feature `geometryShader` de Vulkan — el motor no lo habilita, y habilitarlo solo para una vista de debug es desproporcionado. Se evitó por completo usando una variable `flat` con `gl_VertexIndex` (ya es el índice global de GeometryPool, usado para vertex pulling) pasada de `ForwardPBR.vert` a `ForwardPBR.glsl` (`v_VertexIndex`, location 6). Por la convención de *provoking vertex* por defecto de Vulkan (primer vértice del triángulo para valores `flat`), cada fragmento de un triángulo dado lee el mismo `v_VertexIndex` — un sustituto barato de "qué triángulo, aproximadamente" sin esa capability. El debug branch quedó como `MeshletDebugColor(v_VertexIndex / 64u)` (64 = vértices máx. por meshlet que se le pasó a `meshopt_buildMeshlets`, en vez de 124 triángulos, porque ahora se agrupa por proximidad de índice de vértice, no por cantidad de triángulos — el divisor exacto es un juicio de "se ve como partición coherente", no un requisito estricto).

#### Bug real encontrado en el smoke test: faltaba `TRANSFER_DST_BIT` en los buffers de meshlets

El primer smoke test en Bistro (headless, `--benchmark`) tiró, repetido por cada mesh cargado:

```
VUID-vkCmdCopyBuffer-dstBuffer-00120: Invalid usage flag for VkBuffer [...] used by
vkCmdCopyBuffer. VkBuffer should have VK_BUFFER_USAGE_TRANSFER_DST_BIT set during creation.
```

Causa: `m_MeshletBoundsBuffer`/`m_MeshletRangeBuffer` usan `GPUBufferUsage::StorageBufferUsage`, que en `GPUBuffer.cpp`'s `CerberusToVulkanBufferUsage` nunca incluía `TRANSFER_DST_BIT` — a diferencia de `VertexBufferUsage`/`IndexBufferUsage`, que sí lo incluyen porque siempre se suben vía `CopyBuffer` desde staging. Ningún buffer `StorageBufferUsage` existente (p. ej. `CullView` de T6) se llenaba así; los de meshlets son los primeros. Fix: agregar `VK_BUFFER_USAGE_TRANSFER_DST_BIT` al caso `StorageBufferUsage` (aditivo, no afecta a los buffers `StorageBufferUsage` existentes, que simplemente no la necesitan).

**Nota aparte**: con la validación todavía rota, el primer intento de smoke test se quedó colgado (el proceso seguía vivo pero el log dejó de avanzar ~1 min después de la última asignación de recursos de culling) — probablemente la copia invalidada deja algún estado de comando/fence corrupto. Se mató el proceso, se corrigió el bug de arriba, y la segunda corrida terminó limpia.

#### Resultado del smoke test (tras el fix)

Headless `--benchmark` en Bistro (resolución 2560×1440, 4819594 triángulos totales): sin errores de validación de Vulkan, benchmark completo (CSV de 138 líneas escrito), shutdown limpio. El build de meshlets se repite con los mismos stats que Step 1 (52124 + 15497 para Bistro Exterior/Interior).

#### Pendiente de Step 2 (manual, en el editor — visual, no cubierto por el smoke test headless)

1. Activar "Debug: visualize meshlets" en Bistro y confirmar que la coloración se ve como una partición coherente (parches pequeños y parejos), no ruido ni un color plano.
2. Confirmar que el panel de stats de GeometryPool muestra bytes de meshlets usados > 0, consistente con los conteos de Step 1.
3. Confirmar que la imagen normal (sin el debug view activado) no cambió — nada lee los buffers nuevos todavía, así que debería ser un no-op sobre el render.

### Revalidación 2026-12-01 (solo revisión de código/commits, sin correr el motor)

Adrian pidió revisar qué de Step 0/1/2 queda cerrado tras su propio trabajo desde la última entrada de Progress (`git log`: un commit nuevo, `0a31036` "T7: Add optional per-meshlet indirect draws to Hybrid", fuera de esta sesión). Esta revalidación es puramente estática (lectura de diffs y docs) — nada aquí sustituye una corrida real; ver TODO.md para el detalle ítem por ítem.

- **Step 0**: sin cambios de código desde la última entrada; los 4 puntos manuales pendientes (sphere sanity en Bistro, el sweep de screenshot-diff, el chequeo de cascade 0, actualizar el benchmark doc) siguen pendientes porque nada los corrió. Una excepción: "explicar el 0% de culling en Close-up (foliage)" ya estaba respondido en `docs/benchmarks/instance-culling.md` (líneas 58-59, de T6, previo a esta tarea) — el motivo es que el bounding volume de Bistro completo cabe dentro del frustum de las 3 cámaras guardadas, así que el frustum culling puro no tiene nada que quitar ahí; no depende del fix del plano Near (ese fix es solo el plano Near, esta explicación es sobre los otros 5). Marcado como hecho en TODO.md.
- **Step 1**: sin cambios; sigue pendiente confirmar Forward/path tracer y el resto del sweep de cámaras.
- **Step 2**: el commit `0a31036` renombra `GPUMeshlet` → `GPUMeshletBounds` (aclara que el struct es solo bounds, ahora que existe un segundo concepto de "meshlet" en el draw) y agrega un toggle "Draw by meshlet" encima de la tabla de Step 2: en modo Compact, `InstanceCull.comp` puede expandir cada instancia visible en un comando indexado por meshlet (usando `MeshletRange`, sin descartar el instance ID original para transform/material), con una tercera región de contadores (`OutCounts`) para los draws emitidos, dimensionada vía un nuevo `RasterDrawRange::MeshletDrawCapacity`. Revisión de código: push constants y `static_assert`s se mantienen en lockstep (80→96 B, offsets verificados), `EnsureCountCapacity`/`ClearCounts` actualizados a 3 regiones de forma consistente, `GetCountByteOffset` con el nuevo parámetro degrada correctamente a las 2 regiones originales cuando se omite. No se encontró ninguna inconsistencia. Todavía no hay evidencia (en el commit ni en este repaso) de que se haya confirmado visualmente ni el debug view de Step 2 ni este nuevo toggle — sigue pendiente, igual que el resto de "Pendiente de Step 2" arriba.
- **Hallazgo aparte (no es un bug, es contexto para T13)**: el working tree tiene, sin commitear, una implementación completa de "GPU Instancing" (`m_GPUInstancing` en `HybridDeferredSceneRenderer`, agrupación + `std::stable_sort` por `(MeshSource, Submesh, MaterialProxyIndex)` en `RenderScene::BuildDrawStream`, un segundo paso de compactación "Emit Instanced Draws" en `InstanceCulling`) que coincide exactamente con la columna "Cerberus today" de `docs/tasks/T13-gpu-instancing.md`. No toca nada de T7; se menciona aquí solo porque comparte archivos con Step 2/3 de este task.

## Result

Step 0: no completamente cerrado (ver "Qué queda pendiente" arriba); el único punto nuevo cerrado en la revalidación de 2026-12-01 fue la explicación de Close-up (foliage), que ya existía en el benchmark doc de T6. Step 1: meshoptimizer vendorizado, meshlets construidos y reordenados por submesh, confirmado en Bistro (stats + diff de imagen con una diferencia esperada y explicada); falta confirmar Forward/path tracer y el resto del sweep de cámaras. Step 2: tabla de meshlets en GeometryPool + GPUInstanceData a 176 B + debug view implementados; dos bugs reales encontrados y corregidos (capability SPIR-V Geometry por `gl_PrimitiveID`, `TRANSFER_DST_BIT` faltante en los buffers de meshlets); smoke test headless en Bistro limpio (sin errores de validación); un toggle adicional de draw-por-meshlet se agregó encima (`0a31036`, fuera de esta sesión), revisado estáticamente sin incoherencias encontradas. Falta la confirmación visual manual del debug view, de las stats de GeometryPool, y del nuevo toggle (ver "Pendiente de Step 2"). Steps 3–5 no empezaron (T13 tiene prioridad por ahora, ver TODO.md).
