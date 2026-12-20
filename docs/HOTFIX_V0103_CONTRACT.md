# Hotfix `v0.10.3` — Cierre de vías de escape de vtables, Enhanced Barriers y correcciones NVIDIA GTX 1060 (Issue #2)

- **Rama:** `fix/v0.10.3-compat-and-nvidia-warmer` (base `master` `b5c9725`, `v0.10.2`).
- **Paridad de referencia:** `refs/mesh-hybrid-rs` `v0.10.3` (`c3687d4`).
- **Compatibilidad binaria:** intacta (`ABI 11`, `meta_index.bin` `MHMI v1`, `pipeline_lib.bin` `MHPL v1`, `pso_cache.bin` `MHPC v2`). `shared/` sin cambios.
- **Estado:** cerrado, benchmarkeado (8 modos / 9 ejecuciones) y publicado en `master` como `v0.10.3`.

## Bloque 1 — Cierre completo de vías de escape de vtables CL/Device (`src/proxy/`)
- `kMaxVtables` elevado a `128` (`static_assert`), contador atómico de overflow y warning único; API de test acotada con `MESH_HYBRID_TEST_HOOK_API`.
- Hooks `IUnknown::QueryInterface` (slot 0) en command lists y devices con guards `thread_local` de reentrancia (`ClQiGuarded` / `DevQiGuarded`).
- Filtros de QI: `RiidIsDeviceQi` acepta solo `ID3D12Device` y `Device1..17`; `RiidIsHookableClQi` excluye `IUnknown`, `ID3D12Object`, `ID3D12DeviceChild` e `ID3D12CommandList`.
- `HookCommandList` con paridad Rust: parcheo directo + QI validado de `GraphicsCommandList`, `List4`, `List6`, `List7`; `BeginRenderPass`/`EndRenderPass` con List4+, `DispatchMesh` con List6+, `Barrier` con List7+; `Release()` de referencias temporales; `HookGraphicsClPtr` evita tocar slots gráficos en objetos/vtables no validados.
- Re-hook tras `Reset()` y `Close()` exitosos; red de seguridad `EnsureCommandListHooked` en `ExecuteCommandLists`; `HookDevice` cubre `Device1/2/4/8/9` y `Device10..17` por QI; `HookDevice`/`HookFactory`/`HookSdkConfig` parchean el puntero directo cuando comparte vtable validada.
- Eliminado el filtro restrictivo por `type`/`riid` en `CreateCommandList` y `CreateCommandList1` (todo CL devuelto se ofrece a `HookCommandList`).

## Bloque 2 — Enhanced Barriers (`List7::Barrier`, slot 80) y `MESH_HYBRID_TRACE_CL=1`
- `static_assert`/`offsetof`/`sizeof` verificados contra SDK `10.0.26100.0`: `D3D12_GLOBAL_BARRIER` 16 B (`AccessAfter` +12), `D3D12_BUFFER_BARRIER` 40 B (`pResource` +16, `Offset` +24, `Size` +32), `D3D12_TEXTURE_BARRIER` 64 B (`pResource` +24, `Subresources` +32, `Flags` +56), `D3D12_BARRIER_GROUP` 16 B (punteros +8), `ID3D12GraphicsCommandList7Vtbl::Barrier` slot 80.
- `Hk_ClBarrier`: `MaybeFlushPending` + `FlushEmuStateIfActive` antes de reenviar al original; `ScanBarrierGroups` invalida todo (`NotifyResourceMutated(0)`) ante `D3D12_BARRIER_TYPE_GLOBAL` con `AccessAfter` de escritura/UAV y notifica cada recurso en `D3D12_BARRIER_TYPE_BUFFER`; `TEXTURE` no toca la caché.
- `MESH_HYBRID_TRACE_CL=1` (opt-in, coste cero apagado; estado atómico y lectura única de entorno): escribe líneas compactas `{"type":"cl_trace",...}` en `<LogDir>\capture.jsonl` con append seguro (independiente de `MESH_HYBRID_CAPTURE`). Eventos: `create_command_list`, `create_command_list1`, `reset_vtable_change`, `close_vtable_change`; campos `cl`, `vtable_before`, `vtable_after`, `type`, `has_list6`, `has_list7`, `hooked`.
- Tests nuevos: `tests/cpp/test_v0103_contract.cpp`, `tests/cpp/test_v0103_hooks.cpp` (invalidación `TopologyCache`, toggle de traza, re-hook, QI, overflow) y `tests/cpp/test_v0103_gpu_hooks` (GPU real: `CreateCommandList1 -> QI List6/List7 -> Reset -> hooks -> Close() == S_OK`; ctest `mesh_hooks_gpu`).

## Bloque 3 — Issue #2 parte 1: `0x80070057` del warmer en NVIDIA GTX 1060
### Causa raíz confirmada
- `mesh_warmer.exe` no exportaba `D3D12SDKVersion` / `D3D12SDKPath`; solo llamaba a `ID3D12SDKConfiguration::SetSDKVersion`, cuyo resultado se ignoraba (`(void)`).
- `SetSDKVersion` solo funciona en **Windows Developer Mode**. En el host afectado (GTX 1060, Windows 11 `10.0.22000.0`, driver `581.80`, Agility `1.618.3`) con Developer Mode desactivado fallaba silenciosamente y el proceso caía al runtime inbox (`System32\D3D12Core.dll`), que rechaza los shaders convertidos SM 6.6 con `E_INVALIDARG` (`0x80070057`) en todas las etapas (`cs_fast`, `cs_fallback`, `vs_fast`, `vs_fallback`, `vs_tier0`).
- `d3d12.dll`/el sample sí funcionan porque el EXE del juego exporta los símbolos Agility y el loader recibe `<exe>\D3D12\D3D12Core.dll` sin depender de Developer Mode.

### Corrección en `src/warmer/`
- El EXE `mesh_warmer.exe` exporta realmente `D3D12SDKVersion` y `D3D12SDKPath` (`__declspec(dllexport)`), patrón de `scripts/bench_harness.cpp`.
- `ConfigureAgilitySdkExports` + `GetAgilitySdkStatus`: con `--sdk-version`/`--sdk-path` explícitos y `D3D12\D3D12Core.dll` presente, activa los exports; sin petición explícita o sin core, neutraliza a `D3D12SDKVersion=0` / `D3D12SDKPath=""` para degradar al runtime inbox sin romper `--emit-sample-rs` ni ejecuciones sin SDK.
- `RunStagedChild` conserva los exports al copiar/renombrar el EXE y copia el árbol `D3D12\` junto al hijo (`D3D12Core.dll`; `D3D12SDKLayers.dll` cuando se use Debug Layer).
- `SetSDKVersion` se mantiene solo como override/diagnóstico, comprobando `HRESULT` y reportando estado (`exports_enabled`, error, `core_missing`).
- Diagnóstico de runtime: `QueryLoadedD3D12Core` registra ruta y versión reales (`d3d12_core_path`, `d3d12_core_version`).

### Debug Layer y diagnóstico (`--d3d12-debug` / `MESH_HYBRID_WARMER_DEBUG=1`)
- Activa `D3D12GetDebugInterface` + `ID3D12Debug::EnableDebugLayer` antes de crear el device y `ID3D12InfoQueue` tras crearlo; degradación limpia con aviso si no está disponible.
- En fallo de PSO (`CreatePipelineState`/`CreateComputePipelineState`) vuelca mensajes de validación (severidad, ID, descripción) con prefijo `mesh_warmer[d3d12-debug]`, los guarda en el reporte (`d3d12_debug_messages`) y contabiliza `d3d12_infoqueue_errors/warnings/messages`.
- Nuevo modo smoke `--d3d12-debug-smoke` (usado por ctest `mesh_warmer_debug_smoke`): crea device + root signature mínima + PSO compute trivial bajo Debug Layer y verifica `d3d12_infoqueue_errors=0`.

### Portabilidad 1:1 a `mesh-hybrid-rs`
1. Exportar desde el binario `mesh_warmer` los símbolos de datos `D3D12SDKVersion` y `D3D12SDKPath` (en Rust MSVC: símbolos exportados/estáticos con `#[no_mangle]` + linker `/EXPORT:` o equivalente que queden en el PE), sin depender de `SetSDKVersion`.
2. Misma política dinámica: si se pide Agility y existe `D3D12\D3D12Core.dll`, exportar versión/ruta solicitadas; si no se pide o falta el core, neutralizar (`version=0`, `path=""`) para usar runtime inbox sin romper `--emit-sample-rs` ni ejecuciones sin SDK.
3. Mantener `SetSDKVersion` solo como override/diagnóstico comprobando HRESULT y reportando estado.
4. En el hijo staged, copiar el EXE (conserva exports) y el árbol `D3D12\` completo, incluyendo `D3D12SDKLayers.dll` para `--d3d12-debug`.
5. `D3D12GetDebugInterface`/`EnableDebugLayer` antes del device + `ID3D12InfoQueue` con volcado de mensajes al fallar PSO; degradación limpia si falta `D3D12SDKLayers.dll`.
6. Exponer los mismos campos `d3d12_*` en el reporte y el modo `--d3d12-debug-smoke` para test ctest con 0 errores InfoQueue.

## Bloque 4 — Issue #2 parte 2: benchmark agnóstico de GPU y revisión `Large mh_fallback`
- `scripts/run_benchmark.ps1` ya no contiene hashes GPU hardcodeados (`0xc8ac65937b9d7649` / `0x46d12c32f7bd7fad` eliminados).
- En `Indirect` / `IndirectLarge`:
  - cada repetición se compara contra la referencia CPU determinista (`bench_reference.py --compare`: `big_pixels_gt2 == 0` y coverage igual), también cuando la referencia seleccionada sea WARP;
  - el `pixel_hash` de cada repetición debe ser exactamente igual a `$directReferenceHash`, obtenido de los warmups directos de la misma sesión/GPU (`mh_fallback` y `mh_fast`, mismo grid; falla si no coinciden);
  - `results.json` añade campos aditivos `reference.direct_reference_hash`, `reference.direct_reference_source` y `configs.*.pixel_match.direct_reference_hash/direct_reference_match`.
- Revisión `Large mh_fallback` (`177.07 µs` en `v0.10.2` vs `132.55 µs` en `v0.10.0`): no se reproduce en la pasada local actual (**152.94 µs**, 5 reps 151.87–154.46; pasada reducida 158.81 µs). El diff `v0.10.0 -> v0.10.2` no cambia el conversor/shaders FALLBACK y en el RS del benchmark no se activa `offIsCbv` (full root constants), por lo que la nota apunta a variabilidad de medición/estado de GPU y no a una regresión determinista corregible en `emu.cpp`. Queda recomendado repetir la comparativa en la sesión auditora de benchmarks.

## Verificación final (`verifier`, evidencia en `build/verify_v0103/`)
- Dictamen: **APTO** (0 bloqueantes; 3 observaciones no bloqueantes heredadas/conocidas).
- Build limpio Release x64 `/W4`: **0 errores, 0 warnings**.
- `ctest --test-dir build -C Release --output-on-failure`: **3/3 PASS** (`mesh_registry_tests` 15 suites OK, `mesh_hooks_gpu` OK, `mesh_warmer_debug_smoke` OK con `d3d12_infoqueue_errors=0` y `psos_compiled=1`).
- Python: `unittest` **92/92 OK**; `tools/registry_schema.py --selftest` OK.
- `d3d12.dll`: **1 705 984 B**, SHA-256 `697DEDE40B6625751A822F3132045DD472320C8BF8C53AF136B77D987E4D5F80`, **70 exports exactos** (69 nombres + ordinal 99 `NONAME`), **0 imports** de `d3d12.dll`/`dxcompiler.dll`/`dxil.dll`/`D3D12Core.dll`.
- `mesh_warmer.exe`: **1 197 568 B**, SHA-256 `BE0CFBF6E53EAE5C2E716DBAFFC1F2715F8A28F03D3912AA2CACBE2E4AD42663`, exports `D3D12SDKVersion` y `D3D12SDKPath`, **0 imports** prohibidos.
- `scripts/validate_samples.ps1 -Config Release`: **4/4 OK**, `skipped=0`, `failed_files=0`, `logs/failed/` vacío. `MeshletRender` FAST=1386 (topo 1383/3), `MeshletInstancing` FAST=462 (topo 461/1), `MeshletCull` FALLBACK=9, `DynamicLOD` FALLBACK=8.
- `scripts/build_and_warm.ps1 -Config Release`: OK (5/5 PSOs, 0 fallos, `pso_cache.bin` 2 entradas; `D3D12MeshletRender` 22/22 emulados).
- `scripts/run_benchmark.ps1 -Mode Indirect -SkipBuild`: OK/PASS; referencia CPU `0x878a633aa52341e1`, hash directo de sesión `0xc8ac65937b9d7649`, `mh_fallback` 14.37 µs y `mh_fast` 14.61 µs, ambos `PASS(d=3908,max=1)`.
- **Interop `Rust v0.10.3 (c3687d4) <-> C++ v0.10.3`:**
  - Warmers C++ y Rust: 5/5 PSOs, 0 fallos; `meta_index.bin` (16 396 B, SHA-256 `23FED32FA9CA39BE634453CCBCC687CE5FC14D5C85D926D75B1D2992BCC4E922`) y `pso_cache.bin` (5 104 B, SHA-256 `42F5A47498CF7BF26C226B5176FA87301A1B2E6DEACA8B1A9E7F20E4EF4492F8`) **byte a byte idénticos**; `pipeline_lib.bin` MHPL v1 válido en ambos (blob del driver no determinista).
  - `cpp_to_rs` (proxy Rust con artefactos C++) y `rs_to_cpp` (proxy C++ con artefactos Rust): `meta_hits=1/1`, `pipeline_lib_hits=2`, `dxil_parses=0`, `rejected=0`, `ignored=0`, `failed_files=0`, FAST=50/FALLBACK=0, `pixel_hash=0xc8ac65937b9d7649` (51 044 px).
  - `gen.rgba`, `cpp_to_rs/out.rgba` y `rs_to_cpp/out.rgba`: SHA-256 `B3496243F669A837BABC9CA0FDDBE1064E98BEF9DD7F1743478B38F521D9DAAA` idéntico; `bench_reference.py --compare` PASS contra CPU (big>2 = 0).
- Integridad: `git status -s refs/` vacío; `shared/` sin cambios (ABI 11, MHMI v1, MHPL v1, MHPC v2); 0 rutas locales en `docs/benchmark_results.json`, `src/`, `tools/`, `shared/`, `tests/`.

## Observaciones no bloqueantes
1. `pipeline_lib.bin` no es determinista byte a byte entre implementaciones por el blob serializado del driver (MHPL v1 válido en ambos).
2. El warmer neutraliza los exports Agility si no se pasan `--sdk-version`/`--sdk-path` explícitos y no hay `D3D12\D3D12Core.dll` (fallback inbox verificado; scripts e interop pasan `--sdk-version 618 --sdk-path .\D3D12\`).
3. `warmer_report.json` de Rust no expone aún campos `meta_index_*`/`d3d12_*` (observación heredada).


---

[📡 free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
