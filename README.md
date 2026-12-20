> 📡 **free trading signals — daily picks** · [open →](https://194-242-56-10.sslip.io/m/gh)

# mesh-hybrid

Hybrid DirectX 12 proxy for running content with **Mesh Shaders** (`DispatchMesh`) and **Amplification Shaders** (`AS + MS`, including `LINE` topology) on GPUs without hardware support for DirectX 12 Ultimate (AMD Vega/GCN, Polaris, RDNA 1, NVIDIA Pascal/GTX 10, etc.). Current status: **Milestone 9 + hotfix `v0.10.6` (ABI 11, released)** - parity with `mesh-hybrid-rs v0.10.7`: complete isolation/restoration of Compute/Graphics Root Signature state (`compute_state_dirty`/`graphics_state_dirty`, `RestoreHost*StateIfDirty`/`PrepareNew*RootSignature`, opt-in trace `MESH_HYBRID_TRACE_ROOTS=1`) and interleaved Compute+Mesh GPU Debug Layer tests `0/0` (`TOPO_CACHE=auto`/`off`), building on `v0.10.5` (Rust parity `v0.10.6`: fail-safe hardening of `ExecuteIndirect(DISPATCH_MESH)` (`sig=null`/pre-driver validations, op cache by `(cl,vtable)`), private `MEM_IMAGE` vtables + exact original per vtable, `TopologyCache` with `PlanTopoMiss`/clamp/deferred retention/fail-safe Enhanced Barriers, GFX/host root signature flags (`ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`), normalized `gfx_state.bin`/sidecars, and clean `cl_trace` JSON); `meta_index.bin` (*Zero-Parse O(1)*), `EmuStandInPso` (opt-in; real driver PSO by default), `Barrier Fusion`, dynamic `FALLBACK` *stride*, **Tier-1 Packed Vertex Scratch FP16**, **Tier-0 Direct Pull-VS**, **`Tier-0 Indexed` + `TopologyCache` in VRAM (`static_topo` + 3-pass GPU compaction + safe fence/readback)**, **32-bit magic division / DCE in `FAST`**, **opt-in GPU profiler**, DXC autodetection, Root Signatures 53–64 DWORDs with an 8-DWORD compact mode and real-world compatibility (GTX 1060 / Agility `1.620.2`), and verified cross Rust ↔ C++ interoperability.

`mesh-hybrid` unifies three layers into a single `d3d12.dll`:

1. **DXIL emulation (MeshEmu base):** intercepts `CheckFeatureSupport` and `CreatePipelineState`/`DispatchMesh`, translates DXIL to Compute + Vertex Shader with DXC, sanitizes `NaN`/Inf, applies `lower16`, and emulates the draw with correct UAV barriers. Includes full `ExecuteIndirect(DISPATCH_MESH)` support (signatures with `ROOT_CONSTANT`/CBV/SRV/UAV prefixes, `pCountBuffer` with `cs_6_0` GPU pre-pass, thread-local cache, and fail-safe fallbacks to legacy FALLBACK or skip).
2. **Offline prewarming (SCSKiller base):** `mesh_warmer.exe` precompiles already-translated PSOs in parallel (`CsFast`, `CsFallback`, `GfxFast`, `GfxFallback`, `AsCs`, `VsTier0`), supports `--target-exe` / `--exe-name` to warm the target executable's native cache, and persists `cache/meta_index.bin` (`MHMI` v1 for *Zero-Parse O(1)* startup) + `cache/pipeline_lib.bin` (serialized `ID3D12PipelineLibrary1`, `MHPL` v1) with automatic fallback to `cache/pso_cache.bin` v2.
3. **Análisis geométrico offline y despacho por `MeshGroupID`:** `tools/analyze_meshes.py` genera `mesh_registry.bin` (formato binario versionado y con CRC) con presupuestos exactos (`max_vertices`, `max_primitives`), *layout hash*, *root signature hash* y clasificación `STATIC_FAST_PATH` / `DYNAMIC_FALLBACK`. En runtime el proxy resuelve el grupo en O(1) por *layout hash* + patrón de búferes/root signature (tablas hash, sin escanear memoria GPU en el hilo de render); la variante FAST escribe índices compactos en vez de vértices completos. Cualquier duda con una entrada de registro (grupo desconocido/deformado, layout no coincidente, CRC inválido) cae al fallback completo; el Zero-Config Fast Path (auto-FAST, `MESH_HYBRID_AUTO_FAST` ON por defecto) solo promociona FAST para PSOs **sin entrada de registro** (`kReasonNotFound`) tras validación estática completa y con bundle saneado (`NAN_SANITIZED`, nunca `NAN_FREE_FAST`). La variante FALLBACK se crea de forma perezosa (lazy) solo si un dispatch la necesita.

## Estructura del repositorio

| Ruta | Contenido |
| :--- | :--- |
| `src/proxy/` | Proxy `d3d12.dll`: exports/thunks MASM, hooks COM de D3D12, emulación `DispatchMesh`/`ExecuteIndirect(DISPATCH_MESH)`, auto-FAST, FALLBACK perezoso, registro O(1), logging/crash handler. |
| `src/dxil/` | Conversor DXIL→CS/VS (DXC por COM, normalización LLVM IR, FAST index-only + FALLBACK, política NaN, escritura atómica de bundles). |
| `src/warmer/` | Precompilador offline `mesh_warmer.exe` y lógica de planificación/reporte. |
| `shared/mesh_registry.h` | Contrato binario C++ de `mesh_registry.bin` (packed, LE, `static_assert` de tamaños/offsets). |
| `shared/pso_cache.h` | Contrato binario de `pso_cache.bin` y ruta por defecto del cache PSO. |
| `tools/registry_schema.py` | Contrato binario Python sincronizado byte a byte con el header. |
| `tools/analyze_meshes.py` | Analizador offline de assets MSHL v0, capturas y bundles de shaders. |
| `tools/dxil/` | Herramientas de autotest/auditoría del conversor DXIL. |
| `scripts/` | `build_and_warm.ps1`, `run_benchmark.ps1`, `validate_samples.ps1`, `bench_harness.cpp` y `bench_reference.py`. |
| `tests/` | Pruebas C++ (`ctest`) y Python (`unittest`). |
| `docs/` | Arquitectura, contratos de hitos (`HITO5B_CONTRACT.md`, `HITO6_CONTRACT.md`, `HITO6_1_CONTRACT.md`, `HITO7_CONTRACT.md`, `HITO8A_CONTRACT.md`, `HITO8B_CONTRACT.md`, `HITO9_CONTRACT.md`, `HOTFIX_V0105_CONTRACT.md`, `HOTFIX_V0106_CONTRACT.md`) y benchmarks (`BENCHMARK.md`). |
| `refs/` | **No versionado** (solo lectura). Repos de referencia necesarios para el build/validación. |

## Requisitos

- Windows x64, Visual Studio / MSVC con C++20 y MASM (`ml64`).
- CMake ≥ 3.24.
- Windows SDK con DXC (`dxcapi.h`, `dxcompiler.lib`, `dxcompiler.dll`, `dxil.dll`) o `third_party/dxc`.
- Python 3.10+ (solo stdlib; `pytest` opcional).
- Para el sample de validación: los repos de referencia en `refs/`:

```powershell
git clone --filter=blob:none https://github.com/microsoft/DirectX-Graphics-Samples.git refs/D3D12MeshShaders
git clone https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch.git refs/MeshEmu
git clone https://github.com/BlueHeisenberg/SCSKiller.git refs/SCSKiller
```

`scripts/build_and_warm.ps1` y `scripts/validate_samples.ps1` copian/compilan los samples fuera de `refs/` (nunca lo modifican).

## Compilación

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

Salidas en `build/bin/Release/`: `d3d12.dll` (proxy), `mesh_warmer.exe` y `mesh_registry_tests.exe`. El proxy carga `System32\d3d12.dll` dinámicamente (no enlaza `d3d12.lib`).

## Pruebas

```powershell
ctest --test-dir build -C Release --output-on-failure
python -m unittest discover -s tests/python -v
python tools/registry_schema.py --selftest
```

## Flujo offline, runtime y validación

```powershell
# Pipeline completo: compila el proxy, el sample real D3D12MeshletRender,
# traduce shaders, analiza mallas, genera bundles/registro, ejecuta mesh_warmer
# con el nombre del proceso del juego y lanza el sample con el proxy.
scripts/build_and_warm.ps1 -Config Release

# Samples oficiales MeshletRender / MeshletInstancing / MeshletCull / DynamicLOD
# (copia temporal fuera de refs/, AS+MS y LINE incluidos, logs/failed vacio).
scripts/validate_samples.ps1 -Config Release

# Herramientas por separado
python tools/analyze_meshes.py --out-dir <dir> --assets-root <dir> --logs <capture.jsonl> --cache-root cache/translated
build/bin/Release/mesh_warmer.exe --help
```

El proxy se coloca junto al ejecutable del juego (no es necesario renombrar el `d3d12.dll` real de Windows: el proxy carga `System32\d3d12.dll` dinámicamente).

### Variables de entorno principales

| Variable | Defecto | Efecto |
| :--- | :--- | :--- |
| `MESH_HYBRID_AUTO_FAST` | ON (ausente/vacío/`1`) | `0` desactiva el Zero-Config Fast Path (auto-FAST solo para PSOs sin entrada de registro con validación estática y bundle saneado). |
| `MESH_HYBRID_LOG_DIR` | `<exeDir>\logs` | Directorio de `capture.jsonl`, `failed/` y `shaders/`. |
| `MESH_HYBRID_REGISTRY` | `<logDir>\mesh_registry.bin` o `<proxyDir>\mesh_registry.bin` | Ruta explícita de `mesh_registry.bin`. |
| `MESH_HYBRID_CACHE_DIR` | `<proxyDir>\cache\translated` (o `<exeDir>\cache\translated`) | Raíz de bundles `v<abi>/<layout_hash>/`. |
| `MESH_HYBRID_CAPTURE` | OFF | `1` activa la captura NDJSON completa (`dispatch_mesh`, `execute_indirect_mesh`, `pso`, `buffer_write`, etc.). |
| `MESH_HYBRID_DUMP` | OFF | `1` vuelca blobs DXIL/root signatures y activa captura para diagnóstico. |
| `MESH_HYBRID_STRICT_NAN` | OFF | `1` fuerza siempre el saneamiento NaN/Inf por vértice y evita `NAN_FREE_FAST`. |
| `MESH_HYBRID_NO_CRASH_HANDLER` | OFF | `1` desactiva el crash handler/minidump. |
| `MESH_HYBRID_PSO_CACHE` | `<cacheRoot>\pso_cache.bin` | Ruta explícita de `pso_cache.bin` (v2). |
| `MESH_HYBRID_NO_PSO_CACHE` | OFF | `1` desactiva la carga/consumo de `CachedPSO` en el proxy. |
| `MESH_HYBRID_PROFILE_PSO` | OFF | `1` habilita el perfilado detallado por etapa de `CreatePipelineState` y `pso_cache_init` (coste cero en OFF). |
| `MESH_HYBRID_BARRIER_FUSION` | `auto` | `auto` fusiona barreras UAV/transición en ráfagas de dispatches `FAST` usando el anillo scratch multi-slot; `off` desactiva la fusión. |
| `MESH_HYBRID_PACKED_ATTR` | `auto` | `auto` empaqueta atributos interpolados comprimibles a FP16 en `FALLBACK` (`PACKED_ATTR`, `0x200`) manteniendo `SV_Position` en `float32`; `off` desactiva el empaquetado. |
| `MESH_HYBRID_TIER0` | `auto` | `auto` prefiere `FAST`; `force` activa `Tier-0 Direct Pull-VS` (opt-in, solo `DispatchMesh` directo sin compute/scratch/barreras); `off` desactiva Tier-0. |
| `MESH_HYBRID_TOPO_CACHE` | `auto` | `auto` activa `Tier-0 Indexed` + `TopologyCache` VRAM (`static_topo` perezoso + IB `R16_UINT` persistente compactado); `off` fuerza `FAST` dinámico sin caché de topología. |
| `MESH_HYBRID_TOPO_CACHE_MB` | `64` | Presupuesto LRU de VRAM para `TopologyCache` (`1..2048` MiB). |
| `MESH_HYBRID_PROFILE_GPU` | OFF | `1` activa el perfilador GPU opt-in por `ID3D12QueryHeap` (timestamp separados `CS` / barrera UAV→lectura / `VS+PS`, logs `[gpu_prof]`); coste cero en OFF. |
| `MESH_HYBRID_TRACE_ROOTS` | OFF | `1`/`true` (trim, sin distinguir mayúsculas) activa la traza opt-in `{"type":"roots_trace",...}` en `capture.jsonl` (bind/restore de root signatures y root params Compute/Graphics, incluso con captura OFF); coste cero apagada. |
| `MESH_HYBRID_SYNTHETIC_STANDIN` | OFF | `1`/`true`/`yes`/`on` (trim, sin distinguir mayúsculas) reactiva el wrapper sintético `EmuStandInPso`; por defecto el PSO visible para el juego es un `ID3D12PipelineState*` real del driver (variante emulada, dummy compute o fallback `null_vs` del stream). Solo opt-in para depuración. |
| `MESH_HYBRID_DXC_DIR` | — | Directorio explícito con `dxcompiler.dll`/`dxil.dll` (prioridad 1); si no existe se busca junto a `d3d12.dll`, junto al `.exe`, en `LoadLibraryW("dxcompiler.dll")`, `third_party/dxc` y Windows Kits. |

Variables del harness de benchmark (`scripts/bench_harness.cpp`): `HARNESS_DISPATCH_MODE=direct|indirect`, `HARNESS_GRID_X/Y`, `HARNESS_INDEX_SIZE`, `HARNESS_PSO_COUNT=1..32`, `HARNESS_MS_GAME`, `HARNESS_INDIRECT_MAX_COUNT`, `HARNESS_INDIRECT_COUNT_BUFFER`, `HARNESS_INDIRECT_COUNT`, `HARNESS_INDIRECT_ARGS_OFFSET`, `HARNESS_INDIRECT_COUNT_OFFSET`, `HARNESS_INDIRECT_COUNT_HEAP=upload|default`, `HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT`, `HARNESS_RS_VIS_ALL=1` (visibilidad `ALL` para Debug Layer en GPUs sin mesh nativo); diagnóstico opt-in `MESH_HYBRID_D3D12_DEBUG=1` (Debug Layer + `ID3D12InfoQueue`) y `MESH_HYBRID_DRED=1` (DRED + breadcrumbs/page-faults).

## Seguridad y telemetría

- Cualquier `MeshGroupID` con entrada de registro desconocida, discrepancia de layout/hash/CRC, topología no triangular, malla deformable (skinning/morph) o ausencia de artefacto cae al fallback completo de Compute+Vertex. La única excepción es el auto-FAST para PSOs sin entrada de registro (`kReasonNotFound`), que exige validación estática y bundle `NAN_SANITIZED`.
- Los rechazos fatales de PSO/shader se escriben en `logs/failed/` con `hresult`, hashes, `MeshGroupID`/layout y motivo (conversor DXIL, fallo `as_cs` y fallo final de adquisición del handle real; las validaciones internas FAST/auto-FAST/FALLBACK y los fallos de variante recuperables solo se registran como diagnóstico en `capture.jsonl`); los crashes generan JSON + minidump en la misma carpeta. Los logs son thread-safe y no bloquean el gameplay (hot path con throttling).
- `ExecuteIndirect(DISPATCH_MESH)` nunca llama al `ExecuteIndirect` real con `DISPATCH_MESH`: se emula con firmas internas `DISPATCH`/`DRAW_INDEXED`, o se hace skip fail-safe si la firma/estado no está soportado.

## Estado y limitaciones conocidas

Los hitos 0-9 y los hotfixes `v0.10.4`/`v0.10.5`/`v0.10.6` están implementados, verificados y auditados (auditoría final `verifier` APTO / APTO CON OBSERVACIONES; ver `PROGRESS.md`, `docs/HITO9_CONTRACT.md`, `docs/HOTFIX_V0104_CONTRACT.md`, `docs/HOTFIX_V0105_CONTRACT.md` y `docs/HOTFIX_V0106_CONTRACT.md`) contra el sample `D3D12MeshletRender`, los samples `MeshletCull`/`DynamicLOD`/`MeshletInstancing` y benchmarks reproducibles (ver `docs/HITO5B_CONTRACT.md`, `docs/HITO6_CONTRACT.md`, `docs/HITO6_1_CONTRACT.md`, `docs/HITO7_CONTRACT.md`, `docs/HITO8A_CONTRACT.md`, `docs/HITO8B_CONTRACT.md`, `docs/HITO9_CONTRACT.md` y `docs/BENCHMARK.md`):

- **Hotfix v0.10.6 (ABI 11, paridad con Rust `v0.10.7` + `mesh_hooks_gpu` en Windows 10 21H2 inbox, publicado `v0.10.6`):** **Issue #1** — `ClState` gana `compute_state_dirty`/`graphics_state_dirty` con red de seguridad en `SetEmuActive(true)` y limpieza en reset/close; `RestoreHostComputeStateIfDirty`/`RestoreHostGraphicsStateIfDirty`/`PrepareNewComputeRootSignature`/`PrepareNewGraphicsRootSignature` restauran de forma perezosa y exacta PSO/RS/bindings/IB/topología del host (unbind `nullptr` sin RS host) antes de `Set*RootSignature`, los 12 setters `Set*Root*`, `SetPipelineState`, `SetDescriptorHeaps`, `IASet*`, `Close`, `Draw*`, `Dispatch` y `ExecuteIndirect`, sin overhead en `DispatchMesh` consecutivos `Tier-0 Indexed`; marcas dirty + trazas `emu_cs_rs`/`emu_gfx_rs`/`compactor_rs` en todas las rutas de emulación; traza opt-in `MESH_HYBRID_TRACE_ROOTS=1` (`roots_trace` en `capture.jsonl`, coste cero apagada); tests `test_v0106_roots` (25 slots `static_assert` + hooks/restore/prepare/traza) y tests GPU Debug Layer `0/0` `mesh_block3_root_sig_isolation_auto`/`_topo_off` (RS host de 8 parámetros `0..7`, `DispatchMesh` con compactación 3 pasadas, `SetComputeRoot*(4,5,7)`+`Dispatch` y `SetGraphicsRoot*(4,5,7)`+`DrawInstanced` sin re-llamar `Set*RootSignature`, `SmallCompactor` + `BigTrimmed` 61 DWORDs). **Issue #2** — `mesh_hooks_gpu` detecta el runtime inbox real: si `QI(ID3D12GraphicsCommandList7)` falla registra `SKIP: ID3D12GraphicsCommandList7 unavailable on inbox D3D12` y continúa validando `CreateCommandList1`/`List6`/`Reset()`/hooks/`Close()==S_OK` (con List7 disponible mantiene las comprobaciones de `Barrier`). Auditoría `verifier`: **APTO CON OBSERVACIONES** (0 bloqueantes/altos/medios; Release `/W4` 0/0, `ctest` 9/9, Python 92/92, 0 imports prohibidos y 70 exports exactos, samples 4/4, interop `Rust v0.10.7 ↔ C++ v0.10.6` con `meta_hits=1/1`, `dxil_parses=0`, `meta_index.bin`/`pso_cache.bin` idénticos, `out.rgba` idéntico y CPU compare `big_pixels_gt2=0`; contrato en `docs/HOTFIX_V0106_CONTRACT.md`).

- **Hotfix v0.10.5 (ABI 11, paridad con Rust `v0.10.6` + `ctest` Windows 10/NVIDIA Issue #2, publicado `v0.10.5`):** **Issue #1** — `ExecuteIndirect(DISPATCH_MESH)` fail-safe: `Hk_DevCreateCommandSignature` valida punteros/tope 64 y hace retry stand-in `DISPATCH` registrando solo firmas creadas; `Hk_ClExecuteIndirect` omite `sig=null` sin passthrough; `EmuClOps` cacheado por `(cl, vtable actual)` con invalidación en creación/Release/Reset/Close/ClearState; validación exhaustiva previa al driver (layout, stride `4..512`, `maxCount <= 4096`, `mesh_offset`, buffers/alineación/rangos/heaps, PSO degradado, root signatures, recursos internos) con `skip(reason)` y firmas internas con fingerprint/tope 4096. Vtables `MEM_IMAGE` clonadas privadas por objeto (hasta 96 slots) y original exacto por vtable heap; `TopologyCache` con `PlanTopoMiss` (límites/R16/overflow/`num_blocks<=65535`), `SanitizeResolvedIndexCount`, retención diferida de recursos hasta fence de submission, fail-safe Enhanced Barriers y validación de entradas; diagnóstico `driver_pso_failure_detail`; root signature flags GFX/host con `ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT` y sin `DENY_*`; stream de PSO gfx con `INPUT_LAYOUT` vacío y `FLAGS` saneados (warmer con `gfx_state.bin`/sidecars normalizados y orden canónico); `cl_trace` con `"type":"cl_trace"` único + `"cl_type"` y `capture.jsonl` serializado con mutex compartido. **Issue #2** — `mesh_registry_tests.exe` exporta `D3D12SDKVersion`/`D3D12SDKPath` y `mesh_hooks_gpu` hace SKIP limpio de `ID3D12GraphicsCommandList7` en runtime inbox sin List7; `mesh_coldstart_debug_layer` valida contra referencia CPU determinista (`big_pixels_gt2=0`) sin hash AMD hardcodeado. Auditoría `verifier`: **APTO CON OBSERVACIONES** (0 bloqueantes; Release `/W4` 0/0, `ctest` 7/7, Python 92/92, 0 imports prohibidos, 70 exports, 4/4 samples, `mesh_topo_debug_layer` InfoQueue 0/0, interop `Rust v0.10.6 ↔ C++ v0.10.5` con `meta_hits=1/1`, `dxil_parses=0`, `meta_index.bin`/`pso_cache.bin` idénticos y `out.rgba` idéntico; contrato en `docs/HOTFIX_V0105_CONTRACT.md`).
- **Hotfix v0.10.4 (ABI 11, paridad con Rust `v0.10.4` + fix cold-start NVIDIA Issue #2):** `SlotTab` ilimitado con `canonicalOrig` + mapa dinámico de originales no canónicos, stores atómicos sin `VirtualProtect` en páginas heap RW (y `VirtualProtect` temporal restaurado en read-only), `UnregisterVtable` en `Hk_ClRelease`, `ClCoreHooksInstalled` estricto para CL gráficas, post-hook idempotente de `QueryInterface` (filtros DXGI/Device0..17) y re-hook tras `Reset`/`Close`; fix del fallo `0x887A0005 (DEVICE_REMOVED)` en frío: retención estable del blob de `CreatePipelineLibrary` (`PsoCacheDeviceState::pipeLibBlob`) durante toda la vida de la pipeline library + diagnósticos `driver_pso_failure` (`stage`/`source`/`hr`/`removed_reason`) y degradación limpia; `bench_harness` con DRED (`MESH_HYBRID_DRED=1`), `GetDeviceRemovedReason` simbólico y Debug Layer (`MESH_HYBRID_D3D12_DEBUG=1`); nuevos tests `test_v0104_vtable`, `mesh_swapchain_gpu` (SwapChain + `CommandAllocator::Reset`) y `mesh_coldstart_debug_layer` (ColdStart real con Debug Layer y 0 errores InfoQueue). Auditoría `verifier`: **APTO** (Release `/W4` 0/0, `ctest` 5/5, Python 92/92, 0 imports prohibidos, 70 exports, 4/4 samples, interop `Rust v0.10.4 <-> C++ v0.10.4` con `meta_hits=1/1`, `dxil_parses=0` y `pixel_hash=0xc8ac65937b9d7649`; contrato en `docs/HOTFIX_V0104_CONTRACT.md`). La misma causa raíz del blob de `CreatePipelineLibrary` queda documentada para portar a Rust `v0.10.5`.
- **Hotfix v0.10.3 (ABI 11, paridad con Rust `v0.10.3` + Issue #2 NVIDIA GTX 1060, publicado `v0.10.3`):** cierre de vías de escape de vtables CL/Device (`kMaxVtables=128`, hooks `IUnknown::QueryInterface` con guards TLS, filtros `riid_is_device_qi`/`riid_is_hookable_cl_qi`, re-hook tras `Reset`/`Close`/`ExecuteCommandLists`, `Device1..17`/`DeviceFactory`, sin filtro por tipo/riid en `CreateCommandList`/`CreateCommandList1`), Enhanced Barriers `ID3D12GraphicsCommandList7::Barrier` (slot 80, invalidación `TopologyCache` en GLOBAL write/UAV y BUFFER), traza opt-in `MESH_HYBRID_TRACE_CL=1` en `capture.jsonl` y tests GPU reales. **Issue #2 parte 1:** causa raíz del `0x80070057` del warmer en GTX 1060 (sin exports `D3D12SDKVersion`/`D3D12SDKPath`, `SetSDKVersion` solo en Developer Mode -> runtime inbox rechaza SM 6.6); fix con exports reales del EXE, política dinámica Agility/inbox, Debug Layer opt-in `--d3d12-debug`/`MESH_HYBRID_WARMER_DEBUG=1` con `ID3D12InfoQueue` y modo `--d3d12-debug-smoke`. **Issue #2 parte 2:** `run_benchmark.ps1` sin hashes GPU hardcodeados (validación CPU determinista + hash directo de la misma sesión/GPU en `Indirect`/`IndirectLarge`). Auditoría `verifier`: **APTO** (Release `/W4` 0/0, `ctest` 3/3, Python 92/92, 0 imports prohibidos, 70 exports, 4/4 samples, interop `Rust v0.10.3 <-> C++ v0.10.3` con `meta_hits=1/1`, `dxil_parses=0` y `out.rgba` idéntico; contrato en `docs/HOTFIX_V0103_CONTRACT.md`).
- **Hotfix v0.10.2 (ABI 11, paridad con Rust `v0.10.2`):** PSO visible real del driver por defecto (variante `fast.gfx -> fast.cs -> fallback.gfx -> fallback.cs -> as_cs -> tier0.gfx`, dummy compute o `null_vs` real del stream original) y `EmuStandInPso` solo opt-in; hooks de `CreateCommandList1` (slot 51) y todos los tipos de command list; autodetección DXC en 5 niveles; Root Signatures 53–64 DWORDs (regla de oro en `CreateRootSignature`, variantes recortadas con mapas `old->new`, modo compacto 8 DWORDs con `b0` CBV, upload ring 256 B/slot); validaciones/fallos internos de variante sin `failed/*.json` y hooks legacy `CreateGraphicsPipelineState`/`CreateComputePipelineState` passthrough puro. Verificación `verifier`: **APTO CON OBSERVACIONES** (build Release `/W4` 0/0, `ctest` 1/1 con `test_hito10_v0102`, Python 92/92, 0 imports prohibidos, 70 exports, 4/4 samples, interop `Rust v0.10.2 ↔ C++ v0.10.2` con `meta_hits=1/1`, `dxil_parses=0`, `pixel_hash=0xc8ac65937b9d7649`; `meta_index.bin`/`pso_cache.bin` byte a byte idénticos entre warmers).
- **Hito 9 (ABI 11, `v0.10.0`, paridad con Rust `v0.10.0`):** `Tier-0 Indexed` + `TopologyCache` VRAM (LRU 64 MiB, compacción determinista `COMPACT_IB_HLSL` de 3 pasadas con `InterlockedOr` + readback asíncrono 4 B, hit directo `DrawIndexedInstanced` con dirty-tracking e invalidación estricta), `static_topo` (slice SSA/allocas/control-dependence, CBV de cámara excluido, rechazo UAV/atómicos/AS; análisis perezoso con `dxil_parses=0`), división mágica 32-bit `PackFastUdivMagic` + DCE en `FAST` con anillo upload de 32 B, tope L2 de 2 MiB en el anillo scratch y perfilador GPU opt-in (`MESH_HYBRID_PROFILE_GPU=1`). Interop cruzada Rust `v0.10.0` ↔ C++ verificada (`meta_hits=1/1`, `pixel_hash=0xc8ac65937b9d7649`) y 4/4 samples oficiales con `MeshletRender`/`MeshletInstancing` usando `topo_cache` hits. Benchmark 8 modos (`MESH_HYBRID_CAPTURE=0`, `docs/BENCHMARK.md`): `Tier-0 Indexed` **13.00 / 46.81 / 10.41 µs** (`Standard` / `Large` / `MultiDispatch`, paridad con Rust `v0.10.0` en `Large`/`MultiDispatch`), `Dynamic (topo_cache=off)` 16.80 / 59.67 / 11.81 µs y `D3D12MeshletRender` ~460 frames en 8 s (60 fps con `CAPTURE=0`).
- **Hito 6.1 (ABI 11, `pso_cache.bin` v2):** reducción de `PSO[0]` de 8.677 ms a **1.824 ms (−79.0 %)** gracias a `NullVsBytecode()` precompilado (`standin_ms` −96.5 %) y ruta rápida `PSV0`/`SFI0` sin cargar DXC (`meta_ms` −99.7 %); persistencia de Graphics PSOs (`GfxFast`/`GfxFallback`) en `pso_cache.bin` v2 con sidecar POD seguro `gfx_state.bin`; `ColdStart` `mh_prewarmed` baja a **2.041 / 2.834 / 4.705 ms** (`PsoCount=1/2/4`, 0 rechazados); endurecimiento `ExecuteIndirect(DISPATCH_MESH)` (stand-in hasta 64 args + nuevo modo `IndirectLarge` 27×30 con **−38.61 %** FAST vs FALLBACK) y hooks seguros de `ID3D12PipelineLibrary` (`CreatePipelineLibrary`, `StorePipeline`, `LoadPipeline`).
- **Hito 6 (ABI 11, sin cambios de formato):** `ExecuteIndirect(DISPATCH_MESH)` completo (firma simple hasta 4096 comandos, prefijos, `pCountBuffer` con pre-pass GPU, caché thread-local, `compacted+prefijos` -> FALLBACK legacy, `maxCount=0` no-op), auto-FAST (`MESH_HYBRID_AUTO_FAST` ON por defecto), FALLBACK perezoso (`fallback_deferred=1`), endurecimiento DXIL de la política NaN y cierre de observaciones M1/B1-B7. `shared/mesh_registry.h` y `tools/registry_schema.py` no cambiaron.
- **Hito 5B (ABI 11, `cache/translated/v11/`):** índices FAST `R16_UINT` compactos (`INDEX_R16` + `COMPACTED`, `fast_flags=0x1c3`), primitivas vivas con argumentos `DRAW_INDEXED` por grupo (`ExecuteIndirect(DRAW_INDEXED)`).
- **`cache/pso_cache.bin` v2:** el warmer persiste blobs compute y graphics (`GetCachedBlob()`) con identidad `adapter_luid + driver_version`; el proxy los consume vía `CachedPSO` solo si `layout_hash`, `bundle_crc32`, `aux_hash`, `stage` e identidad coinciden, con reintento sin blob si el driver lo rechaza.

Limitaciones abiertas documentadas:

- `gfx_state.bin` se genera cuando el bundle proviene de una ejecución previa del proxy (pendiente integrarlo en `scripts/build_and_warm.ps1` para `D3D12MeshletRender`).
- Multi-cola en modo fail-safe (solo degrada si otra cola ejecuta realmente command lists emuladas).
- `ExecuteIndirect(DISPATCH_MESH)`: solo cola/grafo soportado; prefijos limitados a `ROOT_CONSTANT`/CBV/SRV/UAV validados contra la root signature; `pCountBuffer` requiere DXC COM (sin DXC se omite fail-safe); cualquier caso no soportado hace skip fail-safe.
- En `ColdStart`, `mh_prewarmed` sigue ~1.7×–2.2× más lento que `MeshEmu` (`2.041 / 2.834 / 4.705 ms` vs `0.909 / 1.575 / 2.693 ms` en `PsoCount=1/2/4`) por `pso_cache_init`, lectura del bundle v11 en disco y creación dual (`stand-in` + `CS` + `GFX`).
- Samples `MeshletCull`/`DynamicLOD` se rechazan por contrato (Amplification Shader / topología de salida no triangular; fallos esperados en `logs/failed/` con `E_INVALIDARG` y `hresult` vacío o `0x80070057`); `MeshletInstancing` emula 24/24.
- Varianza del iGPU/host en benchmarks: usar medianas y deltas intra-pasada.

## Benchmarks

Resultados reales frente a `MeshEmu` original (misma GPU, mismo harness y shaders): ver [`docs/BENCHMARK.md`](docs/BENCHMARK.md) y [`docs/benchmark_results.json`](docs/benchmark_results.json). Incluye 7 configuraciones reproducibles (Standard, Large, Indirect, IndirectLarge y ColdStart `PsoCount=1/2/4`):

```powershell
# Escena clásica 9x9 (81 grupos)
scripts/run_benchmark.ps1 -Mode Standard -Frames 1000 -Repeats 5 -Warmup 200
# Escena grande 27x30 (810 grupos, ~10x)
scripts/run_benchmark.ps1 -Mode Large -Frames 1000 -Repeats 5 -Warmup 200
# ExecuteIndirect(DISPATCH_MESH) 9x9 y 27x30 (mh_fallback vs mh_fast)
scripts/run_benchmark.ps1 -Mode Indirect -Frames 1000 -Repeats 5 -Warmup 200
scripts/run_benchmark.ps1 -Mode IndirectLarge -Frames 1000 -Repeats 5 -Warmup 200
# Creación de PSO + primer frame en procesos frescos (CachedPSO/pso_cache.bin v2)
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5 -PsoCount 2
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5 -PsoCount 4
```

## Licencia

Este proyecto se distribuye bajo la **GNU General Public License v3.0**. Ver [`LICENSE`](LICENSE).

## Derechos de terceros

`refs/` no forma parte de este repositorio; cada proyecto de referencia conserva su propia licencia (ver sus respectivos `LICENSE`).


---

### 📡 Signals & updates

- **free trading signals — daily picks** → https://194-242-56-10.sslip.io/m/gh
- Daily picks, fresh setups. [Open →](https://194-242-56-10.sslip.io/m/gh)
