# Hotfix `v0.10.6` — Issue #1: aislamiento/restauración de Root Signature (Compute/Graphics) + `ctest` Windows 10 inbox (Issue #2)

- **Rama:** `fix/v0.10.6-root-sig-isolation-and-win10-ctest` → `master` (base `b2a0cee`, `v0.10.5`); **publicado `v0.10.6` (Release 14, 23/12/2026)**.
- **Paridad de referencia:** `refs/mesh-hybrid-rs` `v0.10.7` (commit `2acae24`), contrato `refs/mesh-hybrid-rs/docs/HOTFIX_V0107_CONTRACT.md` portado 1:1 a C++ (Bloques 1–3).
- **Compatibilidad binaria:** intacta (`ABI 11`, `MHMI v1`, `MHPL v1`, `pso_cache.bin` `MHPC v2`). `shared/`, `src/dxil/`, `src/warmer/`, `tools/` y `tests/python/` sin cambios. `refs/` intacto (`git status -s refs/` vacío, HEAD `2acae24` sin modificar; no se ejecutó `cargo`).
- **Auditoría final `verifier`:** **APTO CON OBSERVACIONES** (0 bloqueantes / 0 altos / 0 medios). Evidencia en `build/verify_v0106/` (`audit_report.md`, logs, `interop/`). **Publicado en GitHub (Release 14)** con `d3d12.dll` y `mesh_warmer.exe` adjuntos; benchmark 8 modos en `docs/BENCHMARK.md` y `docs/benchmark_results.json`.
- **Binarios Release x64 (`build/bin/Release/`):**

| Fichero | Tamaño (B) | SHA-256 | Exports |
| --- | ---: | --- | --- |
| `d3d12.dll` | 1 607 680 | `57824F46F32AE69B01FB4F71326AC6266161C6F01E4A2A3DC990A202E38B1FFD` | **70 exactos** (69 con nombre + `@99 [NONAME]`), 0 imports de `d3d12.dll`/`dxcompiler.dll` |
| `mesh_warmer.exe` | 1 203 712 | `FBDE066FDD781C003F24E473EE2D6E33FD1D715E04C6436E060C40C3427F132C` | `D3D12SDKVersion`, `D3D12SDKPath`; 0 imports prohibidos |
| `mesh_registry_tests.exe` | 2 354 688 | `51EA7C4B3490199587AF7EE4DC138BB47D1E138AF3BF32761AB08DF483BBE068` | `D3D12SDKVersion`, `D3D12SDKPath`; 0 imports prohibidos |
| `bench_harness.exe` | 61 440 | `B94C8331241984F4172D9E4A2BE9DB51C7065518514EFD579212F9FB846110FC` | — |

## Bloque 1 — Port 1:1 de `HOTFIX_V0107_CONTRACT.md` (aislamiento/restauración de Root Signatures Compute + Graphics)

- **Slots verificados contra `d3d12.h`** (`tests/cpp/test_v0106_roots.cpp` con `static_assert`/`offsetof`): `DrawInstanced=12`, `DrawIndexedInstanced=13`, `Dispatch=14`, `IASetPrimitiveTopology=20`, `SetPipelineState=25`, `SetDescriptorHeaps=28`, `SetComputeRootSignature=29`, `SetGraphicsRootSignature=30`, `SetComputeRootDescriptorTable=31` .. `SetGraphicsRootUnorderedAccessView=42`, `IASetIndexBuffer=43`, `IASetVertexBuffers=44`, `ExecuteIndirect=59`; `ID3D12GraphicsCommandList6Vtbl::DispatchMesh=79` (80 slots).
- **`src/proxy/track.{h,cpp}`:** `ClState` añade `compute_state_dirty` / `graphics_state_dirty`, limpiados en `emuDirtyReset()` (usado por `fullReset`/`emuUploadReset`/`OnCmdClose`). `SetEmuActive(s,true)` marca ambos flags (red de seguridad). `OnCmdSetRootSignature` limpia solo su etapa, resetea caches emuBound y baja `emuActive` si ambos flags quedan `false`; emite traza `host_cs_rs`/`host_gfx_rs` (paridad Rust `track.rs`).
- **`src/proxy/emu.{h,cpp}`:**
  - `RestoreHostComputeStateIfDirty`, `RestoreHostGraphicsStateIfDirty`, `PrepareNewComputeRootSignature`, `PrepareNewGraphicsRootSignature` con el orden/semántica Rust: PSO host (si no emulado), `host_cs_rs`/`host_gfx_rs` + bindings, IB/topología en graphics; sin RS host se desvincula con `Set*RootSignature(nullptr)`; si faltan ops obligatorios se conserva el flag dirty; limpieza de `emuBound*` y `emuActive` solo cuando ambos flags quedan `false` y `pendingDispatches` vacío.
  - Marcado dirty + trazas `emu_cs_rs`, `emu_gfx_rs` y `compactor_rs` en todas las rutas de emulación: `FlushPendingDispatchesLocked` (Barrier Fusion), `HandleDispatchMesh` Tier-0, `TopologyCache` HIT (solo graphics dirty) y MISS/compactor 3 pasadas, FAST/FALLBACK genérico y `HandleExecuteIndirectMesh` (incluido `count_prep_rs` con dirty compute).
  - `BindRootArgsImpl` emite `bind_root_arg` opt-in.
  - **Traza opt-in `MESH_HYBRID_TRACE_ROOTS=1`** (acepta `1`/`true`, trim/case-insensitive; coste cero apagada con atomic cacheado): escribe `{"type":"roots_trace","event":"...","detail":"..."}` a `<logDir>\capture.jsonl` incluso con `MESH_HYBRID_CAPTURE=0`, serializada con `mh::CaptureFileMutex()` + `CreateFileW(FILE_APPEND_DATA)`. Eventos: `host_cs_rs`, `host_gfx_rs`, `host_root_param`, `restore_compute`, `restore_graphics`, `prepare_new_cs_rs`, `prepare_new_gfx_rs`, `emu_cs_rs`, `emu_gfx_rs`, `compactor_rs`, `bind_root_arg`. `pso_emu` formateado como `true`/`false` (paridad `bool` Rust) y `graphics`/`gfx_dirty`/`cmp_dirty`/`has_ib` como `0`/`1` (`u8::from`).
- **`src/proxy/proxy.cpp` (hooks, restore antes de tracking y forward):** `Close` (ambas etapas), `SetDescriptorHeaps` (ambas), `SetPipelineState` no-emulado (ambas; los stand-ins `is_emu` no se reenvían), `IASetPrimitiveTopology`/`IASetIndexBuffer`/`IASetVertexBuffers` (graphics), `Set{Compute,Graphics}RootSignature` (`MaybeFlushPending` + traza + `PrepareNew*` + `OnCmdSetRootSignature` + forward), los 12 setters `Set{Compute,Graphics}Root*` (`MaybeFlushPending` + traza `host_root_param` + restore de su etapa + tracking + forward), `DrawInstanced`/`DrawIndexedInstanced`/`Dispatch`/`ExecuteIndirect` (`MaybeFlushPending` + `FlushEmuStateIfActive`). `FlushEmuStateIfActive` limpia flags/caches vía `emuDirtyReset()`. Camino caliente Tier-0 sin overhead añadido (restauración solo al salir a llamada host). Sin cambios de formato binario.
- **Tests unitarios:** `tests/cpp/test_v0106_roots.cpp` (slots, transiciones de flags/reset, orden/no-op/unbind/ops incompletos de restore/prepare, hooks de los 12 setters/RS/heaps/Close/IA/draw/dispatch/indirect y formato de trazas `roots_trace`).

## Bloque 2 — `mesh_hooks_gpu` en Windows 10 21H2 inbox (Issue #2)

- **Causa raíz del fallo residual:** Windows 10 21H2 (`19044`) inbox carga `System32\D3D12Core.dll` aunque no exponga `ID3D12GraphicsCommandList7`; la condición previa `GetModuleHandleW(L"D3D12Core.dll")==nullptr` daba falso positivo y ejecutaba `Check(false, "GPU: QI ID3D12GraphicsCommandList7")`.
- **`tests/cpp/test_v0103_hooks.cpp`:** si `QI(ID3D12GraphicsCommandList7)` falla se registra la línea informativa exacta `SKIP: ID3D12GraphicsCommandList7 unavailable on inbox D3D12`, se marca `skippedList7` y se continúa validando `CreateCommandList1`, `QI List6`, `Reset()`, hooks activos tras `Reset()` y `Close()==S_OK`/hooks tras `Close()`. Si `List7` está disponible (Agility local o Windows 11) se ejecutan también `ClBarrierSlotHooked` y el resto de comprobaciones completas. El test pasa en ambos entornos (Agility `1.618.3` local e inbox puro sin carpeta `D3D12\` junto al binario).
- **`CMakeLists.txt`/`tests/cpp/test_registry_loader.cpp`:** `mesh_registry_tests.exe` mantiene los exports `D3D12SDKVersion`/`D3D12SDKPath` activados condicionalmente si existe `<exeDir>\D3D12\D3D12Core.dll` (neutralizados `0`/`""` si no); no se exige copia automática de Agility para el test.

## Bloque 3 — Test GPU real intercalado Compute + Mesh con Debug Layer `0/0`

- **Nuevo `tests/cpp/test_v0106_gpu_root_sig_isolation.cpp`** (port de `gpu_block3_common`/`gpu_block3_root_sig_isolation*_debug_layer.rs`):
  - `--gpu-block3-root-sig-auto` (`MESH_HYBRID_TOPO_CACHE=auto`): escenario `SmallCompactor` (RS host de 8 parámetros `0..7` mezclando Descriptor Tables/CBVs/32-bit constants con visibilidad ALL/PIXEL/VERTEX; MS con `SetMeshOutputCounts(64,126)` != `max_prims=128` → `need_compact=true` y compactor de 3 pasadas `compactor_rs`) y `BigTrimmed` (RS host de 61 DWORDs; variantes recortadas `computeParamMap={0,-1,-1,-1,-1,1,-1,2}`, `emuOffCompute=6`, `gfxParamMap[4/5/7]=3/4/5`).
  - `--gpu-block3-root-sig-topo-off` (`MESH_HYBRID_TOPO_CACHE=off`): escenario `BigTrimmed` por la ruta FAST genérica con variantes recortadas.
  - Flujo por escenario: `SetDescriptorHeaps` → `host_cs_rs` (`SetComputeRootSignature` + bind `0..7` + PSO + `Dispatch`) → `host_gfx_rs` (bind `0..7` + IB/topología + PSO mesh) → `HandleDispatchMesh(1,1,1)` (emulación + compactación) → sin re-llamar `Set*RootSignature`: `RestoreHostComputeStateIfDirty` + bind `SetComputeRoot*(4,5,7)` + `Dispatch`; `RestoreHostGraphicsStateIfDirty` + bind `SetGraphicsRoot*(4,5,7)` + `DrawInstanced(3,1)` + `ExecuteIndirect(DRAW)` → `Close()==S_OK` → submit/fence/readback (píxel `r>0 && g>0`) → `ID3D12InfoQueue` **0 errores / 0 warnings**.
  - Assertions de trazas: `emu_cs_rs`/`emu_gfx_rs`/`restore_compute`/`restore_graphics` presentes; `compactor_rs` solo en `SmallCompactor`; binds emu/compactor antes de restore; `restore_compute < restore_graphics`; detalles de restore con `host_cs_rs`/`host_gfx_rs`; `host_root_param` con índices exactamente `[4,5,7]` por etapa tras su restore; sin binds emu tras restore; `topo_cache=miss`/`variant=FAST`, `compact=true` y ausencia de `driver_pso_failure`.
  - SKIP limpio exit 0 si no hay D3D12/Debug Layer/InfoQueue/DXC/dispositivo.
- **`CMakeLists.txt` / `tests/cpp/test_registry_loader.cpp`:** nuevos `ctest` `mesh_block3_root_sig_isolation_auto` y `mesh_block3_root_sig_isolation_topo_off`.

## Bloque 4 — Verificación previa a la sesión auditora (`build/verify_v0106/`)

- **Build:** `cmake --build build --config Release --clean-first` → **0 errores, 0 warnings** (exit 0).
- **CTest:** `ctest --test-dir build -C Release --output-on-failure` → **9/9 PASS (100 %)**: `mesh_registry_tests`, `mesh_hooks_gpu`, `mesh_swapchain_gpu`, `mesh_execute_indirect_gpu`, `mesh_topo_debug_layer`, `mesh_block3_root_sig_isolation_auto` (`infoqueue_errors=0 warnings=0`, sin SKIP), `mesh_block3_root_sig_isolation_topo_off` (`infoqueue_errors=0 warnings=0`, sin SKIP), `mesh_warmer_debug_smoke`, `mesh_coldstart_debug_layer` (`hash=0xc8ac65937b9d7649`, `errors=0`, `warnings=0`, `cpu_ref_pass=1`).
- **`mesh_hooks_gpu` doble entorno:** Agility local → `test_hotfix_v0103_gpu_hooks: OK` (List7 hookeado); inbox Win10 19044 sin carpeta `D3D12\` → `GPU: SKIP: ID3D12GraphicsCommandList7 unavailable on inbox D3D12` + `test_hotfix_v0103_gpu_hooks: OK (List7 SKIP inbox)`, exit 0.
- **Python:** `python -m unittest discover -s tests/python` → **92/92 OK**; `python tools/registry_schema.py --selftest` → **OK**.
- **`dumpbin`:** `d3d12.dll` **0 imports** de `d3d12.dll`/`dxcompiler.dll` y **70 exports exactos** (69 con nombre + `@99 [NONAME]`); `mesh_warmer.exe` exports `D3D12SDKVersion`/`D3D12SDKPath` y 0 imports prohibidos; `mesh_registry_tests.exe` exports Agility presentes.
- **Samples oficiales (`scripts/validate_samples.ps1 -Config Release`):** **4/4 OK**, `skipped=0`, `failed_files=0`, `logs/failed/` vacío: `MeshletRender` FAST=1017, `MeshletInstancing` FAST=233, `MeshletCull` FALLBACK=9, `DynamicLOD` FALLBACK=8; `skipped_dispatches=0` en los 4.
- **Interop `Rust v0.10.7 ↔ C++ v0.10.6` (`build/verify_v0106/interop/`):**
  - Binarios Rust de solo lectura: `d3d12.dll` 1 340 928 B SHA-256 `414195C2…2468F` y `mesh_warmer.exe` 1 414 144 B SHA-256 `861ED864…B88DD` (match con contrato `v0.10.7`).
  - Warmers (mismo `mesh_registry.bin` 296 B, mismo `layout_hash`, Agility `1.618.3`): ambos **5/5 PSOs, 0 fallos**, `commit=ok`.
  - Caches: `meta_index.bin` 16 396 B `23FED32F…C4E922` y `pso_cache.bin` 5 104 B `AC79D9EF…DFA0D` **byte a byte idénticos**; `pipeline_lib.bin` 1 820 B con `MHPL v1` válido en ambos (blob del driver no determinista: `CDCA8514…` vs `892548E5…`).
  - `cpp_to_rs` y `rs_to_cpp` (30 frames + 20 warmup, `HARNESS_MS_GAME=1`): `meta_hits=1/1`, `pipeline_lib_hits=2`, `dxil_parses=0` (`ConvertMeshShader=0`), `rejected=0`, `ignored=0`, `failed_files=0`, `parse_errors=0`, `FAST=50/FALLBACK=0`, cobertura 51044/65536, `pixel_hash=0xc8ac65937b9d7649`, `out.rgba` SHA-256 `B3496243…21D9DAAA` idéntico entre ambos y contra `gen.rgba`.
  - CPU compare: `big_pixels_gt2=0`, cobertura 51044/51044, `max_channel_delta=1`, `pass=true` para `gen.rgba`, `cpp_to_rs/out.rgba` y `rs_to_cpp/out.rgba`.
- **Alcance/integridad:** código y tests en `CMakeLists.txt`, `src/proxy/*` y `tests/cpp/*`; `shared/`, `src/dxil/`, `src/warmer/`, `tools/`, `tests/python/` sin cambios; documentación/benchmark actualizados (`PROGRESS.md`, `README.md`, `docs/BENCHMARK.md`, `docs/benchmark_results.json`, `docs/HOTFIX_V0106_CONTRACT.md`); `refs/` limpio; 0 rutas locales de usuario en fuentes/tests/docs.

## Observaciones no bloqueantes (`verifier`)

1. `pipeline_lib.bin` no es determinista byte a byte entre implementaciones (blob del driver; `MHPL v1` válido en ambos).
2. `d3d12.dll` crece a 1 607 680 B (+12 288 B vs `v0.10.5`), esperado por hooks/restore/traza nuevos.
3. `mesh_warmer.exe`/`bench_harness.exe` cambian de SHA respecto a `v0.10.5` con el mismo tamaño (fuentes sin cambios; metadatos de enlace del rebuild limpio).
4. `MeshletCull`/`DynamicLOD` mantienen `warn_or_error_logs=8` (línea base `v0.10.5`), con `status=OK` y `failed_files=0`.
5. Los 2 tests nuevos (`test_v0106_roots.cpp`, `test_v0106_gpu_root_sig_isolation.cpp`) quedan sin `git add` (coherente con no commitear en esta sesión).

## Pendiente tras la sesión

- Commit/push de la rama, tag anotado `v0.10.6` y GitHub Release con `d3d12.dll` y `mesh_warmer.exe`; verificar assets con `gh release view v0.10.6 --json assets`.
- Validación física en GTX 1060 de los Run 1..4 del Issue #1 con la nueva DLL.
- Benchmark de cierre `v0.10.6` en `docs/BENCHMARK.md`/`docs/benchmark_results.json` (ver §5): el camino caliente `Tier-0 Indexed` no añade trabajo salvo la salida a llamadas host que mutan estado y queda prácticamente plano vs `v0.10.5`.
- Backlog Hito 10 sin cambios (multi-cola real, `gfx_state.bin` en `build_and_warm.ps1`, `FAST/R16` sobre `AS+MS`, validación en juego real).

## Bloque 5 — Benchmark de cierre y publicación (23/12/2026)
- **Benchmark 8 modos / 9 ejecuciones** (`MESH_HYBRID_CAPTURE=0` en repeticiones medidas, `2026-12-23T21:48:26Z`–`21:52:02Z`, crudos en `build/bench_v0106/`):
  - `Standard` (9×9): `mh_fast` **13.573 µs** / CPU 0.343 (MeshEmu VS 14.132 / 1.403; **−3.96 % GPU**, **4.10× CPU**), `Dynamic` 14.486; `mh_fallback` 18.886.
  - `Large` (27×30): `mh_fast` **47.170 µs** / CPU 0.348 (MeshEmu VS 73.984; **−36.24 % GPU**, **4.06× CPU**), `Dynamic` 68.346; `mh_fallback` 233.705 (+45.82 % vs `meshemu_fallback` 160.269; alta variabilidad iGPU ya observada en esa ruta: 122.023 µs en `v0.10.4`, 150.033 µs en `v0.10.5`).
  - `MultiDispatch` (N=32): `mh_fast` **10.408 µs** / CPU 0.353 (idéntico a `v0.10.5`); `Dynamic` 11.976; `mh_fast_nofusion` 13.845.
  - `Indirect` 9×9: `mh_fast` **15.004 µs** (−0.68 % vs `mh_fallback` 15.107; `direct_reference_match=true`); `IndirectLarge` 27×30: **55.952 µs** (−62.58 % vs `mh_fallback` 149.530); CPU ~2.68–2.71 µs.
  - `AsMs` (9×9, 49.11 % cull): **12.797 µs** / CPU 3.846 (hash `0x02441de45ad058c5`, covered 25976/51044).
  - `ColdStart` 1/4/16 PSOs: `mh_prewarmed` **0.539 / 1.194 / 3.795 ms** (−40.94 % / −56.24 % / −60.18 % vs `meshemu_cold` 0.913 / 2.728 / 9.532; `rep1` fría 0.649 / 1.351 / 3.795 ms); `record_ms` ~59–62 ms vs ~21–26 ms `meshemu_cold`.
  - Frente a `v0.10.5` el camino caliente queda prácticamente plano (variación iGPU): `Standard` 13.172→13.573 (+3.04 %), `Large` 47.298→47.170 (−0.27 %), `MultiDispatch` 10.473→10.408 (−0.62 %), `IndirectLarge` 56.744→55.952 (−1.40 %). Todas las configs **PASS** con hashes exactos (`max_channel_delta=1/255`, `big>2=0`), `capture=off` en reps medidas (`dispatch_events=0`).
- **Debug Layer (`-D3D12Debug`)** (`2026-12-23T21:52:30Z`–21:52:54Z): `ColdStart` 1 PSO `mh_prewarmed` 2.005 ms / `mh_cold` 5.627 ms (`pso_cache_hits=2`); `ColdStartHeavy` 16 PSOs `mh_prewarmed` 8.051 ms / `mh_cold` 76.818 ms (`pso_cache_hits=32`); `d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`.
- **Artefactos:** `docs/BENCHMARK.md` (sección `v0.10.6`), `docs/benchmark_results.json` (`schema=mesh-hybrid-benchmark-v0106-v1`, `sanitized=true`, 0 rutas locales/hostname, incluye `debug_layer`), `build/bench_v0106/` (no versionado).
- **Publicación:** commit en `fix/v0.10.6-root-sig-isolation-and-win10-ctest`, merge fast-forward a `master`, push a `origin/master`, tag anotado `v0.10.6` y GitHub Release 14 con `d3d12.dll` (1 607 680 B, SHA-256 `57824f46f32ae69b01fb4f71326ac6266161c6f01e4a2a3dc990a202e38b1ffd`) y `mesh_warmer.exe` (1 203 712 B, SHA-256 `fbde066fdd781c003f24e473ee2d6e33fd1d715e04c6436e060c40c3427f132c`) adjuntos.


---

📡 free trading signals — daily picks → [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
