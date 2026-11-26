# T6 - InstanceCull.comp explicado

## OutCounts en detalle

`OutArgs` es fácil de entender: un slot por comando de draw (`IndirectDrawCommand`),
uno por `(view, instancia)`. `OutCounts` es el contador asociado a esos drawsy
es más confuso porque hace dos trabajos a la vez y además guarda dos cosas
distintas en el mismo buffer. Vamos paso a paso con el código real.

### 1. Qué es un bucket en Cerberus

`RenderScene::BuildDrawStream` (`Cerberus/src/Renderer/Scene/RenderScene.cpp:61-141`)
clasifica cada `MeshInstanceProxy` una vez, al principio:

```cpp
// RenderScene.cpp:79-82
const auto& alpha = m_MeshRegister.MaterialProxies[instance->MaterialProxyIndex].GPUData.AlphaParameters;
const uint32_t bucket = GetRasterBucketIndex(alpha.y > 0.5f, alpha.z > 0.5f);
m_RasterBucketIndices[i] = bucket;
++m_DrawRanges[bucket].Count;
```

`GetRasterBucketIndex` está en `RenderScene.h:30-35`:

```cpp
constexpr uint32_t RasterBucketCount = 4;
// Opaque back/none, then masked back/none; shared with pipeline setup.
constexpr uint32_t GetRasterBucketIndex(bool masked, bool twoSided)
{
    return uint32_t(masked) * 2u + uint32_t(twoSided);
}
```

Los dos booleanos que separan los 4 buckets son:

- `masked` (`alpha.y > 0.5f`): si el material usa alpha-test (necesita su propio
  pipeline/shader que puede descartar píxeles) o no.
- `twoSided` (`alpha.z > 0.5f`): si el material desactiva el back-face culling
  (necesita un pipeline con `cullMode = NONE`) o no.

Por qué cada combinación necesita su propio draw: cada una de las 4
combinaciones usa un `GraphicsPipeline` distinto (compara
`m_PreDepthBucketPipelines`/`m_ShadowBucketPipelines`/`m_ForwardBucketPipelines`,
cada uno un `std::array<Handle<GraphicsPipeline>, RasterBucketCount>` en
`HybridDeferredSceneRenderer.h:158-160`). Un único `vkCmdDrawIndexedIndirect`
sólo puede usar un pipeline bindeado, así que no se puede mezclar instancias de
distinto bucket en el mismo draw. Los 4 buckets son:

| bucket | masked | twoSided | significado |
|---|---|---|---|
| 0 | no | no | Opaque, back-face cull |
| 1 | no | sí | Opaque, two-sided (sin culling) |
| 2 | sí | no | Masked (alpha-test), back-face cull |
| 3 | sí | sí | Masked (alpha-test), two-sided |

Después de clasificar, `BuildDrawStream` reordena las instancias para que cada
bucket ocupe un rango **contiguo** de índices de instancia
(`RenderScene.cpp:84-98`, `m_DrawRanges[bucket].FirstInstance`/`.Count`). Esto es
clave para el shader: como el orden es estable, `InstanceCull.comp` puede
encontrar el bucket de una instancia sólo a partir de su índice, sin necesitar
un buffer de "bucket por instancia" (ver sección 4).

### 2. Vistas por frame

Un frame normal con luz direccional que castea sombra tiene **5 vistas**:
1 cámara principal + `ShadowCascadeCount` = 4 cascadas
(`Cerberus/src/Renderer/SceneRenderer/Forward/Passes/ShadowPass.h:17`).

El orden y el pass que dibuja cada una, visto en
`HybridDeferredSceneRenderer.cpp:876-894`:

```cpp
std::array<CullView, 1 + ShadowCascadeCount> cullViews{};
uint32_t cullViewCount = 0;
// ...
cullViews[cullViewCount++] = m_FrozenMainCullView;   // view 0 = cámara
// ...
for (uint32_t cascadeIndex = 0; cascadeIndex < ShadowCascadeCount; ++cascadeIndex)
{
    cullViews[cullViewCount++] = BuildCullView(m_ShadowCascades[cascadeIndex].ViewProjection, CullView_SkipNearPlane);
}
```

| view index | qué es | qué pass la consume |
|---|---|---|
| 0 | cámara principal | `PreDepth` (línea 958-988) y `ForwardGeometry` (línea 1058+) — ambas pasan `view = 0` a `GetSubmittedGeometry`/`GetViewByteOffset` |
| 1 | cascada 0 | `Shadow[0]` |
| 2 | cascada 1 | `Shadow[1]` |
| 3 | cascada 2 | `Shadow[2]` |
| 4 | cascada 3 | `Shadow[3]` |

Cada cascada es su propio `AddGraphicsPass` (comentario en
`HybridDeferredSceneRenderer.cpp:990-993`: no pueden compartir rendering scope
porque cada una escribe a un `RenderTargetTexture` distinto), y el índice de
vista que le toca es `1 + cascadeIndex` (`HybridDeferredSceneRenderer.cpp:1000-1002`).
Si no hay luz que castee sombra (`hasShadowCastingLight == false`), sólo existe
la vista 0.

### 3. El array OutCounts entero (con estos 5 views, 4 buckets)

`EnsureCountCapacity` (`InstanceCulling.cpp:219-267`) reserva
`viewCount * RasterBucketCount * 2` uints: la región 1 (contadores de instancias
visibles) seguida inmediatamente de la región 2 (contadores de triángulos
visibles), del mismo tamaño. Con `viewCount = 5`, `RasterBucketCount = 4`:
20 + 20 = 40 elementos (160 bytes).

Región 1 — instancias visibles, índice = `view * 4 + bucket`:

| índice | view | bucket | significado |
|---|---|---|---|
| 0 | 0 (cámara) | 0 (Opaque, back-cull) | instancias visibles de ese bucket en la cámara |
| 1 | 0 | 1 (Opaque, two-sided) | " |
| 2 | 0 | 2 (Masked, back-cull) | " |
| 3 | 0 | 3 (Masked, two-sided) | " |
| 4 | 1 (cascada 0) | 0 | instancias visibles de ese bucket en la cascada 0 |
| 5 | 1 | 1 | " |
| 6 | 1 | 2 | " |
| 7 | 1 | 3 | " |
| 8 | 2 (cascada 1) | 0 | ... |
| 9 | 2 | 1 | |
| 10 | 2 | 2 | |
| 11 | 2 | 3 | |
| 12 | 3 (cascada 2) | 0 | |
| 13 | 3 | 1 | |
| 14 | 3 | 2 | |
| 15 | 3 | 3 | |
| 16 | 4 (cascada 3) | 0 | |
| 17 | 4 | 1 | |
| 18 | 4 | 2 | |
| 19 | 4 | 3 | |

Región 2 — triángulos visibles (misma indexación, pero con offset
`ViewCount * RasterBucketCount = 20`, línea 90 del shader):

| índice | = región 1 + 20 | view | bucket | significado |
|---|---|---|---|---|
| 20 | 0 | 0 (cámara) | 0 | triángulos visibles de ese bucket en la cámara |
| 21 | 1 | 0 | 1 | " |
| 22 | 2 | 0 | 2 | " |
| 23 | 3 | 0 | 3 | " |
| 24 | 4 | 1 (cascada 0) | 0 | triángulos visibles de ese bucket en la cascada 0 |
| 25 | 5 | 1 | 1 | " |
| 26 | 6 | 1 | 2 | " |
| 27 | 7 | 1 | 3 | " |
| ... | ... | ... | ... | mismo patrón hasta índice 39 (view 4, bucket 3) |

La región 2 **nunca la lee la GPU para dibujar**: `DrawIndexedIndirectCount`
sólo lee la región 1 (ver sección 5). Es puramente para el readback de stats
(`InstanceCulling.h:107-114`, `ReadVisibleCounts`).

### 4. Un objeto concreto: bucket 1, visible desde la cascada 0

Inventamos un `MeshInstanceProxy` que cayó en el bucket 1 (Opaque, two-sided)
al construir el draw stream, con índice de instancia global `instanceIndex`
dentro del rango `[BucketFirstInstance[1], BucketFirstInstance[1] + BucketCount[1])`.
Lo probamos contra la cascada 0, que es la vista `viewIndex = 1` (sección 2).
Seguimos `InstanceCull.comp:50-105` invocación por invocación para
`(instanceIndex, viewIndex=1)`:

1. `culled = IsSphereOutsideFrustum(...)` → `false` (el objeto es visible desde
   esa cascada; es la premisa del ejemplo).
2. El bucle de `bucket` (líneas 64-72) recorre `BucketFirstInstance`/`BucketCount`
   y encuentra `bucket = 1`, porque `instanceIndex` cae en ese rango.
3. Como `!culled`, entra al bloque de las líneas 81-96:
   - `slot = atomicAdd(Cull.OutCounts.Values[viewIndex * 4 + bucket], 1u)`
     → `atomicAdd(OutCounts.Values[1*4+1], 1u)` = `atomicAdd(OutCounts.Values[5], 1u)`.
     El **valor que devuelve** `atomicAdd` es el valor *antes* de sumar 1 — es
     decir, cuántas instancias visibles de `(view=1, bucket=1)` ya habían
     pasado por aquí antes que este hilo. Ese valor es `slot`, el hueco que le
     toca a este hilo dentro de su bucket. Al final del dispatch, `OutCounts.
     Values[5]` queda con el total de instancias visibles de `(view=1, bucket=1)`
     — exactamente la fila 5 de la tabla de la sección 3.
   - En paralelo, línea 90: `atomicAdd(Cull.OutCounts.Values[Cull.ViewCount*4 +
     viewIndex*4 + bucket], instance.IndexCount/3u)` → con `ViewCount=5`:
     `atomicAdd(OutCounts.Values[20 + 1*4+1], triángulos)` =
     `atomicAdd(OutCounts.Values[25], IndexCount/3)` — fila 25 de la tabla
     (región 2, mismo `(view, bucket)`).
   - Si `CompactMode == 1` (Compact): `writeIndex = BucketFirstInstance[1] +
     slot`. Si, por ejemplo, `BucketFirstInstance[1] = 120` y a este hilo le
     tocó `slot = 7` (siete instancias visibles de ese bucket/vista ya se
     habían registrado), `writeIndex = 127`, y el comando de draw se escribe en
     `OutArgs.Values[viewIndex * InstanceCount + writeIndex]` =
     `OutArgs.Values[1 * InstanceCount + 127]`. Esa es la posición **compactada**:
     sólo instancias visibles ocupan slots, sin huecos.
4. Si en cambio `CompactMode == 0` (ZeroInstance, líneas 98-104): el slot no se
   usa para la posición de escritura; cada instancia escribe siempre en su slot
   fijo `OutArgs.Values[viewIndex * InstanceCount + instanceIndex]` =
   `OutArgs.Values[1 * InstanceCount + instanceIndex]`, con `InstanceCount = 1`
   (visible). `OutCounts` en este modo sólo sirve para las stats, no para saber
   dónde escribir.

### 5. Dónde se consume cada elemento

**GPU, modo Compact — `PreDepthPass`** (vista 0, cámara). En
`HybridDeferredSceneRenderer.cpp:981-986`, por cada bucket:

```cpp
RenderPreDepthPass(graphics,
    PreDepthPassResources{ m_PreDepthBucketPipelines[bucket], preDepthBindings[bucket] },
    PreDepthPassParameters{ drawStream, range.Count, vertexBufferAddress, instanceBufferAddress,
        indexBuffer, useIndirect, indirectArgs, range.Count,
        mainViewByteBase + uint64_t(range.FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
        useCompactMode, cullCountBuffer, InstanceCulling::GetCountByteOffset(0, bucket) });
```

`GetCountByteOffset(view, bucket)` (`InstanceCulling.cpp:269-272`):

```cpp
uint64_t InstanceCulling::GetCountByteOffset(uint32_t view, uint32_t bucket)
{
    return (uint64_t(view) * RasterBucketCount + bucket) * sizeof(uint32_t);
}
```

Para `(view=0, bucket=1)`: `(0*4+1)*4 = 4` bytes — el offset en bytes del
mismo índice 1 de la tabla de la sección 3 (índice × 4 bytes/uint32).

Dentro de `RenderPreDepthPass` (`PreDepthPass.cpp:27-37`), cuando
`UseIndirectCount` es true:

```cpp
commandList.ExecuteDrawIndirectCount(drawArea, parameters.IndirectArgs, parameters.IndirectByteOffset,
    parameters.IndirectCount, parameters.IndirectCountByteOffset, parameters.IndirectDrawCount);
```

y `GraphicsCommandList::ExecuteDrawIndirectCount` (`GraphicsCommandList.cpp:613-654`)
termina en:

```cpp
DrawIndexedIndirectCount(args, byteOffset, count, countOffset, maxDrawCount, sizeof(IndirectDrawCommand));
```

que llama directamente (`GraphicsCommandList.cpp:487`):

```cpp
vkCmdDrawIndexedIndirectCount(GetNative(), argsBuffer->Buffer, offset, countBuffer->Buffer, countOffset, maxDrawCount, stride);
```

Es decir: la GPU lee en `countOffset` (el valor que calculó `GetCountByteOffset`)
el número real de draws a ejecutar desde `OutArgs`, con `maxDrawCount =
range.Count` como cota superior (el tamaño del bucket conocido por la CPU).
Esta llamada **sólo lee la región 1**; nunca toca los bytes ≥ `ViewCount * 16`
(región 2).

**GPU, modo Compact — pass de sombras**. Mismo patrón, pero con la vista de la
cascada en vez de 0. `HybridDeferredSceneRenderer.cpp:1029-1034`:

```cpp
RenderShadowPass(graphics,
    ShadowPassResources{ m_ShadowBucketPipelines[bucket], shadowBindings[bucket] },
    ShadowPassParameters{ drawStream, range.Count, vertexBufferAddress, instanceBufferAddress,
        indexBuffer, useIndirect, indirectArgs, range.Count,
        cascadeViewByteBase + uint64_t(range.FirstInstance) * sizeof(IndirectDrawCommand), range.StreamOffset,
        useCompactMode, cullCountBuffer, InstanceCulling::GetCountByteOffset(1 + cascadeIndex, bucket) }, cascade);
```

Para la cascada 0 esto es `GetCountByteOffset(1, bucket)`. `RenderShadowPass`
(`ShadowPass.cpp:163-173`) llama a `ExecuteDrawIndirectCount` exactamente igual
que `RenderPreDepthPass`.

**CPU — lectura de la región 2 (stats)**. `ReadVisibleCounts`
(`InstanceCulling.cpp:336-360`) copia **todo** el buffer de readback (las dos
regiones, `slotCount = viewCount * RasterBucketCount * 2`) a
`m_VisibleCountsScratch` tras invalidar la memoria mapeada (necesario porque el
heap `GPU_TO_CPU` es host-visible pero no necesariamente host-coherent). Se
llama en `HybridDeferredSceneRenderer.cpp:902-904`, al principio del frame y
**antes** de volver a tocar el slot de `frameIndex` (`EnsureCountCapacity`/
`ClearCounts`/`Dispatch`/`CopyCountsToReadback` de este mismo frame):

```cpp
const std::span<const uint32_t> cullStats = m_InstanceCulling->ReadVisibleCounts(frameIndex, cullViewCount);
m_CullStatsCache.assign(cullStats.begin(), cullStats.end());
m_CullStatsViewCount = cullViewCount;
```

Y `GetSubmittedGeometry` (`HybridDeferredSceneRenderer.cpp:775-789`) es quien
finalmente separa las dos regiones por índice:

```cpp
const uint32_t instanceIndex = view * RasterBucketCount + bucket;
const uint32_t triangleIndex = m_CullStatsViewCount * RasterBucketCount + instanceIndex;
outInstances = m_CullStatsCache[instanceIndex];
outTriangles = m_CullStatsCache[triangleIndex];
```

De aquí salen las columnas `submitted_instances`/`submitted_triangles` del CSV
del benchmark (ver `T6-steps2-4-resumen.md`).

### Resumen índice vs offset vs dirección vs valor

- **Índice de elemento** en `OutCounts` (lo que usa el shader): `view *
  RasterBucketCount + bucket` para instancias, `+ ViewCount * RasterBucketCount`
  para triángulos. Es un índice dentro de `CullCountBuffer.Values[]`.
- **Offset en bytes** (lo que usa `vkCmdDrawIndexedIndirectCount` vía
  `GetCountByteOffset`): el mismo índice × `sizeof(uint32_t)` = × 4. Sólo existe
  para la región 1 — la GPU nunca necesita un offset en bytes de la región 2.
- **Dirección** (`buffer_reference`): `Cull.OutCounts` en el shader es un
  puntero GPU (`CullCountBuffer` con `buffer_reference2`), construido en C++ a
  partir de `countBuffer->GetDeviceAddress()` (`InstanceCulling.cpp:308`,
  `pushConstants.CountBufferAddress`). El offset en bytes de arriba se suma a
  esa dirección fuera del shader, en la llamada a `vkCmdDrawIndexedIndirectCount`.
- **Valor almacenado**: un `uint32_t` — un contador (instancias o triángulos
  visibles), nunca un índice ni una dirección.
