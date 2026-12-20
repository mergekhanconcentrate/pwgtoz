# Hotfix `v0.10.4` — Vtables por instancia (`cl + 0x5d8`), Agility/NVIDIA y fallo de arranque en frío (Issue #2)

- **Rama:** `fix/v0.10.4-vtable-and-coldstart-nvidia` → `master` (base `8955560`, `v0.10.3`); **publicado `v0.10.4` (Release 12, 23/12/2026)**.
- **Paridad de referencia:** `refs/mesh-hybrid-rs` `v0.10.4` (commit `86c7dd5`), contrato `refs/mesh-hybrid-rs/docs/HOTFIX_V0104_CONTRACT.md`.
- **Compatibilidad binaria:** intacta (`ABI 11`, `meta_index.bin` `MHMI v1`, `pipeline_lib.bin` `MHPL v1`, `pso_cache.bin` `MHPC v2`). `shared/` sin cambios.
- **Estado:** implementado, verificado, auditado (`verifier`: **APTO** con observaciones no bloqueantes) y **publicado en GitHub (Release 12)** con `d3d12.dll` y `mesh_warmer.exe` adjuntos; benchmark 8 modos en `docs/BENCHMARK.md` y `docs/benchmark_results.json`. Evidencia en `build/verify_v0104/` y `build/verify_v0104/audit/` + `build/verify_v0104/interop/`.
- **Binarios v0.10.4 (Release x64):**
  - `d3d12.dll`: **1 562 112 B**, SHA-256 `E4CEB232316623BACC25A4D145C1517CC6E252D76AAACB838846BF3A4106320E`.
  - `mesh_warmer.exe`: **1 197 568 B**, SHA-256 `4BE701C92E204E5B3E5B563E4391A92FD0D54A9AF33A2C2BFEED35DA1888ECB8`.
  - `bench_harness.exe` (nuevo target CMake): **61 440 B**, SHA-256 `FC8FFE822362B343E7523DB554E040934B2F711E7B0CAC78F4F82C91A0FB8110`.

## Bloque 1 — Port 1:1 del contrato Rust `v0.10.4` (`SlotTab`, QI y hooks CL/Device)

### Causa raíz del fallo de arranque D3D12Core 1.620.2+ (Issue #1)
- `D3D12Core` 1.620.2+ usa una vtable por instancia incrustada en el objeto (`cl + 0x5d8`) y una plantilla estática compartida en estado cerrado. Tras `Close()`, `v0.10.3` parcheaba la plantilla estática; las CLs creadas después copiaban la plantilla ya parcheada (slots 0/2/Close/Reset con hooks).
- El early-return `if (vt[slot] == hook) return;` de `HookSlot` no registraba esa vtable ni su original; `OrigFor` no la encontraba y caía al fallback `n != 1 -> NULL`. Los hooks devolvían `E_FAIL`/0 sin llamar al original: rompía `QI`, `Close`, `Reset`, `Release` y `CreateSwapChainForHwnd`/`CommandAllocator::Reset`.
- `ClCoreHooksInstalled` enmascaraba el fallo de `QI(GraphicsCommandList)` devolviendo `true` para listas gráficas.

### Corrección C++ (`src/proxy/proxy.cpp`)
1. **`SlotTab` ilimitado con resolución canónica** (paridad `slottab.rs`):
   - sin `kMaxVtables` ni descarte silencioso;
   - `canonicalOrig` atómico (primer original observado por slot) + mapa dinámico `(vt, orig)` solo para originales no canónicos (`dynamicCount` atómico para lookup sin lock en el caso común);
   - lecturas/escrituras atómicas reales (`std::atomic_ref<void*>`) sobre puntero de vtable y slots;
   - `OrigFor` atómico: si el slot no es el hook devuelve su propio original; si es el hook resuelve override dinámico o `canonicalOrig` (nunca `nullptr` para slot hookeado);
   - `HookSlot`: si `cur == hook` no reescribe ni llama `VirtualProtect`; en páginas `PAGE_READWRITE`/`PAGE_EXECUTE_READWRITE`/`PAGE_WRITECOPY`/`PAGE_EXECUTE_WRITECOPY` (sin `PAGE_GUARD`) escribe con store atómico **sin `VirtualProtect`**; en páginas de solo lectura usa `VirtualProtect` temporal + store + restauración; publica `canonicalOrig` antes del store; inserta/elimina entrada dinámica según `cur == canonicalOrig`;
   - `UnregisterVtable`/`UnregisterClVtable` (todos los SlotTabs de CL: Close, Reset, ClearState, Draw*, Dispatch, Copy*, Resolve*, IA*, RS*, OM*, SetPSO, ResourceBarrier, ExecuteBundle, SetDescriptorHeaps, Compute/Graphics RS, 12 root setters, index/vertex buffers, OMSetRenderTargets, Clear*/Discard, queries, Predication, ExecuteIndirect, Begin/EndRenderPass, DispatchMesh, Barrier, Release, QueryInterface). `Hk_ClRelease` captura la vtable antes del `Release` original y con retorno 0 desregistra, llama `OnClDestroyed` y `OnCmdDestroyed`.
2. **`HookCommandList`/`QueryInterface`**:
   - hooks `IUnknown::QueryInterface` en Device/CL con guardas TLS, filtros `RiidIsDeviceQi` (solo `ID3D12Device`/`Device1..17`) y `RiidIsHookableClQi` (excluye `IUnknown`/`Object`/`DeviceChild`/`CommandList`);
   - post-hook idempotente: `Hk_ClQueryInterface` solo llama `HookCommandList(*ppv)` si `!ClCoreHooksInstalled(*ppv)`; `Hk_DevQueryInterface` solo llama `HookDevice(*ppv)` si `!DeviceDirectHooksInstalled(*ppv)` (slot 0 y slot 12); sin original devuelve `E_NOINTERFACE` (paridad Rust);
   - `ClCoreHooksInstalled`: si falla `QI(ID3D12GraphicsCommandList)`, solo acepta como no gráfica una lista `COPY`/`VIDEO_*` (`ClGetTypeSafe`), nunca `DIRECT`/`BUNDLE`/`COMPUTE`;
   - re-hook tras `Reset()`/`Close()` con traza `reset_vtable_change`/`close_vtable_change` y red `EnsureCommandListHooked` en `ExecuteCommandLists`.
3. **Debug Layer (hallazgo adicional):** el wrapper del Debug Layer reenvía `SetPipelineState` a una vtable interna también hookeada; se añadió `EmuSetPipelineStateForward` con guarda thread-local `g_emuForceForwardSetPso` para permitir el reenvío interno de emulación sin bloquear el PSO gfx real.
4. **Tests nuevos:** `tests/cpp/test_v0104_vtable.cpp` (>300 vtables heap sin tope, copia de plantilla parcheada -> `canonicalOrig`, heap RW sin `VirtualProtect` y protección intacta, página read-only con `VirtualProtect` + restauración, originales no canónicos en mapa dinámico + `UnregisterVtable`, vtable desconocida devuelve su slot, QI/Release/Reset/Close). Test GPU real `--gpu-swapchain` (`mesh_swapchain_gpu`): ventana oculta + `IDXGIFactory4` + `CreateSwapChainForHwnd` + cola hookeada + `CreateCommandAllocator` + `CreateCommandList1` + `Reset`/`Close` + `ExecuteCommandLists` + fence + `CommandAllocator::Reset`, todo `S_OK`.

### Política dinámica Agility en `src/warmer/`
- Revisada y mantenida la política `v0.10.3` sin cambios: exports reales `D3D12SDKVersion`/`D3D12SDKPath` activados solo con `--sdk-version`/`--sdk-path` y `D3D12\D3D12Core.dll` presente; si no, se neutralizan (`version=0`, `path=""`) para runtime inbox; staging copia el árbol `D3D12\` completo (incluido `D3D12SDKLayers.dll` si existe). No rompe el fix 80/80 PSOs en GTX 1060.

## Bloque 2 — Diagnóstico forense y fix del `0x887A0005 (DEVICE_REMOVED)` en `gpu cold 1` (Issue #2)

### Evidencia disponible (`build/issue2_v0103/`, `build/issue2_gtx1060/`)
- `build/issue2_v0103/` corresponde a una ejecución `IndirectLarge` correcta en GTX 1060 6GB (hash `0x23e559f629567091`, `mh_fast` 43.32 µs, `mh_fallback` 82.30 µs), sin `pipeline_lib.bin`/`pso_cache.bin` cargados en `runs/mh_fast` (solo `cache/translated`).
- `build/issue2_gtx1060/warmer_cpp/` es evidencia v0.10.2 previa al fix Agility (`5/5` PSOs fallidos con `0x80070057` por runtime inbox); `warmer_rs` falló `80/80` por la misma razón.
- El fallo reportado en frío aparece cuando `mesh_warmer.exe` ya generó `pipeline_lib.bin` (39 424 B en GTX 1060) y `bench_harness.exe` ejecuta `CreatePipelineState(&sd)` en un proceso fresco: `hr=0x887A0005 (DXGI_ERROR_DEVICE_REMOVED)`.

### Causa raíz detectada — violación de vida útil del blob de `CreatePipelineLibrary`
- Documentación oficial de `ID3D12Device1::CreatePipelineLibrary`: *el puntero `pLibraryBlob` debe permanecer válido durante toda la vida del objeto `ID3D12PipelineLibrary` devuelto; el runtime no copia los datos*.
- En `src/proxy/emu.cpp` (`InitPsoCacheLocked`), `plBlob` era un `std::vector<uint8_t>` local; se destruía al salir del bloque tras `CreatePipelineLibrary`. `PsoCacheDeviceState` solo retenía `ComPtr<ID3D12PipelineLibrary1>`, no el buffer.
- En el primer `CreatePipelineState` (camino Zero-Parse `meta_index.bin`), el proxy invoca `LoadComputePipeline`/`LoadPipeline` sobre la librería; si el driver (NVIDIA) relee el blob serializado ya liberado (reutilizado por las asignaciones de `meta_index`/logs), puede provocar corrupción/DEVICE_REMOVED en vez de un `E_INVALIDARG` limpio. En AMD la librería parece parsear/copiar de forma eager, por lo que no se reproducía localmente.
- **Corrección C++:** `PsoCacheDeviceState::pipeLibBlob` (declarado antes de `pipeLib`) retiene el vector con dirección estable (contiguo y alineado 16 B por `operator new` x64), sin moverlo/modificarlo tras `CreatePipelineLibrary`, durante toda la vida de `pipeLib`; se limpia si la creación falla. El blob de `pso_cache` sigue apuntando de forma estable a `st.entries` (sin mutación tras init).

### Comparativa de descriptores/streams warmer vs proxy (auditoría)
- **Claves:** ambos usan `MakePipelineKey(layoutHash, stage, bundleCrc32, auxHash)` (`shared/pipeline_lib_cache.h`); CS usa `aux_hash=0`, GFX/Tier0 usan `gfx_aux_hash = ComputeGfxAuxHash(gfx_state.bin, PS)`.
- **`pRootSignature`:** warmer crea las RS desde los sidecars `rs/<hash>.gfx.bin`/`.compute.bin`; el proxy crea `gfxVariantRs`/`computeVariantRs` desde exactamente esos mismos blobs (`BuildRootSignatureVariants` / `EnsureRsVariants`).
- **Stream gráfico:** warmer reconstruye `gfx_state.bin` (subobjetos POD del stream original) + ROOT_SIGNATURE + PS sidecar + VS artifact + PRIMITIVE_TOPOLOGY(TRIANGLE); el proxy en Zero-Parse construye `emuBaseStream` (mismos subobjetos POD en orden + ROOT_SIGNATURE al final) + PS del juego + VS fast + PRIMITIVE_TOPOLOGY(TRIANGLE). Orden/campos coinciden (`Flags=0`, `RTVFormats`/`SampleDesc` preservados en `gfx_state.bin`; `CachedPSO` solo se añade en la senda `pso_cache.bin`, no en el hit de `pipeline_lib`).
- **Diagnóstico/degradación añadida:** `LogDriverPsoFailure` registra `stage`, `source` (`pipeline_lib`/`pso_cache`/`live`/`stand_in`/...), `hr` simbólico y `removed_reason` (vía `GetDeviceRemovedReason`, con nombre simbólico) en `CreatePipelineLibrary`, `LoadComputePipeline`/`LoadPipeline`, `pso_cache rechazado`, creaciones live y `CreatePipelineState`; errores recuperables (`E_INVALIDARG`, adapter/driver mismatch) degradan limpiamente a `pso_cache`/compilación viva; ante `DEVICE_REMOVED` se corta sin reintentos ni más llamadas al driver.
- **Hallazgos extra corregidos bajo Debug Layer real:** (a) `track.cpp` consulta `GetGPUDescriptorHandleForHeapStart` solo en heaps `SHADER_VISIBLE` (elimina error 1315); (b) `TopologyCache` crea `rawIb` en `COMMON` y transiciona a `UNORDERED_ACCESS` (elimina warning 1328); (c) en GPUs sin mesh nativo el Debug Layer rechaza `D3D12_SHADER_VISIBILITY_MESH` (error 698), por lo que `bench_harness`/`run_benchmark.ps1` permiten `HARNESS_RS_VIS_ALL=1` (visibilidad `ALL`, flags `NONE`) solo en runs con Debug Layer, coherente en generación/warmup/cold y con el mismo hash `0xc8ac65937b9d7649`.

### Evidencia local con Debug Layer
- Host local: AMD Radeon (sin mesh nativo), Windows 10 19044, Agility `D3D12Core 1.618.3`.
- `ColdStart` (`PsoCount=1`, Debug Layer): `mh_prewarmed` y `mh_cold` `pixel_hash=0xc8ac65937b9d7649`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`; `mh_prewarmed` carga `pipeline_lib.bin` (5 entries/1756 B), `meta_index.bin` (1 entry/3 blobs) y `pso_cache.bin` (5 entries) con hits `pipeline_lib` cs/gfx + `meta_index`.
- `ColdStartHeavy` (`PsoCount=16`, Debug Layer): mismo hash, 0 errores/warnings InfoQueue; warmer `pipeline_lib` 80 entries/14956 B, `meta_index` 16 entries/3 blobs, `pso_cache` 80 entries; `mh_prewarmed` carga y matchea caches (32 hits pipeline_lib/meta; `pso_cache_log_hits=32`); `pso_create_ms` prewarmed 8.017 ms vs cold 77.091 ms.
- `mesh_coldstart_debug_layer` (ctest): cold real con caches presentes y Debug Layer, hash esperado, `d3d12_debug_layer=true`, `pipeline_lib=1`, `meta_index=1`, errores/warnings 0.

### Nota de portabilidad a Rust `v0.10.5` (`refs/mesh-hybrid-rs`)
- La **misma causa raíz** existe en `refs/mesh-hybrid-rs/crates/mh-emu/src/cache.rs` (`init_pso_cache_locked`): `lib_file.blob` es un `Vec<u8>` local dentro del `if let Ok(lib_file) = ...` y se libera al salir del bloque mientras `st.pipe_lib` (creado por `CreatePipelineLibrary` con `lib_file.blob.as_ptr()`) sigue vivo. No se modificó `refs/` (regla estricta).
- **Checklist Rust `v0.10.5`:**
  1. Añadir `pipe_lib_blob: Vec<u8>` (o buffer estable equivalente) a `PsoCacheDeviceState`; mover/copiar el blob del fichero antes de `CreatePipelineLibrary` y mantenerlo sin mover/modificar durante toda la vida de `pipe_lib` (limpiar si falla la creación).
  2. Revisar el resto de punteros pasados al driver cuya vida útil exceda la llamada (`CachedPSO` y streams ya usan buffers vivos durante la llamada; `pso_cache` en Rust devuelve `Vec<u8>` clonado por valor, correcto).
  3. Añadir test de regresión que verifique que el blob de `pipeline_lib.bin` permanece vivo tras `init_pso_cache_locked` (p.ej. puntero/dirección retenida en estado) y repetir `gpu cold 1` con `pipeline_lib.bin` en GTX 1060.

## Bloque 3 — Diagnóstico DRED + `GetDeviceRemovedReason()`
- `scripts/bench_harness.cpp`:
  - `CHECK_HR` y rutas de `CreatePipelineState`/`ExecuteCommandLists`/wait llaman `DiagDeviceRemoved`: imprime `GetDeviceRemovedReason()` en hex y nombre simbólico.
  - `MESH_HYBRID_DRED=1`: habilita DRED antes de `D3D12CreateDevice` (`ID3D12DeviceRemovedExtendedDataSettings`/`Settings1`: auto-breadcrumbs, page-fault, Watson dump, breadcrumb context) y al detectar DEVICE_REMOVED vuelca resumen acotado (`GetAutoBreadcrumbsOutput`, `GetPageFaultAllocationOutput`, nodos/VA/nombres).
  - `MESH_HYBRID_D3D12_DEBUG=1`: activa `ID3D12Debug` + `ID3D12InfoQueue`; imprime mensajes y resumen `[d3d12-debug] ... errors=N warnings=M`; campos aditivos JSON `d3d12_debug_layer`, `d3d12_infoqueue_errors`, `d3d12_infoqueue_warnings`; exit code 3 si hay errores InfoQueue.
  - `scripts/run_benchmark.ps1`: copia `D3D12SDKLayers.dll` junto a `D3D12Core.dll` en cada run dir cuando está disponible; soporta `-D3D12Debug` (o `MESH_HYBRID_D3D12_DEBUG=1`) activando debug solo en runs mesh-hybrid y validando `infoqueue_errors/warnings==0` en cold.
- `src/proxy/emu.cpp`: diagnóstico `driver_pso_failure` con `stage`, `hr`, `removed_reason`, `source` (`pipeline_lib`/`pso_cache`/`live`/...) y `layout`; degradación limpia y corte ante device removido.
- Smoke local `MESH_HYBRID_DRED=1`: `[d3d12-dred] enabled`, 0 errores/warnings, hash correcto.

## Bloque 4 — Verificación previa a auditoría (`verifier`: APTO)

### Build / tests
- Release x64 `/W4 --clean-first`: **0 errores, 0 warnings** (`build/verify_v0104/audit/build_clean.log`).
- `ctest --test-dir build -C Release --output-on-failure`: **5/5 PASS** (`mesh_registry_tests`, `mesh_hooks_gpu`, `mesh_swapchain_gpu`, `mesh_warmer_debug_smoke`, `mesh_coldstart_debug_layer`).
- Python `unittest discover -s tests/python`: **92/92 OK**; `tools/registry_schema.py --selftest`: OK.
- `build_and_warm.ps1 -Config Release`: OK (5/5 PSOs, 0 fallos, `pso_cache.bin` NanFree 2 entries SHA-256 `cc41d5c00c629e025bacbf5053dce7aa70cff24cc0fa975ea7e318925276f06d`, `D3D12MeshletRender` 22/22 emulados, `from_cache=1`, `nan_free=1`).

### Binarios / dumpbin
- `d3d12.dll`: **70 exports exactos** (69 nombres + ordinal 99 `[NONAME]`), **0 imports** de `d3d12.dll`/`dxcompiler.dll`/`dxil.dll`/`D3D12Core.dll` (solo 14 DLLs de sistema/CRT/dxgi).
- `mesh_warmer.exe`: **0 imports prohibidos**; exports `D3D12SDKVersion` y `D3D12SDKPath`.
- `bench_harness.exe`: nuevo target CMake para pruebas/benchmark, sin afectar exports del proxy.

### Samples
- `scripts/validate_samples.ps1 -Config Release`: **4/4 OK**, `skipped=0`, `failed_files=0`, `logs/failed/` vacío:
  - `MeshletRender` FAST=1389 / FALLBACK=0
  - `MeshletInstancing` FAST=463 / FALLBACK=0
  - `MeshletCull` FAST=0 / FALLBACK=9
  - `DynamicLOD` FAST=0 / FALLBACK=8

### Interoperabilidad cruzada `Rust v0.10.4 (86c7dd5) <-> C++ v0.10.4`
- Binarios Rust usados desde `refs/mesh-hybrid-rs/target/release/` (sin rebuild ni modificar `refs/`): `d3d12.dll` SHA-256 `F63F7B6A5ED22B0B3F6AC0E2FD188BB04D9164923C3E26CD8C724B7905448036` (1 295 360 B), `mesh_warmer.exe` SHA-256 `52774ED2EC4A2AF9DEF60D465AF52E8B0B920F37A25741C620A1337D1D1629DA` (1 409 536 B).
- Warmers sobre mismo bundle/registry/rs/shaders (`--sdk-version 618 --sdk-path .\D3D12\`): C++ y Rust **5/5 PSOs, 0 fallos**, `d3d12_sdk_status=exports_enabled; SetSDKVersion=ok`, `D3D12Core 1.618.3.0`.
- `meta_index.bin`: **byte a byte idéntico**, 16 396 B, SHA-256 `23FED32FA9CA39BE634453CCBCC687CE5FC14D5C85D926D75B1D2992BCC4E922` (MHMI v1, ABI 11).
- `pso_cache.bin`: **byte a byte idéntico**, 5 104 B, SHA-256 `42F5A47498CF7BF26C226B5176FA87301A1B2E6DEACA8B1A9E7F20E4EF4492F8` (MHPC v2).
- `pipeline_lib.bin`: 1 820 B en ambos, MHPL v1 válido (magic/versión/header 64/ABI 11/entries 5/blob 1756/CRC header y blob OK, reserved=0); el blob serializado del driver difiere (C++ SHA `8A5CB9C5...CEB3D8` vs Rust `13F43831...736625`), no determinista por diseño.
- Cross-runs `bench_harness direct 30` (warmup 20, `MESH_HYBRID_CAPTURE=1`), `cpp_to_rs` (proxy Rust + caches C++) y `rs_to_cpp` (proxy C++ + caches Rust):
  - `meta_hits=1/1`, `pipeline_lib_hits=2`, `pipeline_lib_misses=0`, `dxil_parses=0`/`ConvertMeshShader=0`, `rejected=0`, `ignored=0`, `failed_files=0`, FAST=50/FALLBACK=0.
  - `pixel_hash=0xc8ac65937b9d7649` (51 044 px), `out.rgba` SHA-256 `B3496243F669A837BABC9CA0FDDBE1064E98BEF9DD7F1743478B38F521D9DAAA` idéntico en ambos y PASS contra referencia CPU (`big_pixels_gt2=0`).

### Integridad / higiene
- `git status -s refs/` vacío y `git diff -- refs/` vacío; refs HEAD `86c7dd5` intacto.
- `shared/` sin cambios; `ABI 11`, `MHMI v1`, `MHPL v1`, `MHPC v2`.
- Cero rutas locales de usuario en archivos modificados/nuevos, docs y `docs/benchmark_results.json`.
- `AGENTS.md`, `HANDOFF.md`, `opencode.jsonc`, `.opencode/`, `.agents/` ignorados; sin commit/push.

## Observaciones no bloqueantes
1. `pipeline_lib.bin` no es determinista byte a byte entre implementaciones (blob serializado del driver); ambos MHPL v1 válidos e interoperan en ambos sentidos.
2. En el benchmark ColdStart/ColdStartHeavy, `mh_cold` es el control sin cache por diseño (solo `cache/translated`); las cargas/hits de `pipeline_lib.bin`/`meta_index.bin`/`pso_cache.bin` se evidencian en `mh_prewarmed` y en `mesh_coldstart_debug_layer`.
3. Los warmers reportan `d3d12_debug_layer=false` cuando se ejecutan sin flag de debug; los harness de ColdStart/ColdStartHeavy sí ejecutan con Debug Layer activa y 0 errores/warnings.
4. `warmer_report.json` de Rust sigue sin exponer campos `meta_index_*`/`d3d12_*` (observación heredada).
5. La validación del fix del blob en GTX 1060 físico queda pendiente en el host remoto (no hay GTX 1060 local); la ruta cold con `pipeline_lib.bin`+`meta_index.bin`+`pso_cache.bin` + Debug Layer se validó localmente con 0 errores y hash esperado.
6. `ClCoreHooksInstalled` acepta un tipo desconocido (`ClGetTypeSafe == UINT_MAX`, sólo si falla `vt[8]`) como no gráfico; observación Baja de auditoría `verifier` v0.10.4, endurecimiento opcional para Hito 10 (sin cambios en el binario auditado).

## Bloque 5 — Benchmark de cierre y publicación (23/12/2026)
- **Benchmark 8 modos / 9 ejecuciones** (`MESH_HYBRID_CAPTURE=0` en repeticiones medidas, `2026-12-23T02:55:09Z`–`02:58:38Z`, crudos en `build/bench_v0104/`):
  - `Standard` (9×9): `mh_fast` **12.730 µs** / CPU 0.311 (MeshEmu VS 14.071 / 1.481; **−9.53 % GPU**, **4.76× CPU**), `Dynamic` 15.185; `mh_fallback` 19.068.
  - `Large` (27×30): `mh_fast` **46.757 µs** / CPU 0.307 (MeshEmu VS 70.813; **−33.97 % GPU**, **4.72× CPU**), `Dynamic` 58.916; `mh_fallback` **122.023 µs** (−10.98 % vs `meshemu_fallback` 137.081; recupera el rango de `v0.10.0`/`v0.10.2` frente a 203.409 µs de `v0.10.3`).
  - `MultiDispatch` (N=32): `mh_fast` **10.408 µs** / CPU 0.303; `Dynamic` 12.145; `mh_fast_nofusion` 13.266.
  - `Indirect` 9×9: `mh_fast` 15.170 vs `mh_fallback` 15.012 (`direct_reference_match=true`); `IndirectLarge` 27×30: **55.711 µs** (−55.44 % vs `mh_fallback` 125.033); CPU ~1.98–2.20 µs.
  - `AsMs` (9×9, 49.11 % cull): **13.133 µs** / CPU 3.617 (hash `0x02441de45ad058c5`, covered 25976/51044).
  - `ColdStart` 1/4/16 PSOs: `mh_prewarmed` **0.567 / 1.105 / 3.644 ms** (−36.60 % / −57.66 % / −61.40 % vs `meshemu_cold` 0.894 / 2.610 / 9.438; `rep1` fr?a 0.741 / 1.227 / 3.644 ms); `record_ms` ~56–59 ms vs ~18–19 ms `meshemu_cold`; `mh_cold` +29.43 % / +52.15 % / +45.24 % vs `meshemu_cold`.
  - Todas las configs **PASS** con hashes exactos (`max_channel_delta=1/255`, `big>2=0`), `capture=off` en reps medidas (`dispatch_events=0`).
- **Debug Layer (`-D3D12Debug`)** (`2026-12-23T02:59:32Z`–02:59:58Z): `ColdStart` 1 PSO `mh_prewarmed` 1.923 ms / `mh_cold` 5.180 ms (`pso_cache_hits=2`); `ColdStartHeavy` 16 PSOs `mh_prewarmed` 7.870 ms / `mh_cold` 73.663 ms (`pso_cache_hits=32`); `d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`.
- **Artefactos:** `docs/BENCHMARK.md` (sección `v0.10.4`), `docs/benchmark_results.json` (`schema=mesh-hybrid-benchmark-v0104-v1`, `sanitized=true`, 0 rutas locales/hostname, incluye `debug_layer`), `build/bench_v0104/` (no versionado).
- **Publicación:** commit en `fix/v0.10.4-vtable-and-coldstart-nvidia`, merge fast-forward a `master`, push a `origin/master`, tag anotado `v0.10.4` y GitHub Release 12 con `d3d12.dll` (1 562 112 B, SHA-256 `e4ceb232316623bacc25a4d145c1517cc6e252d76aaacb838846bf3a4106320e`) y `mesh_warmer.exe` (1 197 568 B, SHA-256 `4be701c92e204e5b3e5b563e4391a92fd0d54a9af33a2c2bfeed35da1888ecb8`) adjuntos. La validación en GTX 1060 f?sico sigue pendiente en host remoto.


---

📡 daily picks: [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
