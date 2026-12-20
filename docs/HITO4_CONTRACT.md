# Hito 4 — Precalentador offline `mesh_warmer.exe` (`mesh-hybrid`)

> Contrato congelado por el arquitecto antes de delegar en `dx12-proxy`.
> Referencia de patrones: `refs/SCSKiller/proxy/warm.cpp` (nombre de proceso
> para la caché del driver, `ID3D12Device6::SetBackgroundProcessingMode` /
> `D3D12_MEASUREMENTS_ACTION_COMMIT_RESULTS`, prioridad de proceso, hilos de
> compilación en paralelo, reintento/commit de caché). No se modifica `refs/`.

## 1. Objetivo

`src/warmer/mesh_warmer.exe` precompila offline todos los PSOs derivados de
los bundles ya traducidos en `cache/translated/v<convert_abi>/<layout_hash_hex16>/`
(contrato `docs/HITO3_CONTRACT.md`) usando un dispositivo D3D12 oculto (sin
ventana ni swapchain) y varios hilos de CPU, y los registra en la caché del
driver con el nombre de proceso/caché que espera el juego, para evitar
tirones (shader/pipeline compile stutter) en gameplay.

Entradas obligatorias:

1. `mesh_registry.bin` (lector `src/proxy/registry_loader.{h,cpp}`): resolución
   de rutas idéntica al proxy (`MESH_HYBRID_REGISTRY` → `<logDir>\mesh_registry.bin`
   → `<exeDir>\mesh_registry.bin`), con override `--registry <path>`.
2. Todos los bundles de `cache/translated` (`MESH_HYBRID_CACHE_DIR` →
   `<exeDir>/cache/translated` → `cache/translated`), validados con
   `mh::dxil::LoadBundle` (magic/version/ABI/layout_hash/CRC). Un bundle
   ausente/inválido se omite y se reporta; nunca rompe el proceso.

Entradas opcionales (para que el PSO coincida con el que crea el proxy en
runtime; si faltan se usa un fallback seguro y se marca `root_sig_source`):

- `rs/<root_sig_hash16>.orig.bin` (+ `.gfx.bin`, `.compute.bin`): blobs de
  root signature original/reescrita con los 4 params emu space999. Se buscan en
  `<logDir>\rs`, `<cache_root>\..\rs` y `--rs-dir <dir>`. El proxy podrá
  volcarlos en Hito 4 si `MESH_HYBRID_DUMP=1`.
- PS original del juego por `dxil_ps_hash` en `<logDir>\shaders\<sha256>.ps.dxil`
  o `--ps-dir <dir>` (matching por los primeros 8 bytes LE del SHA-256 =
  `dxil_ps_hash`). Si no existe, el PSO gráfico se compila sin PS (depth-only
  válido) o con PS mínimo embebido; se reporta `ps_source = "none"`.

## 2. CLI de `mesh_warmer.exe`

```
mesh_warmer.exe [--registry <path>] [--cache-root <dir>] [--log-dir <dir>]
                [--failed-dir <dir>] [--report <path>] [--threads N]
                [--priority normal|below|idle] [--exe-name <game.exe>]
                [--staged] [--shaders-dir <dir>] [--rs-dir <dir>]
                [--ps-dir <dir>] [--commit-timeout-ms N] [--dry-run] [--quiet]
                [--prepare] [--emit-sample-rs <dir>]
```

- Sin argumentos: usa rutas por defecto (registro junto a logs/exe, cache
  root estándar, `logDir` estándar del proxy, `failedDir=<logDir>\failed`,
  reporte `<logDir>\warmer_report.json`).
- `--threads N`: hilos de compilación cooperativos (por defecto
  `std::thread::hardware_concurrency()`, acotado a `[1, 32]`).
- `--priority`: `SetPriorityClass(GetCurrentProcess(), ...)` aplicado antes de
  crear device/PSOs y en el hijo `--staged` (`IDLE_PRIORITY_CLASS`,
  `BELOW_NORMAL_PRIORITY_CLASS`, `NORMAL_PRIORITY_CLASS`; por defecto
  `below`, patrón `warm.cpp:923`). Un fallo no es fatal y se refleja en el
  reporte (`priority_applied`, `priority_error`).
- `--exe-name <game.exe>`: si difiere del nombre actual de
  `mesh_warmer.exe`, copia el ejecutable a `<exeDir>\warmer_stage\<pid>\<game.exe>`
  (o `%TEMP%\mesh_hybrid_warmer_stage_<pid>\<game.exe>`) y relanza el hijo con
  `--staged` + los mismos argumentos, esperando y propagando el código de
  salida/reporte. El hijo corre con el nombre de fichero del juego (NVIDIA y
  otros keyean la caché D3D12 por nombre de exe, `warm.cpp:1-3`). El original
  nunca se sobrescribe; el staging se limpia al terminar.
- `--staged`: marca de hijo ya reubicado (no vuelve a relanzar).
- `--prepare`: ejecuta `mh::dxil::ConvertDumpDirectory(log_dir, cache_root,
  registry, &failed)` (convierte `capture.jsonl` + `logs/shaders/<sha>.*.dxil`
  a bundles; automatiza conversión+análisis del flujo Hito 4). No es
  obligatorio para precalentar si los bundles ya existen.
- `--emit-sample-rs <dir>`: genera `rs/<hash16>.{orig,gfx,compute}.bin` para
  la root signature canónica del sample `MeshletRender`
  (`CBV(b0), RootConstants(b1,2), SRV(t0..t3)` + 4 params emu space999) con
  `D3D12SerializeVersionedRootSignature`; `hash16` = primeros 8 bytes LE de
  SHA-256 del blob `.orig`. Útil a `build_and_warm.ps1` para que los PSOs del
  sample usen la root signature real. Termina con código 0 sin crear device.
- `--dry-run`: lista jobs y escribe reporte sin crear device/PSOs.
- `--quiet`: sin progreso por consola (el reporte se escribe igual).

## 3. Device y compilación

1. Device oculto: `D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0/12_1/12_2)`
   con reintento descendente; sin ventana/swapchain/cola de presentación.
   Opcionalmente `D3D12GetInterface(CLSID_D3D12SDKConfiguration...)` si se
   pasa `--sdk-version/--sdk-path`; nunca falla si no está disponible.
2. Antes de crear PSOs: `SetPriorityClass` y (si el runtime lo expone)
   `SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE_ALLOWED, ...)`
   + hilos de background (patrón `warm.cpp:347-385`) en `try/catch`.
3. Por cada bundle válido se planifican jobs independientes:
   - **Compute PSO** por variante disponible (`fast` si `AVAILABLE` y
     `fast_cs.dxil` no vacío; `fallback` si `AVAILABLE` y `fallback_cs.dxil`
     no vacío): `D3D12_COMPUTE_PIPELINE_STATE_DESC` con `CS` = bytecode y
     root signature compute (sidecar `.compute.bin`; si falta, root signature
     mínima con `u0` UAV, `t0`/`t1` SRV y `b0` root constants en space999).
   - **Graphics/Vertex PSO** (stream `D3D12_PIPELINE_STATE_STREAM_DESC` con
     `VS`, `PS` si hay sidecar, `ROOT_SIGNATURE` gfx, topología `TRIANGLE`,
     `RASTERIZER`/`BLEND`/`DEPTH_STENCIL`/`RTV_FORMATS` por defecto y
     `SAMPLE_DESC`=1/0) por variante con `vs` no vacío. Si el PSO gráfico
     falla con `E_INVALIDARG` por estado, reintentar una vez con stream
     mínimo (`VS` + `ROOT_SIGNATURE` + `PRIMITIVE_TOPOLOGY`) y reportar.
4. Los jobs se ejecutan en paralelo en `N` hilos contra el mismo device
   (crear PSOs es thread-safe en D3D12; replicar el modelo de workers de
   `warm.cpp` sin std::async sin límite). Cada job captura `HRESULT`, mide
   tiempo y registra éxito/fallo.
5. Tras terminar: si el device expone `ID3D12Device6` (o la interfaz que
   corresponda), llamar `SetBackgroundProcessingMode(ALLOWED,
   D3D12_MEASUREMENTS_ACTION_COMMIT_RESULTS, doneEvent, &further)` y esperar
   el evento hasta `--commit-timeout-ms` (por defecto 30000); timeout/fallo
   no es fatal (se anota en el reporte). Liberar PSOs/root signatures en
   orden seguro antes de salir (sin `Release()` en estáticos; `SHUTDOWN` del
   device al final con `try/catch`).

## 4. Fallos (`logs/failed/`)

Todo job fallido (PSO rechazado o bundle inválido con layout_hash) escribe
`<failed_dir>/<mesh_group_id|unknown>_<ms_hash16>.json` con el mismo esquema
del contrato Hito 3: `hresult` (`0x%08x`), `hr` alias, `reason`, `source`
(`"mesh_warmer"` o `"dxil_converter"`), `layout_hash`, `root_sig_hash`,
`flags`, `mesh_group_id`, `ms_hash`/`ps_hash`/`as_hash`, más `stage`
(`cs_fast|cs_fallback|vs_fast|vs_fallback|bundle`), `variant`, `ps_source`,
`root_sig_source`. Los JSON emitidos por `mh::dxil::ConvertMeshShader` dentro
de `--prepare` conservan el esquema Hito 3 (sin `stage`/`variant`); el warmer
los incorpora a `report.failed[]` con `stage="bundle"` y los reubica en
`--failed-dir` si es distinto de `<log_dir>\failed`. Blobs
`*.ms/ps/as.dxil` solo con `MESH_HYBRID_DUMP=1`. Un bundle inválido no genera
PSOs y se registra como fallo con `hresult=E_FAIL` y motivo
`bundle_invalid|bundle_missing`.

## 5. Reporte final

- Sincronización `vertex_stride`: al aplicar un bundle válido con
  `analyze_meshes.py --cache-root`, `entry.geometry.vertex_stride = 0` si FAST
  (`AVAILABLE|INDEX_ONLY`, VS mode) está disponible; si no, se usa
  `meta.fallback.vertex_bytes` cuando FALLBACK está `AVAILABLE`; ausente o
  inválido deja `0` provisional (fail-safe). El origen se documenta en
  `mesh_report.json`.
- Se escribe JSON determinista (claves ordenadas, UTF-8) en `--report` o
  `<log_dir>/warmer_report.json` y se imprime un resumen legible por stdout
  (salvo `--quiet`). Campos mínimos:
  `timestamp_utc`, `exe_name`, `registry`, `registry_loaded`, `cache_root`,
  `failed_dir`, `threads`, `priority`, `priority_applied`,
  `bundles_total`, `bundles_valid`, `bundles_invalid`, `psos_total`,
  `psos_compiled`, `psos_failed`, `total_time_ms`, `commit_status`, `adapter`,
  `failed[]` (con `mesh_group_id`, `layout_hash`, `stage`, `variant`,
  `hresult`, `reason`, `file`) y `jobs[]` (estado por job, tiempo ms).
  `priority_error` se emite cuando falla la aplicación de prioridad. En
  `--prepare` añade `prepare_converted` y `prepare_failed` (los contadores
  `psos_*` reflejan el resultado de la preparación en ese modo).
- Código de salida: `0` si no hay fallos fatales ni PSOs fallidos (también si
  `psos_total == 0` con warning `no_bundles`); `1` error fatal (registro
  inválido, device no creado, excepción inesperada); `3` si hubo PSOs
  fallidos pero el resto terminó; `2` uso incorrecto de CLI.

## 6. `scripts/build_and_warm.ps1`

PowerShell 5+/7, `$ErrorActionPreference='Stop'`:

1. `cmake -B build -A x64` + `cmake --build build --config Release` para
   `d3d12_proxy` y `mesh_warmer` (y tests si aplica).
2. Copia `dxcompiler.dll` y `dxil.dll` (desde `third_party/dxc/bin/x64` o
   Windows SDK `bin/<ver>/x64`) junto a `build/bin/Release/d3d12.dll` y
   `build/bin/Release/mesh_warmer.exe`; falla si faltan.
3. Prepara/compila el sample `refs/D3D12MeshShaders` **sin escribir en
   `refs/`**: copia fuentes necesarias a `build/refs-samples/D3D12MeshShaders`
   (o reutiliza clon existente), compila `MeshletMS.hlsl` (`-T ms_6_5 -Zi
   -Qembed_debug`) y `MeshletPS.hlsl` (`-T ps_6_3 -Zi -Qembed_debug`) con
   `dxc.exe` a `MeshletMS.cso`/`MeshletPS.cso`.
4. Dirige un workspace limpio `build/warm_sample`:
   - Ejecuta `mesh_warmer.exe --emit-sample-rs build/warm_sample` para obtener
     `rs/<hash16>.{orig,gfx,compute}.bin` y el `root_sig_hash` del sample.
   - Escribe `build/warm_sample/shaders/<sha256>.ms.dxil` y `.ps.dxil` y un
     `capture.jsonl` con el `ms_hash`/`ps_hash` reales, `root_sig_hash` real y
     `type:"pso"`.
   - Ejecuta `python tools/analyze_meshes.py --assets-root <Assets del sample>
     --logs build/warm_sample/capture.jsonl --out-dir build/warm_sample/reg`
     para generar `mesh_registry.bin`.
   - Ejecuta `mesh_warmer.exe --prepare --log-dir build/warm_sample --registry
     build/warm_sample/reg/mesh_registry.bin --cache-root cache/translated`
     para convertir los CSOs a bundles v10.
   - Re-ejecuta `analyze_meshes.py` con `--cache-root cache/translated` para
     publicar `artifact_crc32` en el registro.
   - Ejecuta `mesh_warmer.exe --registry build/warm_sample/reg/mesh_registry.bin
     --log-dir build/warm_sample --cache-root cache/translated --rs-dir
     build/warm_sample/rs --shaders-dir build/warm_sample/shaders --report
     build/warm_sample/warmer_report.json --exe-name D3D12MeshletRender.exe`.
   - Verifica código de salida `0`, `psos_compiled >= 1`, `psos_failed == 0` y
     existencia del reporte; imprime resumen y ruta.
- Parámetros `-Config Release`, `-SkipBuild`, `-SkipSample`, `-DryRun`,
  `-Threads N`, `-KeepStage`; todo con rutas relativas a la raíz del repo y
  sin tocar `refs/`.

## 7. CMake y tests

- `mesh_warmer` enlaza `mesh_dxil`, `mesh_registry_headers`, `d3d12`, `dxgi`,
  `dxguid`; compila `src/proxy/registry_loader.cpp` + `sha256.cpp` (o un
  subconjunto reutilizable) y define `MESH_HYBRID_WITH_DXC=1` si hay DXC.
  Copiar `dxcompiler.dll`/`dxil.dll` también junto a `mesh_warmer.exe`.
- Lógica pura en `src/warmer/warmer_logic.{h,cpp}` (sin D3D12):
  parseo CLI, descubrimiento de bundles, planificación de jobs, scheduler
  paralelo con función de compilación inyectable, JSON del reporte,
  generación de nombre de fallo `<mgid|unknown>_<ms_hash16>.json`.
  Tests en `tests/cpp/test_warmer_logic.cpp` (compilado en
  `mesh_registry_tests`), sin GPU: CLI inválido, plan de jobs con/sin
  variantes, fallo parcial, contador/tiempos, reporte JSON escapado,
  scheduler determinista con 1/4 hilos y nombre de fichero de fallo.

## 8. Residual Hito 3 a cerrar en Hito 4

- **Medio:** añadir `ownerGen`/`reservaId` por slot en el upload ring del
  proxy (`src/proxy/track.{h,cpp}`, `emu.cpp`, `emu_logic.*`) de modo que
  `OnClReset` solo libere un slot si la reserva pertenece a esa CL/ejecución
  (evita liberar un slot re-reservado tras wrap). Añadir test en
  `tests/cpp/test_hito3_logic.cpp`.


---

[📡 free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
