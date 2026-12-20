# Hito 7 — Contrato Técnico (`v0.8.0-rc`)

Rama: `hito-7` (base `v0.7.1`, `096675d`). ABI del registro binario **sin cambios** (`kConvertAbiCurrent = 11`, `shared/mesh_registry.h` sincronizado byte a byte con `tools/registry_schema.py`).

## 1. Fase 1 — Camino caliente GPU/CPU
- **Dirty-tracking y restore perezoso (`ClState`):**
  - `src/proxy/track.h` / `track.cpp` añaden tracking de `RootSignature` (compute/gfx), argumentos root (`stateVer`), `scratchVA`, `IB`, topología y contador global `g_activeEmuCls`.
  - `FlushEmuStateIfActive` restaura estado solo antes del siguiente draw/dispatch/`ExecuteIndirect` no-mesh del juego (`src/proxy/proxy.cpp`), eliminando binds y restores redundantes entre dispatches consecutivos.
- **Variante `FAST_R16_DIRECT` (`src/dxil/llvm_ir.{h,cpp}`, `dxil_converter.cpp`, `emu_logic.cpp`, `tools/analyze_meshes.py`):**
  - `index_only=true`, `compacted=false`, `index_size=2` (`R16_UINT` sin wave ops, sin `atomicBinOp`, sin `udiv`, sin `ExecuteIndirect` intermedio).
  - Selección automática vía `ShouldPreferDirectR16(ms_ll)` (override `MESH_HYBRID_FAST_R16_MODE=direct|compacted|auto`).
  - `FAST_R16_COMPACTED` sigue usándose cuando el DXIL hace culling/descarte dinámico.
- **Benchmark intercalado (`scripts/run_benchmark.ps1`):**
  - Orden intercalado por repetición para mitigar deriva térmica en iGPU, registrando `delta_vs_meshemu_vs_pct` y `delta_vs_mh_fallback_pct` por repetición.

## 2. Fase 2 — Precarga offline estilo SCSKiller (`mesh_warmer.exe` + `pipeline_lib.bin`)
- **Reutilización en `CreatePipelineState` (`src/proxy/emu.cpp`):**
  - `OnDeviceCreated` carga `pso_cache.bin` v2 y `pipeline_lib.bin` una sola vez en RAM (`O(1)` por lookup, cero I/O por PSO).
  - Reutilización de blobs `CachedPSO` para PSOs *stand-in* por hash de `baseStream` (manteniendo un `ID3D12PipelineState*` distinto por `EmuPso`).
  - Deduplicación de *Root Signatures* auxiliares (`gfxVariantRs`/`computeRs`) por `(device, originalHash64)`.
- **Librería serializada `ID3D12PipelineLibrary1` (`shared/pipeline_lib_cache.h`):**
  - Cabecera empaquetada `MHPL` v1 (`64 B`, little-endian, CRC-32 IEEE) validada por `adapter_luid`, `driver_version` y `convert_abi`.
  - Clave por pipeline: `mh_<layout16>_<stage>_<crc8>_<aux16>`.
  - Fallback automático y limpio: `pipeline_lib.bin` → `pso_cache.bin` v2 → compilación sin caché.
- **Identidad de proceso objetivo (`src/warmer/`):**
  - Flags `--pipeline-lib <path>` y `--target-exe <game.exe>` (alias de `--exe-name`).
  - Reporte JSON incluye `pipeline_lib_{bytes,entries,error,path,written}`.
- **Benchmark `ColdStartHeavy`:**
  - 16 shaders PS distintos no triviales (bucles + trigonometría) para evitar deduplicación del driver y medir primera ejecución fría real.

## 3. Fase 3 — Amplification Shaders (`AS + MS`) y topología `LINE`
- Diseño detallado en [`docs/HITO7_AS_DESIGN.md`](HITO7_AS_DESIGN.md).
- **Layout scratch (`space 999`, `u0`/`t0`, sin cambiar root signature):**
  - `kAsHeaderOffset = 0x10110000` (`256 B`), `kAsWorklistOffset = 0x10110100` (`4 MiB`, `262,144` entradas de `16 B`), `kAsPayloadPoolOffset = 0x10510100` (`16 MiB`, `kAsMaxPayloadBytes = 16384`).
- **Traducción DXIL (`src/dxil/llvm_ir.cpp`):**
  - `ConvertAs`: `as_6_x` → `cs_6_x`, reemplaza `dx.op.dispatchMesh(173)` por reserva atómica acotada (`atomicAdd`/`atomicUMax`) y copia cooperativa tipada por campo (`CollectPayloadFields`, sin `bitcast` de punteros TGSM).
  - `ConvertMs(has_as=true)`: lee worklist y payload mediante `getelementptr` tipado sobre `alloca` (sin `bitcast`), soportando `triangle` (`12 B/prim`) y `line` (`8 B/prim`).
- **Flujo GPU sin conflicto de estados (`src/proxy/emu.cpp`):**
  - Zero `kAsHeaderOffset` (32 B) + `kDrawArgsOffset` (4 B) → `AS_CS` → copia `12 B` `dispatchArgs` a `asDispatchArgBuf` (`256 B`) → `MS_CS (ExecuteIndirect dispatchSig)` → `kScratchRead` → `DrawIndexed (ExecuteIndirect drawIndexedSig)`.
  - `Hk_PlLoadPipeline` en `src/proxy/proxy.cpp` enruta `AS + MS` igual que `MS`.
- **Persistencia sin romper ABI 11:**
  - `MetaFile::reserved[0..2]` = `(as_cs_size, as_cs_crc32, as_payload_bytes)` cuando `dxil_as_hash != 0`; `0` en bundles sin AS (CRC byte a byte idéntico).
  - `PsoStage::AsCs = 4` en `shared/pso_cache.h` y `JobStage::AsCs = 4` en `src/warmer/`.
- **Validación:**
  - 4/4 samples oficiales (`MeshletRender`, `MeshletInstancing`, `MeshletCull`, `DynamicLOD`) en `scripts/validate_samples.ps1`: `skipped_dispatches = 0`, `convert_fail = 0`, `logs/failed/` vacío.


---

📡 free trading signals — daily picks → [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
