# Hito 6.1 — Contrato y Auditoría de Cierre

> **Rama:** `hito-6.1` (base: `4cb2535` sobre `v0.7.0` / `b6e9b03`)  
> **ABI de conversión:** `11` (sin cambios en `shared/mesh_registry.h` ni `tools/registry_schema.py`)  
> **Versión `pso_cache.bin`:** **`v2`** (`kVersion = 2u`, mismo layout empaquetado 64 B header + 48 B entry + blobs alineados a 8 B)  
> **Binarios finales auditados:**
> - `build/bin/Release/d3d12.dll` sha256 `480810e1d08e7a6832e963d26d974fe60f4442a032a593e8bec9c493c195a79a`
> - `build/bin/Release/mesh_warmer.exe` sha256 `b4259c06b77a7e96d25133ea49e5d93d1df6f71f7bea7fdda859b3804eaa3ed7`

## 1. Fase 1 — Perfilado `ColdStart`, reducción de coste fijo y `pso_cache.bin` v2 (`GfxFast`/`GfxFallback`)

### 1.1 Telemetría opt-in (`MESH_HYBRID_PROFILE_PSO=1`)
Añadida en `src/proxy/emu.cpp` (coste cero cuando está desactivada). Desglosa `pso_cache_init` (`identity_ms`, `load_ms`, `index_ms`) y cada etapa de `HandleCreateMeshPipelineState` (`hash_ms`, `meta_ms`, `standin_ms`, `rs_ms`, `conv_ms`, `val_ps_ms`, `cs_fast_ms`, `gfx_fast_ms`, `fb_ms`, `reg_ms`).

### 1.2 Hallazgos y optimizaciones del coste fijo inicial
- **`NullVsBytecode()` precompilado (`src/dxil/null_vs_blob.h`, 1404 B `vs_6_0` firmado):** elimina la compilación HLSL vía DXC en el primer PSO (`standin_ms`: **3.742 ms → 0.131 ms**, −96.5%).
- **`ExtractMsMetaFromDxbc` (`src/proxy/ms_meta.{h,cpp}`):** parsea `PSV0` (`stage==13`, `topo==2`, `maxVerts`, `maxPrims`, `numthreads`) y `SFI0` (`0x40020`) sin cargar `dxcompiler.dll` cuando el bundle ya existe en caché o registro; caché en RAM por `msHash64` para evitar desensamblados repetidos y `DxcInfoString()` perezoso (`dxc=not_loaded`). `meta_ms`: **2.922 ms → 0.010 ms** (−99.7%).
- **Lectura en un solo bloque en `LoadPsoCache`:** mantiene intactas todas las validaciones de header, CRC-32 global, alineación, contigüidad, padding cero y CRC por blob.
- **Resultado en `PSO[0]` (`ColdStart`, `PsoCount=1`):** **8.677 ms → 1.824 ms** (−79.0%).

### 1.3 Persistencia de Graphics PSOs en `pso_cache.bin` v2
- `shared/pso_cache.h`: sube `kVersion` a `2u` (v1 se rechaza limpiamente con `"unsupported version"`).
- `IsSafePodGfxSubobject(uint32_t)`: lista blanca verificada contra `d3d12.h` (`10.0.26100.0`) de subobjetos POD sin punteros (`8,9,10,11,13,15,16,17,18,20,21,26,27,28`).
- `ComputeGfxAuxHash(podState, podStateLen, psBytes, psLen)`: FNV-1a 64 con longitudes + finalizador SplitMix64.
- `src/proxy/emu.cpp`: persiste atómicamente `<bundle_dir>\gfx_state.bin` (solo cuando todo el stream base es POD seguro) y consume `CachedPSO` en `CreateGfxPso` (incluyendo `DeferredFallback` para `GfxFallback`) con reintento fail-safe sin caché si el driver rechaza el blob.
- `src/warmer/warmer_d3d12.{h,cpp}` y `src/warmer/main.cpp`: reproducen `gfx_state.bin` exacto si existe y persisten los 4 stages (`CsFast=0`, `CsFallback=1`, `GfxFast=2`, `GfxFallback=3`).
- **Evidencia real (`PsoCount=4`):** `pso_cache.bin` con `entries=16`; `capture.jsonl` registra **4 hits `cs_fast` + 4 hits `gfx_fast`** (958 B c/u), **0 misses, 0 rechazados**.
- **Nota honesta sobre `ColdStart`:** `mh_prewarmed` bajó de ~8.45 ms (`PsoCount=1`) y ~9.89 ms (`PsoCount=2`) a **2.041 / 2.834 / 4.705 ms** (`PsoCount=1/2/4`) con desviación mínima (`±0.265 / ±0.126 / ±0.293 ms`). En procesos repetidos el driver AMD ya tiene caliente su caché interna, por lo que `mh_cold` solo muestra el coste real en `rep1` (`PsoCount=4`: `mh_cold` **18.46 ms** vs `mh_prewarmed` **5.26 ms**). `mh_prewarmed` sigue siendo ~1.7×–2.2× más lento que `MeshEmu` (`0.909 / 1.575 / 2.693 ms`) debido al coste de `pso_cache_init` (`0.563 ms`), `conv_ms` (lectura de bundle v11 en disco, `0.539 ms`) y la creación dual (`stand-in` + `CS` + `GFX`).

## 2. Fase 2 — Endurecimiento `ExecuteIndirect(DISPATCH_MESH)` + `IndirectLarge`

- `src/proxy/proxy.cpp`: el stand-in `DISPATCH` en `Hk_DevCreateCommandSignature` se amplía de `<=16` a `<=kMaxCommandSignatureArgs (64)`, alineado con la validación superior.
- `src/proxy/emu.cpp`: la comprobación `if (!dp->normBuf || !dp->normVA)` se adelanta antes de emitir barreras de transición `args`/`countBuf` dentro de `HandleExecuteIndirectMesh`.
- `scripts/run_benchmark.ps1`: nuevo modo `IndirectLarge` (`27×30 = 810` grupos, hash esperado `0x46d12c32f7bd7fad`).
- **Resultado `IndirectLarge` (binario final):** `mh_fast` **87.474 µs/disp** vs `mh_fallback` **142.489 µs/disp** (**−38.61%**; −45.97% en la pasada de Fase 2), `pixel_hash=0x46d12c32f7bd7fad`, `FAST_lines=8`, `compacted=1 index_r16=1`, `skipped_dispatches=0`.
- Tests nuevos:
  - `tests/cpp/test_hito6_signature.cpp`: 17 args, 64 args y rechazo de 65 args.
  - `tests/cpp/test_warmer_logic.cpp`: `kVersion==2`, rechazo v1 (`unsupported version`), roundtrip 4 stages, `ComputeGfxAuxHash`, `IsSafePodGfxSubobject`.

## 3. Fase 3 — Hooks seguros de `ID3D12PipelineLibrary`

- `src/proxy/emu.{h,cpp}`: expone `bool IsEmuPso(void* pso) noexcept` (consulta O(1)).
- `src/proxy/proxy.cpp`: slots verificados contra `d3d12.h` (`10.0.26100.0`) y `refs/SCSKiller/tools/vtslots.cpp`:
  - `ID3D12Device1::CreatePipelineLibrary` (slot `44`) -> `HookPipelineLibrary`.
  - `ID3D12PipelineLibrary::StorePipeline` (slot `8`): omite con `S_OK` (log throttled) si `IsEmuPso(pPipeline)` para no contaminar la librería serializada con stand-ins.
  - `ID3D12PipelineLibrary::LoadGraphicsPipeline` (slot `9`) y `LoadComputePipeline` (slot `10`): forward + logging de fallos.
  - `ID3D12PipelineLibrary1::LoadPipeline` (slot `13`): si `sv` contiene `MS`, rechaza `AS+MS` de forma fail-safe (`0x80070057`, reservado para Hito 7) y delega `MS` sin AS a `HandleCreateMeshPipelineState` vía `self->GetDevice(IID_PPV_ARGS(&dev2))`.

## 4. Auditoría de cierre

| Verificación | Resultado |
|---|---|
| Build Release x64 `/W4` | **OK** — 0 errores, 0 warnings |
| `dumpbin /imports build/bin/Release/d3d12.dll` | **OK** — sin `d3d12.dll` ni `dxcompiler.dll` |
| `git status -s -- refs/` | **OK** — `refs/` intacto |
| `ctest --test-dir build -C Release` | **OK** — 1/1 Passed (0.11 s) |
| `python -m unittest discover -s tests/python` | **OK** — 89/89 OK |
| `python tools/registry_schema.py --selftest` | **OK** |
| `scripts/validate_samples.ps1 -Config Release` | **OK** — `MeshletInstancing` 24/24 FAST (`skipped=0`, `warn_err=0`); `MeshletCull`/`DynamicLOD` rechazo limpio `0x80070057` |
| `scripts/build_and_warm.ps1 -Config Release -SkipBuild -SkipSampleExe` | **OK** — `D3D12MeshletRender` 22/22 emulados (`from_cache=1`, `nan_free=1`, `skipped=0`, `pso_cache hit=1 rejected=0`) |
| `scripts/run_benchmark.ps1` (7 configuraciones) | **OK** — `Standard`, `Large`, `Indirect`, `IndirectLarge`, `ColdStart` `PsoCount=1/2/4` PASS con hashes exactos |

## 5. Pendientes para Hito 7
- Emulación de Amplification Shaders (`MeshletCull`, `DynamicLOD`).
- Soporte multi-cola real más allá del fail-safe skip.
- Integración de `gfx_state.bin` en `scripts/build_and_warm.ps1` para que el sample `D3D12MeshletRender` también persista `GfxFast`/`GfxFallback` en `pso_cache.bin` (hoy se genera solo cuando el bundle proviene de una ejecución previa del proxy).
- Pruebas en juego / motor GPU-driven real.


---

[📡 free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
