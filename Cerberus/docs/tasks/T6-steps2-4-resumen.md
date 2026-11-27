# T6 — Resumen de implementación: Steps 2, 3 y 4

Resumen técnico para referencia propia, con ejemplos de código y de API reales (no pseudocódigo) de lo que se implementó en cada step de `T6` (`docs/tasks/T6-hybrid-gpu-instance-culling.md`) y por qué. Step 1 (buffers en el `RenderGraph`) ya tiene su propio resumen en [`T6-step1-resumen.md`](T6-step1-resumen.md); este documento continúa desde ahí. El write-up de resultados/benchmarks está en [`docs/benchmarks/week2-instance-culling.md`](../benchmarks/week2-instance-culling.md) — este documento es sobre *qué se construyó y por qué*, no sobre los números.

## Contexto rápido (qué ya existía después de Step 1)

Después de Step 1, el `RenderGraph` ya sabía rastrear buffers (no solo texturas) e insertar la barrera correcta entre un compute pass que escribe uno y un pass gráfico que lo lee. Eso es el prerequisito de todo lo que sigue: Steps 2-4 son el culling GPU-driven en sí.

---

## Step 2 — `CullView` + compute pass en modo `ZeroInstance` + `DrawIndexedIndirect`

### Qué es y por qué

La CPU dejaba de decidir qué instancias se dibujan. En vez de eso, un compute shader (`InstanceCull.comp`) corre **una vez por (instancia, vista)** — vista 0 es la cámara principal, vistas 1..N son las cascadas de sombra — y decide si cada instancia entra o no en el frustum de esa vista.

`ZeroInstance` es el modo más simple posible: **cada instancia escribe siempre su propio slot fijo** en el buffer de argumentos de draw indirecto, visible o no. Si está culleada, escribe `InstanceCount = 0` (ese draw command no dibuja nada, pero sigue ocupando su slot). No hay compactación ni atómicos para decidir *dónde* escribir — solo para decidir *si* contar. Es deliberadamente el primer paso: determinista, fácil de validar contra la CPU, y sirve de referencia antes de meter la complejidad de compactar (Step 3).

### La vista (frustum) — `CullView` y `BuildCullView`

```cpp
// Renderer/Culling/InstanceCulling.h
struct CullView
{
    glm::mat4 ViewProjection = glm::mat4(1.0f);
    glm::vec4 FrustumPlanes[6]{};
    uint32_t Flags = CullView_None;
    uint32_t Padding[3]{}; // std430 fuerza stride de 16 bytes por mat4/vec4
};
static_assert(sizeof(CullView) == 176, "CullView must match Common/CullView.glsl's std430 layout");
```

Las 6 planos se extraen de la matriz combinada view-projection con el método de Gribb-Hartmann (sumar/restar filas), normalizados para que `dot(plane.xyz, point) + plane.w` sea la distancia con signo de un punto al plano:

```cpp
// Renderer/Culling/InstanceCulling.cpp
glm::vec4 planes[6] = {
    rowW + rowX, rowW - rowX,  // Left, Right
    rowW + rowY, rowW - rowY,  // Bottom, Top
    rowW + rowZ, rowW - rowZ,  // Near, Far
};
```

Las cascadas de sombra necesitan **no cullear contra el near plane**: un caster entre la luz y la cascada tiene que seguir proyectando sombra aunque esté "detrás" de esa cascada desde el punto de vista de la luz. Por eso existe el flag `CullView_SkipNearPlane`, que el shader respeta explícitamente en vez de depender solo del push-back de `ComputeShadowCascades`.

### El shader — modo `ZeroInstance`

```glsl
// Resources/Shaders/Culling/InstanceCull.comp
if (!culled)
{
    uint slot = atomicAdd(Cull.OutCounts.Values[viewIndex * RASTER_BUCKET_COUNT + bucket], 1u);
    atomicAdd(Cull.OutCounts.Values[Cull.ViewCount * RASTER_BUCKET_COUNT + viewIndex * RASTER_BUCKET_COUNT + bucket], instance.IndexCount / 3u);
    // ... (el write compactado va aquí en Compact mode, ver Step 3)
}

if (Cull.CompactMode == 0u)
{
    // ZeroInstance: cada instancia escribe su propio slot fijo.
    command.InstanceCount = culled ? 0u : 1u;
    Cull.OutArgs.Values[viewIndex * Cull.InstanceCount + instanceIndex] = command;
}
```

El `atomicAdd` sobre `OutCounts` corre en **ambos** modos — en `ZeroInstance` no se usa su valor de retorno para decidir dónde escribir (eso es exclusivo de Compact), pero el contador resultante ya sirve para las stats de Step 3/4 sin código extra.

### API nueva (`InstanceCulling`)

```cpp
class InstanceCulling
{
public:
    void UploadViews(uint32_t frameIndex, std::span<const CullView> views);
    void EnsureArgsCapacity(uint32_t frameIndex, uint32_t viewCount, uint32_t instanceCount);
    void Dispatch(ComputeCommandList& compute, uint32_t frameIndex,
        uint64_t instanceBufferAddress, uint32_t instanceCount, uint32_t viewCount,
        CullCompactionMode compactionMode,
        const std::array<RasterDrawRange, RasterBucketCount>& bucketRanges) const;
    Handle<GPUBuffer> GetArgsBuffer(uint32_t frameIndex) const;
    static uint64_t GetViewByteOffset(uint32_t view, uint32_t instanceCount);
};
```

Es una clase (no funciones libres) porque tiene estado real con lifetime propio: el pipeline de compute y los buffers por frame-in-flight — consistente con la distinción de `CLAUDE.md` sección 3 (objetos persistentes solo cuando hay identidad/estado/lifetime real).

### Consumo — `DrawIndexedIndirect`

El consumo reutiliza la misma función de pass que ya usaba Forward (`CLAUDE.md`: reusar funciones de pass, no copiarlas):

```cpp
// Renderer/SceneRenderer/Forward/Passes/PreDepthPass.cpp
if (parameters.UseIndirect)
{
    if (parameters.UseIndirectCount)
        commandList.ExecuteDrawIndirectCount(...);   // Step 3, ver abajo
    else
        commandList.ExecuteDrawIndirect(drawArea, parameters.IndirectArgs,
            parameters.IndirectDrawCount, parameters.IndirectByteOffset);
}
```

En Step 2, `UseIndirectCount` siempre es `false`: el draw indirecto dibuja el **rango completo** de cada bucket (`IndirectDrawCount = range.Count`), confiando en que los slots culleados tengan `InstanceCount = 0`.

**Check de aceptación**: imagen idéntica a Culling Off cuando nada está fuera del frustum; con "Freeze culling view" activo, lo que sale del frustum desaparece; las sombras no pierden casters.

---

## Step 3 — Modo `Compact` + `DrawIndexedIndirectCount` + stats readback

### Qué es y por qué

`ZeroInstance` sigue dibujando (con `InstanceCount = 0`) un slot por cada instancia, visible o no — la GPU sigue "tocando" cada draw command aunque no dibuje nada. `Compact` va un paso más allá: **solo las instancias visibles escriben**, a un slot asignado atómicamente dentro de la región de su bucket. El buffer de args queda compactado (sin huecos) y se consume con `vkCmdDrawIndexedIndirectCount`, que lee de GPU cuántos draws compactados hay — sin que la CPU necesite saberlo nunca.

Esto es más barato en teoría (menos draws reales emitidos), pero introduce riesgos documentados a propósito y no resueltos en este task.

### Riesgos conocidos

- **Parpadeo de orden de dibujo.** El orden de escritura de los átomos cambia
  entre frames, así que superficies coplanares de instancias distintas pueden
  parpadear. `ZeroInstance` queda como referencia determinista para comparar.

- **Compact midió peor en vivo, no solo igual.** El benchmark de 3 cámaras
  (`docs/benchmarks/week2-instance-culling.md`) da `ZeroInstance` y `Compact`
  estadísticamente indistinguibles, pero alternar el toggle en vivo en el
  editor (sin pasar por el benchmark) sí muestra una caída de FPS real con
  `Compact`. Causa más probable: el patrón de escritura en `OutArgs`.
  `ZeroInstance` escribe en una dirección que es función directa del índice
  del hilo (`viewIndex * InstanceCount + instanceIndex`) — hilos consecutivos
  escriben en memoria consecutiva (*coalesced*). `Compact` escribe en
  `BucketFirstInstance[bucket] + slot`, donde `slot` es el valor que devolvió
  el `atomicAdd` — depende del orden de llegada de los hilos al átomo, no del
  índice del hilo, así que la escritura queda dispersa (*scattered*), más
  cara para la GPU. Además hay una dependencia de datos real: la dirección de
  escritura no se puede calcular hasta que el átomico devuelve `slot`, mientras
  que en `ZeroInstance` la dirección ya se conoce de antemano. No confirmado
  todavía con una captura de Nsight/PIX — pendiente si se quiere un dato duro
  en vez de la observación del toggle.

- **El shader tiene mucho branching y trabajo redundante por limpiar.**
  `InstanceCull.comp` recorre los 4 buckets con un `for` + `if` por invocación
  para encontrar el suyo (líneas 64-72) en vez de derivarlo sin rama; rellena
  los 5 campos de `command` (`IndexCount`/`InstanceCount`/`FirstIndex`/
  `VertexOffset`/`FirstInstance`) incluso cuando la instancia está culleada y
  ese `command` nunca se escribe en ningún lado; y repite ambas ramas de
  `CompactMode` una vez por instancia en vez de separarlas en pipelines/
  dispatches distintos. Ninguno de los dos modos las necesita todas a la vez
  — pendiente de limpieza, no medido todavía cuánto cuesta cada una por
  separado.

### El shader — modo `Compact`

```glsl
// Resources/Shaders/Culling/InstanceCull.comp
if (!culled)
{
    uint slot = atomicAdd(Cull.OutCounts.Values[viewIndex * RASTER_BUCKET_COUNT + bucket], 1u);
    atomicAdd(Cull.OutCounts.Values[Cull.ViewCount * RASTER_BUCKET_COUNT + viewIndex * RASTER_BUCKET_COUNT + bucket], instance.IndexCount / 3u);
    if (Cull.CompactMode != 0u)
    {
        // El valor de retorno del atómico ES el slot compactado dentro
        // de la región del bucket.
        uint writeIndex = Cull.BucketFirstInstance[bucket] + slot;
        Cull.OutArgs.Values[viewIndex * Cull.InstanceCount + writeIndex] = command;
    }
}
```

Es el mismo `atomicAdd` que ya corría en Step 2 (ahí solo alimentaba las stats); en Compact, su valor de retorno pasa a ser también la dirección de escritura. No hace falta un segundo contador.

### El buffer de counts — doble propósito

`EnsureCountCapacity` reserva dos regiones contiguas del mismo tamaño en un solo buffer: la primera es la que `DrawIndexedIndirectCount` lee en GPU (conteo de instancias visibles por vista/bucket); la segunda, inmediatamente después, es solo para lectura por la CPU (stats de triángulos — ver Step 4):

```cpp
// Renderer/Culling/InstanceCulling.cpp
// Dos regiones: contadores de instancias visibles (lo que lee
// DrawIndexedIndirectCount) seguidos de contadores de triángulos
// visibles (solo lectura por CPU, ver ReadVisibleCounts).
const uint32_t byteSize = viewCount * RasterBucketCount * 2 * sizeof(uint32_t);
countSpec.Usage = GPUBufferUsage::IndirectBufferUsage; // requiere INDIRECT_BUFFER_BIT
```

### Consumo — `DrawIndexedIndirectCount`

```cpp
// Renderer/SceneRenderer/Forward/Passes/PreDepthPass.cpp
if (parameters.UseIndirectCount)
    commandList.ExecuteDrawIndirectCount(drawArea, parameters.IndirectArgs, parameters.IndirectByteOffset,
        parameters.IndirectCount, parameters.IndirectCountByteOffset, parameters.IndirectDrawCount);
```

`parameters.IndirectCount`/`IndirectCountByteOffset` vienen de `InstanceCulling::GetCountByteOffset(view, bucket)` — el mismo buffer que el compute shader acaba de llenar con atómicos, sin que la CPU lo lea nunca para decidir el draw. `IndirectDrawCount` sigue siendo `range.Count` como tope (`maxDrawCount` de Vulkan).

### API nueva

```cpp
void EnsureCountCapacity(uint32_t frameIndex, uint32_t viewCount);
void ClearCounts(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;
void CopyCountsToReadback(ComputeCommandList& compute, uint32_t frameIndex, uint32_t viewCount) const;
std::span<const uint32_t> ReadVisibleCounts(uint32_t frameIndex, uint32_t viewCount) const;
static uint64_t GetCountByteOffset(uint32_t view, uint32_t bucket);
```

`ClearCounts` corre en un pass `CullClear` separado (antes de `InstanceCull`), porque poner contadores en 0 es un `vkCmdFillBuffer` (`WriteTransfer`), un tipo de acceso distinto al `ReadWriteBuffer` que usa el dispatch de culling — el `RenderGraph` necesita declarar ambos por separado para insertar la barrera correcta entre ellos.

**Check de aceptación**: misma imagen que `ZeroInstance` (salvo el riesgo de orden ya documentado), conteos visibles consistentes.

---

## Step 4 — Benchmark: columnas `culling`/`compaction` + dos bugs encontrados

### Qué se implementó

El benchmark (`BenchmarkPanel`) ya sabía sweepear Forward entre Direct/Indirect. Para Hybrid, el sweep es distinto — tres submodos en vez de dos, y la submisión Indirect queda fija (el culling GPU la requiere):

```cpp
// Cerberus-Editor/src/Panels/BenchmarkPanel.h
enum class HybridCullingSubmode { Off, ZeroInstance, Compact };
```

```cpp
// Cerberus-Editor/src/Panels/BenchmarkPanel.cpp — EndFrame()
if (m_HybridCullingSubmode == HybridCullingSubmode::Off)
    m_HybridCullingSubmode = HybridCullingSubmode::ZeroInstance;
else if (m_HybridCullingSubmode == HybridCullingSubmode::ZeroInstance)
    m_HybridCullingSubmode = HybridCullingSubmode::Compact;
else
{
    m_HybridCullingSubmode = HybridCullingSubmode::Off;
    ++m_CurrentCameraIndex; // recién acá avanza de cámara
}
```

Cada fila del CSV ahora lleva dos columnas nuevas, independientes de `mode` (que para Hybrid queda fijo en `"Indirect"` durante todo el sweep):

```cpp
// CSVRow
std::string Culling;    // "Off" / "GPU"
std::string Compaction; // "" / "ZeroInstance" / "Compact"
```

```cpp
// WriteCSV() — schema_version bumped 3 -> 4
out << "camera,pass,type,mean_ms,...,submitted_instances,submitted_triangles,culling,compaction\n";
```

Y las columnas `submitted_instances`/`submitted_triangles` que ya existían (antes siempre iguales al rango completo de la CPU) ahora reportan el **número real post-culling** cuando el run usa GPU culling:

```cpp
// Renderer/SceneRenderer/Hybrid/HybridDeferredSceneRenderer.cpp
void HybridDeferredSceneRenderer::GetSubmittedGeometry(
    bool useGPUCulling, uint32_t view, uint32_t bucket, const RasterDrawRange& range,
    uint32_t& outInstances, uint32_t& outTriangles) const
{
    if (useGPUCulling && !m_CullStatsCache.empty())
    {
        outInstances = m_CullStatsCache[view * RasterBucketCount + bucket];
        outTriangles = m_CullStatsCache[m_CullStatsViewCount * RasterBucketCount + view * RasterBucketCount + bucket];
        return;
    }
    outInstances = range.Count;      // sin GPU culling: el rango completo de la CPU
    outTriangles = range.TriangleCount;
}
```

`m_CullStatsCache` es justamente lo que devuelve `InstanceCulling::ReadVisibleCounts` — la stats readback que Step 3 construyó, leída una vez por frame en el `ImGui` y reutilizada aquí para el benchmark.

### Bug #1 — el pass de readback se culleaba a sí mismo

Al correr el benchmark con GPU culling, `submitted_instances`/`submitted_triangles` salían siempre en 0, aunque visualmente el culling claramente funcionaba (la imagen era correcta).

**Causa raíz**: `RenderGraph::Compile()` decide qué passes mantener con una búsqueda hacia atrás desde los "roots" — y hasta este punto, un pass solo era root si **escribía** algo. El pass `InstanceCullReadback` (el `vkCmdCopyBuffer` de GPU a CPU que alimenta `ReadVisibleCounts`) solo **lee** un buffer (`ReadTransfer`); nunca escribe nada que el graph rastree. Resultado: nada "dependía" de él según el algoritmo de alcanzabilidad, así que se marcaba como no alcanzado y se cculleaba — su `vkCmdCopyBuffer` simplemente nunca se grababa, y el buffer de readback se quedaba con lo que tuviera de antes (típicamente cero, al no haberse escrito nunca).

**El fix** — todo pass sin ningún acceso de escritura pasa a ser root incondicional también, no solo los que escriben:

```cpp
// Renderer/RenderGraph/RenderGraph.cpp — Compile()
// Un pass es root -- siempre se mantiene, nunca se cullea -- si:
//  - escribe algo; o
//  - NO tiene ningún acceso de escritura. Nada puede "depender" de un
//    lector puro (DependsOnPasses solo apunta de un pass a sus propios
//    prerequisitos, nunca al revés), así que el recorrido hacia atrás
//    nunca lo alcanzaría -- se cullearía siempre, incorrectamente. Su
//    único motivo de existir es un efecto secundario externo que el
//    graph no rastrea (p.ej. la copia GPU->CPU de InstanceCullReadback,
//    hacia un buffer host que nunca es un recurso importado).
std::vector<bool> kept(passCount, m_PassCullingEnabled ? false : true);
if (m_PassCullingEnabled)
{
    for (uint32_t passIndex = 0; passIndex < passCount; ++passIndex)
    {
        kept[passIndex] = true;
        toVisit.push_back(passIndex);
    }
    // ... recorrido hacia atrás sin cambios
}
```

Por qué importa documentarlo bien: hoy esto es un no-op (todavía no hay ningún pass que de verdad se cullee, porque no hay recursos transitorios propios del graph), pero en cuanto exista uno, cualquier otro pass de solo-lectura con efecto externo (otra readback, un `vkCmdCopyBuffer` de debug, etc.) caería en el mismo agujero si no se hubiera corregido la regla general.

### Bug #2 — memoria de readback no invalidada antes de leerla

Arreglar el bug #1 no alcanzó para que los números salieran bien — seguían en 0 (o basura), aunque ahora el `vkCmdCopyBuffer` sí se grababa.

**Causa raíz**: el buffer de readback usa `VMA_MEMORY_USAGE_GPU_TO_CPU` — host-visible, pero **no necesariamente host-coherente**. Esperar el fence del frame-in-flight garantiza que la copia de GPU ya terminó en memoria de GPU, pero no garantiza que esos bytes ya sean visibles para una lectura de CPU por `memcpy` sobre el puntero mapeado: sin invalidar explícitamente el rango, la CPU puede seguir viendo una copia cacheada vieja (normalmente todo ceros).

**El fix**:

```cpp
// Renderer/Memory/ResourceAllocator.h/.cpp — método nuevo
void ResourceAllocator::InvalidateMemory(VmaAllocation allocation, VkDeviceSize offset, VkDeviceSize size)
{
    vmaInvalidateAllocation(s_Data->Allocator, allocation, offset, size);
}
```

```cpp
// Renderer/Culling/InstanceCulling.cpp — ReadVisibleCounts()
uint8_t* source = allocator.MapMemory<uint8_t>(readbackBuffer->Allocation);
// El heap GPU_TO_CPU es host-visible pero no necesariamente
// host-coherente -- sin esto la CPU puede leer datos obsoletos
// (típicamente todo ceros) aunque la copia de GPU ya haya terminado.
allocator.InvalidateMemory(readbackBuffer->Allocation, 0, slotCount * sizeof(uint32_t));
std::memcpy(m_VisibleCountsScratch.data(), source, slotCount * sizeof(uint32_t));
```

Ambos bugs se diagnosticaron agregando un log temporal (`[T6-DIAG] frameIndex=... empty=... [0..3]=...`) y corriendo el `--benchmark` CLI directo hasta ver conteos reales y consistentes; el log se quitó por completo una vez confirmado el fix (sin rastro en el código final).

### Resultado

Con ambos bugs corregidos, el benchmark corrió 4 cámaras × {Off, GPU-ZeroInstance, GPU-Compact} × 3 runs en Release, con conteos reales por vista/bucket y tiempos de GPU por pass. El análisis completo (tablas, interpretación, la nota de que la mejora viene de la cascada 0 y no de la vista principal) está en [`docs/benchmarks/week2-instance-culling.md`](../benchmarks/week2-instance-culling.md).

---

## Qué queda después de Steps 1-4

T6 (GPU instance culling por frustum) está cerrado. Fuera de alcance explícitamente (ver el task doc): meshlets y cone culling (T7), HZB/occlusion (semana 3), LOD, culling para el path tracer.

---

## Nota aparte (no es parte de T6): bugs de importación de mesh encontrados al agregar overhead a la escena de benchmark

Mientras se agregaban mallas Stanford (Bunny/Dragon/Happy Buddha) a la escena de Bistro para generar más carga de geometría, aparecieron dos bugs de importación sin relación con el culling, que vale la pena dejar documentados porque son fixes permanentes en el motor:

**Explosión de vértices por `aiProcess_GenNormals`**: las mallas PLY crudas de Stanford no traen normales propias. `aiProcess_GenNormals` (normales *flat*, una copia de cada vértice por cara) multiplicó Dragon de 437.645 a ~2.6M vértices, agotando el presupuesto fijo de `GeometryPool` (intencional, ver `docs/tasks/T3-geometry-pool.md`) y provocando un crash silencioso vía `CORE_ASSERT` → `__debugbreak()`.

```cpp
// Asset/Assets/MeshAsset.cpp — GetMeshImportFlags()
uint32_t flags =
    aiProcess_CalcTangentSpace |
    aiProcess_Triangulate |
    aiProcess_SortByPType |
    aiProcess_GenSmoothNormals |   // antes: aiProcess_GenNormals
    aiProcess_GenUVCoords |
    aiProcess_JoinIdenticalVertices |
    aiProcess_ValidateDataStructure;
```

`aiProcess_GenSmoothNormals` calcula una normal por vértice original (promediada entre caras adyacentes) en vez de duplicar vértices por cara — evita la multiplicación por completo para cualquier fuente sin normales propias.

**Handle de `MeshSource` obsoleto**: el `.cmesh` de Happy Buddha apuntaba a un handle de `MeshSource` (`5580375068599813949`) que no existía en `AssetRegistry.cregistry` — el handle real registrado para ese `.ply` era otro (`11990747204907236876`). Corregido directamente en el `.cmesh` (archivo local, no versionado).
