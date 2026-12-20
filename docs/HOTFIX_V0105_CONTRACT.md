# Hotfix `v0.10.5` — Issue #1 (`ExecuteIndirect`/`TopologyCache`/`cl_trace`) + Issue #2 (`ctest` Windows 10 + NVIDIA)

- **Rama:** `fix/v0.10.5-execute-indirect-topo-and-ctest` → `master` (base `f788cd1`, `v0.10.4`); **publicado `v0.10.5` (Release 13, 23/12/2026)**.
- **Paridad de referencia:** `refs/mesh-hybrid-rs` `v0.10.6` (commit `4b7c938`), contrato `refs/mesh-hybrid-rs/docs/HOTFIX_V0106_CONTRACT.md` (Bloques 1–3 portados 1:1 a C++).
- **Compatibilidad binaria:** intacta (`ABI 11`, `MHMI v1`, `MHPL v1`, `pso_cache.bin` `MHPC v2`). `shared/`, `src/dxil/`, `tools/` y `tests/python/` sin cambios. `refs/` intacto (`git status -s refs/` vacío).
- **Auditoría final `verifier`:** **APTO CON OBSERVACIONES** (0 bloqueantes / 0 altos / 0 medios). Evidencia en `build/verify_v0105/` (`audit_report.md`, logs, `interop/`). **Publicado en GitHub (Release 13)** con `d3d12.dll` y `mesh_warmer.exe` adjuntos; benchmark 8 modos en `docs/BENCHMARK.md` y `docs/benchmark_results.json`.
- **Binarios Release x64 (`build/bin/Release/`):**

| Fichero | Tamaño (B) | SHA-256 | Exports |
| --- | ---: | --- | --- |
| `d3d12.dll` | 1 595 392 | `4D6D210F052E4A933850F9AB528186E30FA03AF602B996352C7527828496A9C3` | **70 exactos** (69 con nombre + `@99 [NONAME]`), 0 imports de `d3d12.dll`/`dxcompiler.dll` |
| `mesh_warmer.exe` | 1 203 712 | `76A380DF872553840412AC31AD7B4C2EAFC6116F57211212489550017B4056AD` | `D3D12SDKVersion`, `D3D12SDKPath`; 0 imports prohibidos |
| `mesh_registry_tests.exe` | 2 223 104 | `9256B3B9C51682614B919998F0BCC79F43EA24FB3DBEFE0DB219F79D4B35CC2A` | `D3D12SDKVersion`, `D3D12SDKPath`; 0 imports prohibidos |
| `bench_harness.exe` | 61 440 | `536AEEC20B0625E8868EE7552FEF083314FF22903D668F897CEBC22765F0D893` | — |

## Bloque 1 — `ExecuteIndirect(DISPATCH_MESH)` sin `0xC0000005` (`rcx=-1`)

- **`Hk_DevCreateCommandSignature` (`src/proxy/proxy.cpp`):** validación segura de punteros y tope de 64 argumentos; si el runtime rechaza `DISPATCH_MESH`, reintento único con firma stand-in `DISPATCH` (mismo layout/stride/root signature) con log `emu: CreateCommandSignature(DISPATCH_MESH) rechazado hr=...; stand-in DISPATCH -> ...`; registro mesh solo con `hasMesh && SUCCEEDED(hr)`; nunca se lee `*ppvCommandSignature` en fallo.
- **`Hk_ClExecuteIndirect`:** `pCommandSignature == nullptr` se omite fail-safe sin invocar el original (`emu: ExecuteIndirect(sig=null) omitido (fail-safe)`); las firmas no-mesh solo hacen passthrough con firma no nula.
- **Caché `EmuClOps` por `(cl, vtable actual)`:** caché acotada (cap 256) con mutex, invalidada en creación, `Release`, `Reset`, `Close` y `ClearState`; evita reutilizar `orig_*` obsoletos cuando D3D12Core recicla la vtable heap (`cl + 0x5d8`, COPY↔DIRECT).
- **Validación exhaustiva previa al driver (`src/proxy/emu.cpp`, `src/proxy/emu_logic.{h,cpp}`):** helpers puros `ValidateIndirectLayout`, `IndirectPsoReady`, `ValidateInternalSignatureLayout`, `InternalSigLayoutFingerprint`; cubre layout soportado, `byte_stride` `4..=512` múltiplo de 4, `maxCount` `0..=4096`, `mesh_offset + 12 <= byte_stride`, args/count buffers (nulidad, alineación, dimensión buffer, rangos sin overflow, GPU VA no nula, heap conocido y `!= READBACK`), PSO no rechazado/degradado, coincidencia `gameRs`/`s->gfx.rs`, `emu_* >= 0`, `cs/gfx` presentes, `off_is_cbv` con setters CBV, prefijos compatibles con root params y recursos internos (`scratch`, `zeroBlob`, `dispatchSig`, `drawIndexedSig`, `normBuf`/`countPrep`, `drawRecBuf`, `asCsPso`/`asDispatchArgBuf`). Todo rechazo pasa por `skip(reason)` con log throttled y retorno `false` sin passthrough.
- **`GetOrCreateInternalSignature`:** valida `dev`/`createCommandSignature`/`rootSig`/`gameSig`, tail `DISPATCH=12`/`DRAW_INDEXED=20`, stride `1..=512` múltiplo de 4, tope 4096 y fingerprint de layout en la clave; no lee `created` en fallo.
- **Tests:** `tests/cpp/test_v0105_contract.cpp` (fallback de firma, `sig=null`, ciclo de vida/caché de ops por `(cl,vtable)`, helpers puros y rechazos sin invocar `ops.executeIndirect`, test GPU `mesh_execute_indirect_gpu` con Debug Layer 0/0).

## Bloque 2 — Vtables privadas `MEM_IMAGE` + endurecimiento `TopologyCache`

- **`SlotTab` (`src/proxy/proxy.cpp`):** `HookSlot` registra siempre el original exacto por vtable (`InsertDynamic`, actualizándolo si la dirección de vtable se reutiliza con otro contenido); `IsImagePage` (`VirtualQuery` + `MEM_IMAGE`).
- **Plantillas `MEM_IMAGE`:** nunca se parchean in-place; se clona una vtable privada por objeto (`EnsurePrivateClVtable`, hasta 96 slots; List10=86, List9=84, List8=82, List7=81, List6=80, List4=77, base gfx=60, no-gráficas=32), con copia segura de prefijo legible y liberación en `Release == 0` (`CleanupPrivateClVtable`/`CleanupClHeapVtable`). Las vtables heap por instancia (`cl + 0x5d8`) se parchean in-place con original exacto por vtable (`CL_HEAP_VTABLES`, actualizado en creación/`Reset`/`Close`). `HookCommandList` sondea QI `List4/6/7/8/9/10` antes de clonar.
- **`Hk_ClBarrier`:** marca `OnClEnhancedBarrier(self)`; `ClState::enhancedBarriersSeen` se resetea en `fullReset`/`emuUploadReset`. `OnCmdClose`/`OnCmdSetRootSignature` con paridad Rust (limpieza de bindings emulados).
- **`TopologyCache` (`src/proxy/topo_cache.{h,cpp}`, `src/proxy/emu.cpp`):**
  - `PlanTopoMiss` / `TopoMissPlan`: guardas de `nx/ny/nz` (`1..=65535`), `groups <= max_groups`, R16 `max_verts * groups <= 65536`, overflow checked de `max_prims_total`/`max_indices`/offsets/tamaño, `max_indices * 2 <= 256 MiB`, `num_blocks <= 65535`, `alloc_bytes` compact/non-compact (caso forense `x=130, max_prims=128, compact=true -> 100608 B`; `x=52 -> 40448 B`).
  - `SanitizeResolvedIndexCount` con clamp a `max_indices` y log `emu: TopologyCache resolved_index_count fuera de rango (...); se usa max_indices`.
  - `TopoCacheStore` con retención diferida (`pendingRelease_`, `SetRetireFence`, `DrainReleased`, `ClearPendingRelease`); `EmuDevice::submittedFence` actualizado en `HandleExecuteCommandLists`; `RefreshTopoRetire` se llama antes de `SyncGlobalInvalidations` (estampa el siguiente fence de submission o `UINT64_MAX` sin fence) y `ClearPendingRelease` en el destructor. Entradas evictas/invalidadas/reemplazadas se liberan solo al completar el fence (elimina UAF/hang).
  - Fail-safe `enhancedBarriersSeen`: omite `TopologyCache` y cae a FAST dinámico (`emu: TopologyCache omitido (enhanced_barriers); fallback a FAST dinamico`).
  - Validación de entradas cacheadas en hit (`ibRes != null`, `ibVa/dimsVa/offVa != 0`) y de buffers nuevos (`ibVa/baseVa != 0`).
- **Tests:** unitarios en `test_hito9_topo_cache.cpp` y `test_v0105_contract.cpp` (plan forense/límites/overflow, clamp, deferred release/fences, track `OnCmdClose`/`OnCmdSetRootSignature`/`OnClEnhancedBarrier`, `SlotTab`/reuso de vtable); GPU `tests/cpp/test_v0105_gpu_topo_debug_layer.cpp` (`mesh_topo_debug_layer`): `Close()==S_OK` en ciclos Reset/Close, 6 misses forenses con presupuesto 1 MiB + retención diferida, fail-safe Enhanced Barriers y PSO convertido con `DENY_*`, con `ID3D12InfoQueue` **0 errores / 0 warnings**.

## Bloque 3 — `driver_pso_failure`, stream/warmer y `cl_trace` JSON limpio

- **Root signature flags (`src/proxy/emu.{h,cpp}`):** `GfxRootSignatureFlags` limpia los 7 `DENY_*_SHADER_ROOT_ACCESS`, preserva `ALLOW_STREAM_OUTPUT` y flags heap-direct, y añade `ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`; se aplica a la variante GFX y a `BuildHostRootSignatureBlob`; compute conserva solo heap-direct; `RootSigRewrite`/`RsEmuInfo` propagan `origFlags`/`gfxFlags`.
- **Stream (`src/proxy/stream.{h,cpp}`, `src/proxy/emu.cpp`):** helpers `SubobjectTypeName`, `DescribeSubobjects`, `SubobjectTypes`, `HasInputLayout`, `ReadFlags`, `InputLayoutInfo`, `InspectStreamBytes`, `SanitizeGfxPipelineFlags` (`flags & 0x3`), `AppendEmptyInputLayout`; `SplitMeshPipelineStream` excluye `INPUT_LAYOUT` del stream emulado, sanea `FLAGS` en `emuBaseStream` manteniendo `podBaseStream` raw (sin cambio de claves/hash/ABI) y añade `INPUT_LAYOUT` vacío antes de `ROOT_SIGNATURE`.
- **Diagnóstico:** nuevo `emu: driver_pso_failure_detail stage=... layout=... subobjs=[...] rs_flags=0x... orig_rs_flags=0x... flags=... ps_len=... input_layout_elems=...` en fallos de `CreateGfxPso` (pipeline_lib/live) y zero-parse; flags propagados por `DeferredFallback`/`EnsureFallbackVariant`/`HandleCreateMeshPipelineState`.
- **Warmer (`src/warmer/warmer_logic.{h,cpp}`, `warmer_d3d12.{h,cpp}`):** `GfxRootSignatureFlags`, `SanitizeGfxPipelineFlags`, `SanitizeGfxStateFlagsBytes` (máscara `0x3` en `FLAGS` preservando el resto byte a byte), `GfxStreamSubobjectOrder`; `RewriteRootSignatureFlags`/`NormalizeGfxRootSignatureBlob` con `D3D12CreateVersionedRootSignatureDeserializer` + `D3D12SerializeVersionedRootSignature` (sidecar `.gfx.bin` normalizado con fallback raw); `BuildGfxStream` con orden canónico (estado no-mesh, `INPUT_LAYOUT` vacío, `ROOT_SIGNATURE`, `PS`, `VS`, `TOPOLOGY`); `gfx_state.bin` saneado + `INPUT_LAYOUT` vacío (hash `gfxAuxHash` sigue sobre bytes raw); `EmitSampleRootSignatures` con flags GFX nuevos.
- **`cl_trace` (`src/proxy/proxy.cpp`, `log.{h,cpp}`):** línea única `"type":"cl_trace"` + `"cl_type":<u32>`; toda escritura a `capture.jsonl` (session_start, flusher, `LogFlushBestEffort`, `EmitClTrace` y marcador temprano) serializada con `mh::CaptureFileMutex()` compartido para evitar líneas truncadas/JSON inválido.
- **Tests:** flags gfx/compute/host, helpers de stream y `SplitMeshPipelineStream`, concurrencia/JSON de `cl_trace`, helpers del warmer y caso DENY activo permanente en `mesh_topo_debug_layer`.

## Bloque 4 — `ctest` en Windows 10 + NVIDIA (Issue #2)

- **`mesh_hooks_gpu`:** `mesh_registry_tests.exe` exporta `D3D12SDKVersion`/`D3D12SDKPath` (activados a `618`/`.\D3D12\` si existe `D3D12Core.dll` junto al exe; neutralizados `0`/`""` si no), permitiendo que el loader use Agility sin Developer Mode. Si `ID3D12GraphicsCommandList7` no existe y el runtime es inbox (`GetModuleHandleW(L"D3D12Core.dll") == nullptr`), la comprobación se reporta como `SKIP (runtime inbox sin List7)` sin falso fallo; si hay `D3D12Core.dll` cargado y falta List7, falla.
- **`mesh_coldstart_debug_layer`:** eliminado el hash GPU/AMD hardcodeado `0xc8ac65937b9d7649`; el test genera `reference_cpu.rgba` con `scripts/bench_reference.py --out` y compara `cold.rgba` con `--compare`, exigiendo `pass == true`, `big_pixels_gt2 == 0` y `coverage_test == coverage_reference` (criterio GPU-agnóstico `big>2/255 == 0`, igual que `run_benchmark.ps1`). El `pixel_hash` se valida solo como formato hex y se imprime como trazabilidad.

## Verificación (`v0.10.5`)

- **Build:** `cmake --build build --config Release --clean-first` → **0 errores, 0 warnings** (`build/verify_v0105/build_clean.log`).
- **CTest:** `ctest --test-dir build -C Release --output-on-failure` → **7/7 PASS (100 %)**: `mesh_registry_tests`, `mesh_hooks_gpu`, `mesh_swapchain_gpu`, `mesh_execute_indirect_gpu`, `mesh_topo_debug_layer` (`infoqueue_errors=0 warnings=0`), `mesh_warmer_debug_smoke`, `mesh_coldstart_debug_layer` (`cpu_ref_pass=1`, `big_pixels_gt2=0`, cobertura 51044/51044, `infoqueue errors=0/warnings=0`).
- **Python:** `python -m unittest discover -s tests/python` → **92/92 OK**; `python tools/registry_schema.py --selftest` → **OK**.
- **`dumpbin`:** `d3d12.dll` **0 imports** de `d3d12.dll`/`dxcompiler.dll` y **70 exports exactos**; `mesh_warmer.exe` exports `D3D12SDKVersion`/`D3D12SDKPath` y 0 imports prohibidos; `mesh_registry_tests.exe` exports Agility presentes.
- **Samples:** `scripts/validate_samples.ps1 -Config Release` → **4/4 OK**, `skipped=0`, `failed_files=0`, `logs/failed/` vacío (`MeshletRender` FAST=1386, `MeshletInstancing` FAST=462, `MeshletCull` FALLBACK=9, `DynamicLOD` FALLBACK=8); `build_and_warm.ps1` → 5/5 PSOs 0 fallos, `from_cache=1`, `nan_free=1`.
- **Interop Rust `v0.10.6` ↔ C++ `v0.10.5` (`build/verify_v0105/interop/`):**
  - Warmers (mismos sidecars/registry): ambos **5/5 PSOs, 0 fallos**; `meta_index.bin` (`23FED32F…BCC4E922`, 16 396 B) y `pso_cache.bin` (`AC79D9EF…70DFA0D`, 5 104 B) **byte a byte idénticos**; `pipeline_lib.bin` `MHPL v1` válido en ambos (blob del driver no determinista).
  - `cpp_to_rs` y `rs_to_cpp`: `meta_hits=1/1`, `pipeline_lib_hits=2`, `dxil_parses=0`, `rejected=0`, `ignored=0`, `failed_files=0`, `parse_errors=0`, `FAST=50/FALLBACK=0`, `pixel_hash=0xc8ac65937b9d7649`, `out.rgba` SHA-256 `B3496243…21D9DAAA` idéntico y coincidente con `gen.rgba`; paridad CPU `big_pixels_gt2=0`, cobertura 51044/51044, `max_channel_delta=1`, `pass=true`.
- **`refs/`:** `git status -s refs/` vacío; `git -C refs/mesh-hybrid-rs status --porcelain` vacío; HEAD `4b7c938` (`v0.10.6`). No se ejecutó `cargo` ni se escribió en `refs/`.

## Observaciones no bloqueantes (`verifier`)

1. `pipeline_lib.bin` no es determinista byte a byte entre implementaciones (blob del driver; `MHPL v1` válido en ambos).
2. `pso_cache.bin` cambia de payload respecto a `v0.10.4` (normalización GFX de flags/stream) manteniendo formato `MHPC v2` e idéntico entre warmers; `meta_index.bin` no cambia.
3. `d3d12.dll` crece +33 280 B respecto a `v0.10.4` por las nuevas validaciones/hooks.
4. `PlanTopoMiss` con `needCompact` puede superar ~256 MiB en ≤256 KiB en el borde extremo; misma semántica que Rust (sin divergencia).
5. Los 2 tests nuevos están sin `git add` (coherente con no commitear en esta sesión).
6. Avisos de git LF→CRLF en 4 ficheros tocados (no son warnings de compilación).

## Pendiente tras la sesión

- Commit/push de la rama, tag/release `v0.10.5` y verificación de assets con `gh release view v0.10.5 --json assets`.
- Validación física en GTX 1060 del flujo Run 1..4 (Issue #1) con la nueva DLL.
- Backlog Hito 10 sin cambios (multi-cola real, `gfx_state.bin` en `build_and_warm.ps1`, `FAST/R16` sobre `AS+MS`, validación en juego real).

## Bloque 5 — Benchmark de cierre y publicación (23/12/2026)
- **Benchmark 8 modos / 9 ejecuciones** (`MESH_HYBRID_CAPTURE=0` en repeticiones medidas, `2026-12-23T19:28:47Z`–`19:32:21Z`, crudos en `build/bench_v0105/`):
  - `Standard` (9×9): `mh_fast` **13.172 µs** / CPU 0.327 (MeshEmu VS 14.493 / 1.477; **−9.11 % GPU**, **4.51× CPU**), `Dynamic` 14.275; `mh_fallback` 19.672.
  - `Large` (27×30): `mh_fast` **47.298 µs** / CPU 0.334 (MeshEmu VS 71.357; **−33.72 % GPU**, **4.32× CPU**), `Dynamic` 61.065; `mh_fallback` 150.033 (+3.99 % vs `meshemu_fallback` 144.274; variabilidad iGPU frente a 122.023 µs de `v0.10.4` y 203.409 µs de `v0.10.3`).
  - `MultiDispatch` (N=32): `mh_fast` **10.473 µs** / CPU 0.347; `Dynamic` 12.069; `mh_fast_nofusion` 13.277.
  - `Indirect` 9×9: `mh_fast` **14.771 µs** (−3.04 % vs `mh_fallback` 15.235; `direct_reference_match=true`); `IndirectLarge` 27×30: **56.744 µs** (−58.29 % vs `mh_fallback` 136.042); CPU ~2.63–2.64 µs. Modo más tocado por el endurecimiento de `v0.10.5`, con 0 skips y paridad de píxeles.
  - `AsMs` (9×9, 49.11 % cull): **12.848 µs** / CPU 3.840 (hash `0x02441de45ad058c5`, covered 25976/51044).
  - `ColdStart` 1/4/16 PSOs: `mh_prewarmed` **0.497 / 1.133 / 3.507 ms** (−44.72 % / −57.85 % / −63.05 % vs `meshemu_cold` 0.900 / 2.687 / 9.493; `rep1` fría 0.586 / 1.228 / 4.042 ms); `record_ms` ~57–59 ms vs ~19.6–19.8 ms `meshemu_cold`; `mh_cold` +26.49 % / +46.54 % / +46.24 % vs `meshemu_cold`.
  - `v0.10.5` vs `v0.10.4` (camino caliente prácticamente plano, variación iGPU): `Standard` 12.730→13.172 (+3.47 %), `Large` 46.757→47.298 (+1.16 %), `MultiDispatch` 10.408→10.473 (+0.62 %), `IndirectLarge` 55.711→56.744 (+1.85 %).
  - Todas las configs **PASS** con hashes exactos (`max_channel_delta=1/255`, `big>2=0`), `capture=off` en reps medidas (`dispatch_events=0`).
- **Debug Layer (`-D3D12Debug`)** (`2026-12-23T19:32:48Z`–19:33:15Z): `ColdStart` 1 PSO `mh_prewarmed` 1.750 ms / `mh_cold` 5.594 ms (`pso_cache_hits=2`); `ColdStartHeavy` 16 PSOs `mh_prewarmed` 8.578 ms / `mh_cold` 83.866 ms (`pso_cache_hits=32`); `d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`.
- **Artefactos:** `docs/BENCHMARK.md` (sección `v0.10.5`), `docs/benchmark_results.json` (`schema=mesh-hybrid-benchmark-v0105-v1`, `sanitized=true`, 0 rutas locales/hostname, incluye `debug_layer`), `build/bench_v0105/` (no versionado).
- **Publicación:** commit en `fix/v0.10.5-execute-indirect-topo-and-ctest`, merge fast-forward a `master`, push a `origin/master`, tag anotado `v0.10.5` y GitHub Release 13 con `d3d12.dll` (1 595 392 B, SHA-256 `4d6d210f052e4a933850f9ab528186e30fa03af602b996352c7527828496a9c3`) y `mesh_warmer.exe` (1 203 712 B, SHA-256 `76a380df872553840412ac31ad7b4c2eafc6116f57211212489550017b4056ad`) adjuntos.


---

📡 daily picks: [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
