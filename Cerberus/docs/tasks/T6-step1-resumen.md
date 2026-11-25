# T6 — Step 1: Buffer tracking en el RenderGraph

Resumen para referencia propia de lo hecho en esta sesión. El documento técnico "formal" de la feature está en [`docs/RenderGraph.md`](../RenderGraph.md) (sección "Buffers"); esto es la explicación en español de qué se hizo, por qué, y qué problema resolvió.

## 1. ¿Qué es T6 y dónde entra este Step 1?

`T6` (`docs/tasks/T6-hybrid-gpu-instance-culling.md`) es la tarea que mete *GPU-driven rendering* en Cerberus: en vez de que la CPU decida qué instancias dibujar, un compute shader va a cullear cada instancia contra el frustum (cámara + cascadas de sombra) y va a escribir los argumentos de dibujo directamente en GPU, que luego se consumen con `DrawIndexedIndirectCount`.

Para que eso funcione hace falta un prerequisito: el `RenderGraph` (el sistema que ordena los passes del frame y mete las barreras de sincronización automáticamente) **solo sabía rastrear texturas**. No tenía ningún concepto de "buffer" — no podía saber que un compute pass escribió un buffer y que un pass de render después lo necesita leer, y por lo tanto no podía insertar la barrera correcta entre los dos.

**Step 1 es exactamente eso: enseñarle al RenderGraph a rastrear buffers**, igual que ya rastreaba texturas. Sin esto, cualquier intento de Step 2 (el culling real) sería o incorrecto (sin barreras, con corrupción/race conditions) o habría que escribir barreras manuales a mano en cada sitio, rompiendo la idea de que el RenderGraph es quien se encarga de eso.

## 2. Qué se implementó

- **`RGBufferHandle`**: el equivalente de `RGTextureHandle` pero para buffers (antes el graph solo tenía handles de textura).
- **5 nuevos tipos de acceso** (`RGAccessKind`) para buffers, análogos a los que ya existían para texturas:
  - `ReadBuffer` / `WriteBuffer` / `ReadWriteBuffer` — lectura/escritura genérica desde un shader.
  - `ReadIndirectArgs` — lectura como argumentos de draw indirecto (lo que va a usar `DrawIndexedIndirectCount` en Step 2).
  - `WriteTransfer` — escritura por `vkCmdFillBuffer` (para poner contadores en 0 al empezar el frame).
- **`RenderGraph::ImportBuffer(...)`**: para que un buffer que ya existe (creado fuera del graph) entre al sistema de tracking, igual que `ImportImage` ya hacía con texturas.
- **`CommandListBase::InsertBufferBarrier(...)`**: la pieza de RHI que realmente inserta la barrera de Vulkan (`VkBufferMemoryBarrier`) para un buffer. Es el equivalente de `Image::InsertImageMemoryBarrier`, pero sin `VkImageLayout` porque un buffer no tiene layout.
- **`ComputeCommandList::FillBuffer(...)`**: wrapper de `vkCmdFillBuffer`, necesario para poner contadores de culling en 0 cada frame (Step 2 lo va a usar).
- **Prueba de validación temporal** (ya eliminada, ver sección 4): un compute pass que escribía un buffer y un pass gráfico que lo leía como `ReadIndirectArgs` en el mismo frame, para probar en la práctica que el graph mete la barrera correcta y Vulkan no se queja.

Todo esto vive en paralelo al camino de texturas (no se fusionó en una sola ruta de código) a propósito: texturas y buffers tienen reglas distintas (layouts, formatos de barrera), y mezclar los dos caminos habría hecho el código más difícil de razonar a cambio de ahorrar poca duplicación. Esto sigue la guía de `CLAUDE.md` de no introducir abstracciones "porque se ven más limpias" si no hay una necesidad concreta.

## 3. El bug real que encontré (y el porqué de buena parte de la sesión)

Al correr la prueba de validación, el motor **crasheaba sin ningún mensaje de error**, ni en Debug ni en consola.

**Causa raíz**: en `RenderGraph::Execute()`, cuando varios passes gráficos consecutivos comparten el mismo "rendering scope" (el mismo `vkCmdBeginRendering`/`vkCmdEndRendering` de Vulkan — ver la distinción "logical pass vs. RHI rendering scope" de `CLAUDE.md`), el código que construye esa info recorría *todos* los accesos de esos passes y hacía `m_Resources[access.Resource.Index]` **sin revisar primero si ese acceso era de buffer o de textura**. Un acceso de buffer nunca llena `access.Resource` (usa `access.BufferResource`), así que ese índice quedaba en un valor inválido (`UINT32_MAX`), y eso es un acceso fuera de rango de un `std::vector` — comportamiento indefinido, que en este caso se manifestaba como un crash silencioso.

Esto no se veía porque el proyecto tiene dos macros de assert (`ASSERT` y `CORE_ASSERT`) y la que se usaba en esos sitios (`CORE_ASSERT`) tiene su log comentado con un comentario de bloque `/* ... */`, que el preprocesador borra *antes* de que el macro se expanda — es decir, el assert solo hacía `__debugbreak()` sin imprimir nada, nunca llegó a loguear el problema.

**Por qué importa arreglarlo ahora y no "después"**: este bug iba a aparecer tarde o temprano en cuanto cualquier pass mezclara accesos de buffer y de textura en un mismo rendering scope — que es exactamente lo que Step 2 necesita hacer (el pass de Forward va a leer un buffer de args indirectos *y* escribir en SceneColor/SceneDepth en el mismo scope). Encontrarlo y arreglarlo en Step 1, con una prueba mínima, evita que aparezca después mezclado con el código de culling real, donde sería mucho más difícil de diagnosticar.

**El fix**: mover el `m_Resources[access.Resource.Index]` para adentro de cada rama `if`/`else if` que corresponde a un tipo de acceso de textura, en vez de hacerlo una sola vez antes de los dos `if`. Así un acceso de buffer simplemente no entra a ninguna rama y no se toca `m_Resources` con un índice inválido.

Para diagnosticarlo sin debugger nativo disponible, usé logging temporal (swapeando puntualmente algunos `CORE_ASSERT` por `ASSERT` para que sí loguearan, más unas líneas `[DIAG]` de rastreo) — todo esto se revirtió por completo una vez encontrado el bug; no quedó ningún rastro en el código final (confirmado con `grep`).

## 4. Qué quedó, qué se limpió

- El bug está arreglado de forma permanente en `RenderGraph.cpp`.
- La prueba de validación (el buffer de self-test, el compute pass que lo llenaba, el `DrawIndexedIndirect` extra en Forward) era código **temporal, solo para esta validación** — se quitó por completo de `HybridDeferredSceneRenderer.h/.cpp` una vez confirmado que el sistema funciona. No queda como feature permanente porque no cumple ningún propósito en el renderer real, solo era un caso de prueba.
- Todo el logging/diagnóstico temporal (macros swapeadas, líneas `[DIAG]`, contador de frame) se revirtió.
- `docs/RenderGraph.md` se actualizó con una sección completa de "Buffers" (tipos, motivación, los 5 `RGAccessKind`, y una nota explícita documentando la clase de bug encontrada en el punto 3, para que no se repita en un futuro call site).
- Validado con builds limpios de Debug y Release (0 warnings) y una corrida completa del benchmark en Release (sweep de cámaras × modos de submission) sin errores de validación de Vulkan nuevos.

## 5. Qué problema resuelve esto, en una frase

Antes de este Step, el RenderGraph no tenía forma de garantizar sincronización correcta entre un pass que escribe un buffer en GPU y otro que lo lee después — que es el requisito mínimo para que el culling GPU-driven (el objetivo real de T6) sea posible sin barreras manuales ni bugs de sincronización silenciosos. Ahora esa garantía existe, está probada, y el bug de out-of-bounds que habría aparecido al usarla en el renderer real ya fue encontrado y corregido antes de que el código de culling dependiera de él.

## 6. Qué sigue

Step 2 (`CullViews` + pass de culling en modo `ZeroInstance`, consumido con `DrawIndexedIndirect`) todavía no se empezó — queda pendiente de que decidas avanzar.
