# Hito 6: Contrato de integración (ABI 11, sin cambios de ABI)

> Contrato de cierre del Hito 6: `ExecuteIndirect(DISPATCH_MESH)` completo
> (prefijos + `pCountBuffer` GPU-side), auto-FAST por defecto
> (`MESH_HYBRID_AUTO_FAST`), creación perezosa (lazy) de la variante FALLBACK,
> endurecimiento DXIL de la política NaN, cierre de observaciones de auditoría
> (M1, B1-B7) y herramientas de validación/benchmark (`scripts/validate_samples.ps1`,
> `bench_harness` indirecto/multi-PSO). Implementado por `dx12-proxy`,
> `dxil-translator` y `mesh-analyst`; auditado por `verifier`:
> **APTO CON OBSERVACIONES** (0 Críticos; 1 Medio + 5 Bajos).

## 1. Alcance y compatibilidad binaria

- **Sin cambios de ABI ni de formato binario**: `kConvertAbiCurrent` permanece
  en **11**. `shared/mesh_registry.h`, `tools/registry_schema.py` y
  `shared/pso_cache.h` **no se modificaron** en Hito 6 (ni structs, ni offsets,
  ni flags, ni versión de `cache/translated/v11/` ni de `pso_cache.bin`).
- No hay nuevos exports COM ni thunks: todo el Hito 6 vive en `src/proxy/`
  (`emu.{h,cpp}`, `emu_logic.{h,cpp}`, `track.{h,cpp}`, `proxy.cpp`),
  `src/dxil/dxil_converter.cpp`, `tools/dxil/selftest.cpp`,
  `scripts/{bench_harness.cpp,bench_make_registry.py,run_benchmark.ps1,validate_samples.ps1}`,
  `tests/cpp/` y `CMakeLists.txt` (solo `mesh_dxil` deja de enlazar `dxc_sdk`).
- `refs/` intacto; el proxy sigue cargando `System32\d3d12.dll` dinámicamente y
  sin `d3d12.lib` (B6: `d3d12.dll` sin import de `dxcompiler.dll`).
- Única variable de entorno nueva del proxy: **`MESH_HYBRID_AUTO_FAST`** (sección 3).
  Las variantes se siguen seleccionando por `MeshGroupID`/registro + Root
  Signature con tablas O(1); no se escanea memoria GPU en el hilo de render.

## 2. `ExecuteIndirect(DISPATCH_MESH)` completo

- Firma simple (ABI 5B): 1 argumento `DISPATCH_MESH`, stride 12,
  `pCountBuffer == nullptr`, `1 <= MaxCommandCount <= 4096` (en Hito 5B era
  `<= 64`; ahora `kMaxIndirectCommands = 4096` para todas las firmas).
- Firmas con **prefijos** antes de `DISPATCH_MESH` (`ROOT_CONSTANT`,
  `CONSTANT_BUFFER_VIEW`, `SRV`, `UAV`):
  - `AnalyzeCommandSignature` (puro, `emu_logic`) calcula stride, offset/tamaño
    de cada prefijo, offset del argumento mesh y `prefixBytes`; rechaza
    explícitamente ausencia/multiplicidad de `DISPATCH_MESH`, argumentos
    posteriores al mesh, tipos no soportados (VBV/IBV/DRAW/DISPATCH_RAYS) y
    stride inválido.
  - `ValidatePrefixArgsAgainstRootParams` exige que la firma tenga la misma
    `pRootSignature` que el PSO y que cada prefijo referencie un root parameter
    existente y compatible (`ROOT_CONSTANT` dentro de rango de dwords,
    CBV/SRV/UAV exactos).
  - Límites: stride múltiplo de 4 y `<= kMaxIndirectRecordStride (512)` B;
    `maxCount <= 4096`; rango `[argsOffset, argsOffset + maxCount*stride)` con
    validación de overflow `uint64` contra `Width` del buffer
    (`ComputeIndirectBatchRange`); buffers de argumentos/count no pueden ser
    `READBACK`; `argsOffset`/`countOffset` alineados a 4.
  - `MaxCommandCount == 0`: no-op GPU (se devuelve `true` sin loguear skip).
- **`pCountBuffer` con pre-pass GPU** (sin `Map`/readback ni bloqueo CPU):
  - `EnsureCountPrepass` compila una vez por dispositivo un CS `cs_6_0` vía DXC
    COM que lee `count = min(pCountBuffer[0], MaxCommandCount)` y escribe en
    `normBuf` (buffer DEFAULT `kIndirectNormBytes = 4096 * 512`) los registros
    `k < count` copiados y los registros `k >= count` a ceros (no-op seguro),
    con root SRVs; chunking `ceil(count / 64)` grupos acotado a 65535 grupos por
    dispatch (`CountPrepChunkGroups`).
  - Heaps `default`/`custom`: transición `INDIRECT_ARGUMENT`
    `<->` `NON_PIXEL_SHADER_RESOURCE` y restauración posterior; upload heap usa
    `GENERIC_READ` sin barreras.
  - El resto del dibujo consume `normBuf` como source de argumentos/count, por
    lo que `count` puede estar en cualquier heap soportado.
  - En builds sin DXC (`!MESH_HYBRID_WITH_DXC`): `pCountBuffer` se omite
    fail-safe con warn (`emu: count pre-pass sin DXC ...`).
- Firmas internas con prefijos (`GetOrCreateInternalSignature`): se crean y
  cachean por `(firma del juego, root sig emu, tipo de comando)` con los mismos
  argumentos prefijo + `DISPATCH` (stride 12, para el CS) o `DRAW_INDEXED`
  (stride 20, para el draw FALLBACK/legacy). La firma simple sigue usando las
  firmas del dispositivo (`dispatchSig`/`drawIndexedSig`).
- Degradaciones documentadas (fail-safe):
  - `FAST compacted` (R16 o R32) + prefijos: incompatible con records
    `DRAW_INDEXED` múltiples por comando; se degrada a **FALLBACK legacy
    non-compacted R32** (lazy si estaba diferido) y se loguea warn. Si no hay
    FALLBACK legacy válido, skip.
  - Cualquier motivo no soportado (firma no mesh/no soportada, stride fuera de
    rango, rango inválido, sin `ClState`, PSO no emulado, root signature activa
    distinta, multi-cola deshabilitado, etc.) => `skip` con contador
    `g_skippedIndirect` y warn throttled; nunca se llama al
    `ExecuteIndirect(DISPATCH_MESH)` real.
- `HandleExecuteIndirectMesh` usa **caché thread-local** de la selección
  (CL+`id`+`stateVer`+PSO+generación+variante) equivalente a `DispatchMesh`,
  evitando reconstruir el patrón de VAs/locks en el hot path; el FALLBACK lazy
  se dispara dentro de `recordMu` (serializado por dispositivo) antes de
  seleccionar variante.

## 3. Auto-FAST (`MESH_HYBRID_AUTO_FAST`)

- Política pura `AutoFastPolicyFromEnv(value, present)`: ausente, vacío o `"1"`
  => **ON por defecto**; solo `"0"` => OFF. Se cachea una vez por proceso y se
  loguea `emu: auto_fast=1|0`.
- **Zero-Config Fast Path**: si no hay registro o `RegistryTable::Resolve`
  devuelve exactamente `kReasonNotFound` (`found=false`), y no hay AS,
  topología de salida es triángulo (`3`), `rsReady`, metadata/layout-hash
  coherentes y el conversor puede FAST, el PSO se marca `autoFast=true` tras
  `ValidateAutoFastVariant` (inspección estática bundle/meta: sin AS,
  `convertOk`, ABI/magic/versión, layout hash, artifact/bundle CRC, flags
  conocidos sin `REJECTED`/`AMPLIFICATION`, `AVAILABLE|INDEX_ONLY`,
  `vertex_bytes == 0`, metadata/numthreads coincidentes).
  Cualquier rechazo se registra en `logs/failed/` con
  `CreatePipelineState(auto_fast_validation)` y razón `FastRejectName` (p.ej.
  `auto_fast_nan_sanitized_missing`, `nan_free_fast_not_trusted`).
- **Nunca** se promociona auto-FAST con entrada de registro explícita
  `FULL_COMPUTE_FALLBACK`/`REJECTED`/`UNKNOWN` ni con entrada inválida
  (CRC/dominio/`rejected`): en esos casos la decisión del registro manda y se
  usa FALLBACK.
- **Bundle saneado**: el auto-FAST exige `NAN_SANITIZED` en la variante FAST y
  rechaza `NAN_FREE_FAST` (defensa en profundidad: `kNanFreeFastNotTrusted`).
  `trust_asset_finite` (NanFree) sigue siendo **exclusivo** de entradas
  `STATIC_FAST_PATH|ASSET_VERIFIED` válidas (Hito 5A).
- Excepción controlada documentada a la regla 4 de `AGENTS.md` (fallback ante
  `MeshGroupID` desconocido): se aplica **solo** a PSOs sin entrada de registro
  (`kReasonNotFound`), con validación estática completa y bundle saneado; con
  entrada desconocida/deformada/rechazada se mantiene el fallback completo.
- Selección: `ChooseVariantForPso(validGroupMatch, indexEvidence, indexMismatch,
  autoFast, fastValidatedAndReady, fallbackReady)`; para PSOs auto-FAST basta
  `validGroupMatch && !indexMismatch` (la evidencia `b1[0]` no es obligatoria:
  el conversor no la usa y compacted/R16 ya acota); para entradas de registro se
  mantiene la exigencia de evidencia. Sin evidencia y sin auto-FAST se degrada
  con warn throttled.

## 4. FALLBACK perezoso (lazy)

- En `CreatePipelineState` de malla: si FAST se crea OK y FALLBACK valida
  (`ValidateFallbackVariant`), el FALLBACK **no se compila**; se captura en un
  `DeferredFallback` (`dev`, `computeRs`, `gameRs`, stream base, PS/MS, CS/VS
  fallback, hashes, flags, métricas de meta) y el PSO queda con
  `fallback_deferred=1`.
- Se crea en el **primer** dispatch directo o `ExecuteIndirect` que selecciona
  FALLBACK (`EnsureFallbackVariant`, bajo `EmuDevice::recordMu` + mutex propio
  del `DeferredFallback`), con `CreateCsPso(..., CsFallback)` (puede consumir
  `CachedPSO` compute) y `CreateGfxPso`. Log:
  `emu: fallback diferido creado layout=<hex> deferred=1`.
- Si el fallback diferido falla: mismo `QueueFailure`/`DumpFailed` que la ruta
  eager (`CreatePipelineState(emu_cs_fallback)`/`CreatePipelineState(emu_gfx_fallback)`,
  razón `emu_cs_fallback_failed`/`emu_gfx_fallback_failed`, flags
  `PSO_CREATE_FAILED`), warn `emu: fallback diferido fallo stage=cs|gfx ...
  deferred=1` (o `... excepcion ... deferred=1`) y skip fail-safe sin reintentos
  (`attempted=true`, se libera `deferredFallback`).
- Si FAST no está disponible, el FALLBACK se crea de forma **eager** como hasta
  5B (no hay diferimiento).

## 5. Política DXIL NaN y validación FALLBACK

- `CacheMetaMatchesRequest`/`ValidateVariantBasic` exigen `NAN_SANITIZED` en
  FALLBACK y rechazan `NAN_FREE_FAST` en FALLBACK; si el bundle en caché no
  cumple, se fuerza reconversión (no se reutiliza).
- El conversor marca el FALLBACK con `NAN_SANITIZED` de forma incondicional
  (`assert` de que no lleva `NAN_FREE_FAST`) y verifica `assert` de coherencia
  `NAN_SANITIZED` vs `NAN_FREE_FAST` en la variante FAST según
  `allowNanFree` (corrección defensiva si un build no-assert divergiera).
- `ValidateFallbackVariant` (B4): exige `(fallbackFlags & 0x5) == 0x5`
  (`AVAILABLE|NAN_SANITIZED`) y rechaza cualquier bit fuera de `0xD`
  (bloquea `NAN_FREE_FAST`, `INDEX_ONLY`, `INDEX_R16`, `COMPACTED` y bits
  desconocidos; permite `NEEDS_LOWER16 = 0x8`).

## 6. Observaciones de auditoría cerradas

| ID | Cierre en Hito 6 |
|---|---|
| M1 | `emuTouchedNorm`/`emuTouchedDrawRec` se marcan antes de mutar el estado de `normBuf`/`drawRecBuf`; `OnClReset`/`ExecuteCommandLists` resincronizan desde `committedNormState`/`committedDrawRecState`. |
| B1 | `RegisterCommandSignature`/`GetOrCreateInternalSignature`: si `try_emplace`/`Attach` lanza, se libera `created` antes de propagar. |
| B2 | `tools/dxil/selftest.cpp` usa directorios temporales únicos (`MakeUniqueTempDir`: PID+tag+tick, `TempDirCleanup`) en `nan_policy` y `cache_poison`; ejecuciones repetidas 3x idempotentes. |
| B3 | `track.cpp` valida `NumArgumentDescs` (1..64) y `FAILED(hr)` antes de `reserve`/recorrer; `proxy.cpp` pre-escanea `pDesc->NumArgumentDescs <= 64` antes de recorrer `pArgumentDescs` en `CreateCommandSignature`; se registra el layout completo + `pRootSignature` (también cuando la firma original se sustituyó por el stand-in `DISPATCH`). |
| B4 | `ValidateFallbackVariant` con máscara estricta `0xD` y obligatorios `0x5` (sección 5). |
| B5 | `scripts/validate_samples.ps1`: tolerancia estricta; cada fallo en `logs/failed/` debe justificar motivo AS / topología / feature con `hresult` vacío o `0x80070057` (`E_INVALIDARG`); cualquier otro fallo es `hard_failure`. |
| B6 | `CMakeLists.txt`: `mesh_dxil` ya no enlaza `dxc_sdk` (`dxcompiler.lib`) públicamente; solo cabeceras. `d3d12.dll` no importa `dxcompiler.dll`. |
| B7 | `scripts/bench_make_registry.py` termina con newline (`\n`) en todas sus salidas JSON (`summary`). |

## 7. Herramientas y benchmark

- `scripts/validate_samples.ps1` (`-Config Release|Debug`, `-SampleNames`,
  `-TimeoutSec 8`, `-SkipBuild`, `-KeepStage`): compila y ejecuta en copia
  temporal fuera de `refs/` los samples `MeshletCull`, `DynamicLOD` y
  `MeshletInstancing` con el proxy; escribe
  `build/samples_validation/samples_report.json` (`results[]` por sample con
  `status`, `emulated_dispatches`, `skipped_dispatches`, `failed_files`,
  `failed_expected`, `failed_notes`, `hard_failures[]`, `ok`).
- `scripts/bench_harness.cpp`: `HARNESS_DISPATCH_MODE=direct|indirect` (default
  `direct`); en indirecto `HARNESS_INDIRECT_MAX_COUNT=0..4096`,
  `HARNESS_INDIRECT_COUNT_BUFFER=0|1`, `HARNESS_INDIRECT_COUNT=<u32>`,
  `HARNESS_INDIRECT_ARGS_OFFSET`, `HARNESS_INDIRECT_COUNT_OFFSET`,
  `HARNESS_INDIRECT_COUNT_HEAP=upload|default`,
  `HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT=0|1` (firma con prefijo
  `ROOT_CONSTANT b1[0]=4 + DISPATCH_MESH`, stride 16). Además
  `HARNESS_PSO_COUNT=1..32` (crea N PSOs con `ps_simple_<i>.dxil`; solo dibuja
  con el `[0]`; `pso_create_ms` es el total) y `HARNESS_INDEX_SIZE=0..16`
  (default 4; valor de `b1[0]` `index_size`/UVI; p.ej. `3` elimina la evidencia
  `index_size=2` para forzar degradación a FALLBACK con FAST ya construido).
- `scripts/run_benchmark.ps1`: `-Mode Standard|Large|ColdStart|Indirect` +
  `-PsoCount N`. `ColdStart -PsoCount N` usa registro `--all-bundles` y N
  variantes PS; `mh_fallback` fija `MESH_HYBRID_AUTO_FAST=0`; `Indirect` compara
  `mh_fallback` vs `mh_fast` con `HARNESS_DISPATCH_MODE=indirect` y
  `HARNESS_PSO_COUNT=1`, y valida la evidencia de captura
  `execute_indirect_mesh_events >= 1` + línea `ExecuteIndirect(DISPATCH_MESH) emulado`.

## 8. Variables de entorno

| Variable | Defecto | Efecto |
|---|---|---|
| `MESH_HYBRID_AUTO_FAST` | ON (ausente/vacío/`1`) | `0` desactiva el Zero-Config Fast Path (sección 3). |
| `HARNESS_DISPATCH_MODE` | `direct` | `indirect` usa `ExecuteIndirect(DISPATCH_MESH)` en el harness. |
| `HARNESS_INDIRECT_MAX_COUNT` | `1` | `0..4096` (`0` valida el no-op). |
| `HARNESS_INDIRECT_COUNT_BUFFER` | `0` | `1` usa `pCountBuffer` (pre-pass GPU). |
| `HARNESS_INDIRECT_COUNT` | `maxCount` | Valor `u32` escrito en el count buffer. |
| `HARNESS_INDIRECT_ARGS_OFFSET` / `HARNESS_INDIRECT_COUNT_OFFSET` | `0` | Offsets alineados a 4. |
| `HARNESS_INDIRECT_COUNT_HEAP` | `upload` | `default` ejercita la transición de estado del pre-pass. |
| `HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT` | `0` | `1` firma con prefijo `ROOT_CONSTANT` + `DISPATCH_MESH`. |
| `HARNESS_PSO_COUNT` | `1` | `1..32` PSOs por proceso (ColdStart multi-PSO). |
| `HARNESS_INDEX_SIZE` | `4` | `0..16`; sobrescribe `b1[0]` (p.ej. `3` fuerza FALLBACK lazy). |

Las variables del proxy de hitos previos (`MESH_HYBRID_LOG_DIR`,
`MESH_HYBRID_REGISTRY`, `MESH_HYBRID_CACHE_DIR`, `MESH_HYBRID_CAPTURE`,
`MESH_HYBRID_DUMP`, `MESH_HYBRID_STRICT_NAN`, `MESH_HYBRID_NO_CRASH_HANDLER`,
`MESH_HYBRID_PSO_CACHE`, `MESH_HYBRID_NO_PSO_CACHE`) no cambian.

## 9. Contrato de logs y eventos

- `emu: auto_fast=1|0` (info, una vez, al resolver la política).
- `emu: mesh PSO ms=<16hex> layout=<16hex> fast=0|1 fallback=0|1 fallback_deferred=0|1 auto_fast=0|1 nan_free=0|1 fast_flags=0x%08x [note=...]`.
- `emu: fallback diferido creado layout=<hex> deferred=1` (info);
  `emu: fallback diferido fallo stage=cs|gfx layout=<hex> deferred=1` y
  `emu: fallback diferido excepcion layout=<hex> deferred=1` (warn).
- `ExecuteIndirect(DISPATCH_MESH) emulado k=<i> variant=FAST|FALLBACK auto_fast=0|1 nan_free=0|1 fast_flags=0x%08x compacted=0|1 index_r16=0|1 prefix=0|1 count_buf=0|1 maxCount=<n>`
  (info, throttled `g_indirectEmuLog`); contador `g_emulatedIndirect` y evento de
  captura `execute_indirect_mesh` (`dispatch_seq`, `buffers`) en
  `logs/capture.jsonl`.
- Skips indirectos: `emu: ExecuteIndirect(DISPATCH_MESH) omitido (<motivo>); draw saltado`
  (warn throttled `g_indirectSkipLog`, contador `g_skippedIndirect`);
  `emu: ExecuteIndirect(DISPATCH_MESH) FAST compacted incompatible con prefijos; degradado a FALLBACK legacy non-compacted`;
  `emu: CreateCommandSignature interna con prefijos fallo hr=0x%08x args=<n>`;
  `OnCommandSignatureCreated: NumArgumentDescs invalido=<n> (limite 1..64)`;
  `CreateCommandSignature(DISPATCH_MESH) sin firma args=<n>`; `CreateCommandSignature fallo hr=0x%08x ...`.
- Fallos de PSO/validación en `logs/failed/` con los mismos campos que 5B
  (`hresult`/`hr`, `reason`, `layout_hash`, `root_sig_hash`, `flags`, hashes,
  `mesh_group_id`) más `CreatePipelineState(auto_fast_validation)` y las rutas
  diferidas `emu_cs_fallback_failed`/`emu_gfx_fallback_failed`.
- Fallos de `CreateCommandSignature` con argumento `DISPATCH_MESH` (restaurado
  de Hito 5B/M2): se escriben en `logs/failed/` con `hresult`/`hr`,
  `reason` y `source` = `CreateCommandSignature(mesh)` (misma forma JSON que
  5B) y además emiten `DiagLog` warn
  `CreateCommandSignature(DISPATCH_MESH) fallo hr=0x%08x args=<n>`; el rango de
  argumentos (`NumArgumentDescs` 1..64) se valida antes de leer descriptores.
  Todos los logs son thread-safe y no bloquean el hilo de render (escrituras
  síncronas solo en init/fallo/teardown; hot path con throttling).

## 10. Verificación ejecutada

- Auditoría `verifier`: **APTO CON OBSERVACIONES** (0 Críticos; 1 Medio + 5
  Bajos). Correcciones posteriores a la auditoría: Medio #1
  (`QueuePsoFailure(..., "CreateCommandSignature(mesh)", ...)` + `DiagLog` con
  `DISPATCH_MESH` restaurados en `src/proxy/track.cpp`; la ruta no tiene test
  puro nuevo) y Bajo #2 (`emuTouchedNorm`/`emuTouchedDrawRec`/
  `emuScratchRecorded` y sus `*StateAfter` registrados en cada mutación real de
  `HandleDispatchMesh`/`HandleExecuteIndirectMesh`, sin asignaciones tardías
  finales). Bajos #3/#4 documentados en la sección 11; Bajo #5 con evidencia
  conservada en `build/lazy_fallback_evidence.log`; Bajo #6 (estados) cerrado en
  `PROGRESS.md`/`README.md`.
- Build Release limpio en `%TEMP%` `/W4`: **0 errores / 0 warnings** (6 avisos
  ambientales `MSB8029` de MSBuild); `ctest --test-dir build -C Release`: **1/1**;
  `python -m unittest discover -s tests/python`: **89 OK sin skips** (incluye
  `tests/python/test_bench_make_registry.py` y
  `tests/cpp/test_hito6_signature.cpp`); `python tools/registry_schema.py
  --selftest`: OK.
- Integridad: `shared/` sin cambios (`git diff --stat -- shared/` vacío);
  `refs/` intacto (772 ficheros); `dumpbin` del `d3d12.dll` final sin imports de
  `d3d12.dll`/`dxcompiler.dll`, 0 forwarders y 117 funciones exportadas;
  coherencia de `docs/benchmark_results.json` saneado y sus cifras con
  `docs/BENCHMARK.md` verificada.
- Tras las correcciones de revisión: build Release limpio + `ctest` **1/1** de
  nuevo y smoke runtime con el DLL final sha256
  `8b7ad536e7329dd980f2accac268999cfa16df5cad2a09b69a28dcc2ae941227`:
  `scripts/build_and_warm.ps1 -Config Release` -> `SAMPLE OK` (22/22 FAST,
  `logs/failed/` vacío, `pso_cache cargado=1 hit=1 rechazado=0 ignorado=0`) y
  `scripts/run_benchmark.ps1 -Mode Indirect -Frames 200 -Repeats 1 -Warmup 50
  -SkipBuild` -> OK (`ExecuteIndirect(DISPATCH_MESH) emulado ... variant=FAST
  ... compacted=1 index_r16=1`).
- `selftest.exe flags` con `b4 fb_no_san_rej=1 cache_bad_fb_rej=1`;
  `selftest.exe topo` OK; caché repetida 3x exit 0 (directorios temporales
  únicos de B2).
- `scripts/build_and_warm.ps1 -Config Release`: `SAMPLE OK`
  (`dispatch_mesh=22 emulated=22 skipped=0`, `pso=1`, 22/22 FAST,
  `pso_cache cargado=1 hit=1 rechazado=0 ignorado=0`, `fallback_deferred=1`,
  `logs/failed/` vacío).
- `scripts/validate_samples.ps1 -Config Release`: `ok=true`,
  `build/samples_validation/samples_report.json`: `MeshletCull` 55 dispatches
  (0 emulados, 55 skipped, 3 JSON fallidos esperados AS/topología),
  `DynamicLOD` 16 dispatches (0 emulados, 16 skipped, 1 fallo esperado AS),
  `MeshletInstancing` 24 dispatches (24 emulados, `variant_fast=8`, 0 fallos);
  sin crashes ni `hard_failures`.
- Prueba runtime de FALLBACK lazy con `HARNESS_INDEX_SIZE=3` vs `=4` (escena
  1x1), evidencia conservada en `build/lazy_fallback_evidence.log`
  (`dll_sha256=ab98a055...8d3b4`): `pixel_hash` idéntico
  `0xac8bb452329abb85` (cobertura 52900), RGBA SHA-256 idéntico
  `B2D38ACE93B61933AC28EEC2BD6D80680E56CA5C87C920FFCE5F7F89D5604B0E` y logs
  `fallback_deferred=1` + `emu: fallback diferido creado layout=0x983fa4a8d7cae8a3 deferred=1`.
- **Trazabilidad de binario:** la pasada fresca de cierre se ejecutó con el build
  final del DLL sha256
  `8b7ad536e7329dd980f2accac268999cfa16df5cad2a09b69a28dcc2ae941227` (5 modos:
  `Standard` 18:09:36Z, `Large` 18:10:22Z, `Indirect` 18:10:47Z, `ColdStart`
  18:11:27Z y `ColdStart` multi-PSO 18:11:55Z; `validate_samples.ps1` con el
  mismo DLL `18:12:48Z`). Una pasada previa de Hito 6 (07:03–07:07Z) se había
  ejecutado con el DLL `ab98a055...` antes de las correcciones de revisión
  (Medio #1 en la ruta de fallo de `CreateCommandSignature` y Bajo #2 de
  registro de estados); sus cifras quedan sustituidas por esta pasada final.
- Benchmarks (DLL sha256 `8b7ad536e7329dd980f2accac268999cfa16df5cad2a09b69a28dcc2ae941227`),
  resultados en `docs/BENCHMARK.md` (sección Hito 6) y `docs/benchmark_results.json`
  (`schema=mesh-hybrid-bench-hito6-v1`, saneado):
  - `Standard` 18:09:36Z (9x9, N=1000, warmup=200, 5 reps): medianas us/disp
    `meshemu_vs 14.119`, `meshemu_fallback 14.605`, `mh_fallback 15.750`,
    `mh_fast 15.324` (`mh_fast` −2.70% vs `mh_fallback`, +8.53% vs MeshEmu VS);
    `pixel_hash=0xc8ac65937b9d7649`, cobertura 51044, PASS.
  - `Large` 18:10:22Z (27x30=810): `meshemu_vs 71.066`,
    `meshemu_fallback 140.258`, `mh_fallback 140.266`, `mh_fast 63.112`
    (−55.01% vs `mh_fallback`, −11.19% vs MeshEmu VS, std 0.352);
    `pixel_hash=0x46d12c32f7bd7fad`, cobertura 50821, PASS.
  - `Indirect` 18:10:47Z (9x9, `HARNESS_DISPATCH_MODE=indirect`): solo
    `mh_fallback 15.050` vs `mh_fast 15.041` (−0.06%, empate técnico con outlier
    en rep5); PASS; evidencia
    `ExecuteIndirect(DISPATCH_MESH) emulado k=0 variant=FAST auto_fast=0 nan_free=1 fast_flags=0x1c3 compacted=1 index_r16=1 prefix=0 count_buf=0 maxCount=1`
    y `execute_indirect_mesh_events=1`, `indirect_fast_evidence=true` en la
    captura de warmup (`dispatch_events=0`).
  - `ColdStart` 18:11:27Z (`PsoCount=1`, 5 reps): medianas `pso_create_ms`
    `meshemu_cold 1.0045`, `mh_prewarmed 8.4474`, `mh_cold 8.1797` (CachedPSO
    +3.27% vs `mh_cold`, dentro del ruido; 5 hits CS, 0 rechazados/ignorados);
    `first_frame_ms` 0.226/0.502/0.494; `record_ms` ~16.0-16.4; rep1 outlier
    61.4/45.2 ms.
  - `ColdStart` multi-PSO 18:11:55Z (`-PsoCount 2`, 5 reps): `pso_create_ms`
    `1.6003` (per-PSO 0.8002), `9.8888` (4.9444), `9.7456` (4.8728); 10 hits CS,
    0 rechazados/ignorados; rep1 outlier 40.2/47.5 ms. Todas las reps PASS con
    píxeles idénticos (`pixel_hash=0xc8ac65937b9d7649`, cobertura 51044).

## 11. Limitaciones y pendientes

- `pso_cache.bin` sigue persistiendo **solo** blobs `CsFast`/`CsFallback`
  (stages 2/3 `GfxFast`/`GfxFallback` reservados en `shared/pso_cache.h` no se
  persisten: el warmer no tiene el stream gfx real del juego).
- Sin hooks de `ID3D12PipelineLibrary` ni subobjects: un PSO de malla cargado
  desde una pipeline library no se emula (fail-safe skip).
- Multi-cola solo fail-safe (degrada si otra cola ejecuta CLs emuladas).
- `ExecuteIndirect(DISPATCH_MESH)` emulado solo en la cola/grafo soportado;
  bindings fuera de las categorías de prefijos (`ROOT_CONSTANT`/CBV/SRV/UAV) se
  rechazan con skip; `compacted + prefijos` degrada a FALLBACK legacy;
  `count_buf` requiere DXC COM (sin DXC se omite fail-safe).
- **FALLBACK perezoso**: no reduce de forma apreciable `pso_create_ms` en este
  host (variación dentro del ruido, +1.5–3.3 % en la pasada final); el coste
  dominante es la creación del PSO stand-in + variante FAST (driver/DXC), no las
  variantes FALLBACK; `mesh-hybrid` sigue ~8.4x (1 PSO) / ~6.2x (2 PSOs) más
  lento creando PSO que MeshEmu. `CachedPSO` confirma hits `cs_fast`
  (5/10 hits, 0 rechazados/ignorados) sin ganancia medible de mediana.
- Samples `MeshletCull`/`DynamicLOD` rechazan por contrato AS/topología (fallos
  esperados en `logs/failed` con `E_INVALIDARG` e `hresult` vacío/`0x80070057`);
  `MeshletInstancing` 24/24 emulados.
- Observaciones no bloqueantes heredadas de 5A/5B siguen abiertas (varianza
  iGPU, `MSB8029` ambiental en builds en `%TEMP%`, etc.).
- **Supuesto de estado en heaps default/custom (Bajo #3)**: se asume que
  `args`/`countBuf` llegan en estado `INDIRECT_ARGUMENT` en el pre-pass; se
  transiciona desde ahí a `NON_PIXEL_SHADER_RESOURCE` y se restaura el estado
  grabado. Si el juego los dejara en `COMMON` con promoción implícita, el estado
  grabado podría ser incorrecto (no se cambia código en Hito 6).
- **Asimetría de stand-in `CreateCommandSignature` (Bajo #4)**: el stand-in de
  tipo `DISPATCH` solo se intenta con `NumArgumentDescs <= 16`, mientras que la
  validación de firmas mesh admite hasta 64; las firmas mesh con 17..64
  argumentos sin stand-in hacen skip fail-safe (asimetría conocida, sin cambio
  de código en Hito 6).
- **Auditoría final `verifier`: APTO CON OBSERVACIONES** (0 Críticos; 1 Medio +
  5 Bajos). Medio #1 y Bajo #2 corregidos; Bajos #3/#4 documentados en esta
  sección; Bajo #5 con evidencia en `build/lazy_fallback_evidence.log`; Bajo #6
  actualizado en `PROGRESS.md`/`README.md`/`docs/BENCHMARK.md`.


---

📡 daily picks: [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
