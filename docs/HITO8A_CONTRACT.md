# Hito 8A — Contrato Técnico (`v0.9.0-alpha.0`)

Rama: `hito-8` (base `v0.8.0`, `64215fb`). ABI del registro binario **sin cambios** (`kConvertAbiCurrent = 11`, `shared/mesh_registry.h` sincronizado byte a byte con `tools/registry_schema.py`).

## 1. Bloque 1 — Arranque `Zero-Parse O(1)` (`meta_index.bin`) + `EmuStandInPso`
- **Contrato binario `MHMI v1` (`shared/meta_index.h`):**
  - Cabecera empaquetada `64 B` (`MHMI` v1, CRC-32 IEEE, `adapter_luid`, `driver_version`, `convert_abi`), tabla de entradas `192 B` alineada byte a byte con la especificación Rust `v0.9.0`.
  - `FastHash64` y `ComputeStreamFastHash` para lookup `O(1)` directo sobre el stream de entrada de `CreatePipelineState`.
  - `MetaIndexBuilder` (emitido por `mesh_warmer.exe` junto a `pipeline_lib.bin`, con campos `meta_index_*` en el reporte JSON) y `MetaIndexTable` (cargado una sola vez en `OnDeviceCreated`).
- **Bypass en hit (`src/proxy/emu.cpp`):**
  - En `meta_index hit`, se omite por completo SHA-256, parseo DXIL/`ms_meta`, `ConvertMs` y cualquier carga de DXC.
  - Deduplicación en RAM de `csPsoCache` (`ram_dedup=1`) y Root Signatures auxiliares.
- **Wrapper COM ligero `EmuStandInPso` (`src/proxy/emu.cpp`, `src/proxy/proxy.cpp`):**
  - Elimina la creación de un PSO stand-in real del driver en el camino caliente de `CreatePipelineState`.
  - Guards seguros en `Hk_DevCreateCommandList`, `Hk_ClReset`, `Hk_ClClearState`, `Hk_ClSetPipelineState` y `FlushEmuStateIfActive` para que el driver nunca reciba un puntero `EmuStandInPso`.

## 2. Bloque 2 — `Barrier Fusion` + Anillo Scratch Multi-Slot
- **Anillo scratch multi-slot (`src/proxy/emu.cpp`, `src/proxy/track.{h,cpp}`):**
  - Asignación adaptativa `{32, 16, 8, 1} × 2 MiB` según disponibilidad de VRAM.
  - Empaquetado compacto de slots para dispatches `FAST` consecutivos.
- **Fusión de barreras (`MESH_HYBRID_BARRIER_FUSION=auto|off`):**
  - Agrupación estable de dispatches CS (`PlanCsEmissionOrder` en `src/proxy/emu_logic.{h,cpp}`) seguida de una única barrera de transición/UAV y los `DrawIndexed` agrupados (`emu: barrier_fusion flush batch=N barriers=1`).
  - Hooks verificados contra `d3d12.h` en `ID3D12GraphicsCommandList`/`4` para garantizar *flush* automático y seguro antes de cualquier cambio de estado, barrera externa, draw/dispatch no-mesh o `Close()`.
- **Nuevo modo de benchmark `-Mode MultiDispatch` (`scripts/run_benchmark.ps1`):**
  - Compara directamente `mh_fast` (`MESH_HYBRID_BARRIER_FUSION=auto`) frente a `mh_fast_nofusion` (`MESH_HYBRID_BARRIER_FUSION=off`) en ráfagas consecutivas de 32 dispatches.

## 3. Auditoría y verificación
- Build Release x64 `/W4`: **0 errores, 0 warnings**.
- `dumpbin`: **0 imports estáticos** de `d3d12.dll` ni `dxcompiler.dll`, **70 exports exactos** (`69` con nombre + `stub_Ordinal99 @99 NONAME`).
- `ctest --test-dir build -C Release`: **1/1 PASS** (`9/9` suites, incluyendo `test_hito8_meta_index` y `test_hito8_barrier_fusion`).
- Python `unittest`: **91/91 OK**; `tools/registry_schema.py --selftest`: **OK**.
- `scripts/validate_samples.ps1 -Config Release`: **4/4 OK** (`MeshletRender`, `MeshletInstancing`, `MeshletCull`, `DynamicLOD`, `skipped=0`, `logs/failed/` vacío).
- `refs/` intacto (`git status -s -- refs/` vacío).


---

📡 Signals: [free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
