# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hotfix `v0.10.6` (ABI 11, aislamiento/restauración de Root Signatures + ctest Win10 inbox)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-v0106-v1`, `version=v0.10.6`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1) (agnóstico de GPU; soporta `-D3D12Debug`).
> Pasada fresca final `v0.10.6` (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-23T21:48:26Z`—`21:52:02Z`; evidencia Debug Layer adicional: `21:52:30Z`—`21:52:54Z`.
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `57824f46f32ae69b01fb4f71326ac6266161c6f01e4a2a3dc990a202e38b1ffd` (1 607 680 B), `mesh_warmer.exe` sha256 `fbde066fdd781c003f24e473ee2d6e33fd1d715e04c6436e060c40c3427f132c` (1 203 712 B).

## Hotfix `v0.10.6` — resultados (23/12/2026)

Nota de alcance: `v0.10.6` aísla y restaura las Root Signatures de Compute/Graphics del host (`compute_state_dirty`/`graphics_state_dirty`, `RestoreHost*StateIfDirty`, `PrepareNew*RootSignature`, orden PSO/RS/bindings/IB-topología/unbind, caches/`emuActive` coherentes), añade traza opt-in `MESH_HYBRID_TRACE_ROOTS=1` (`roots_trace` en `capture.jsonl`, coste cero apagada) y hooks de restore antes de tracking/forward; `mesh_hooks_gpu` pasa en Windows 10 21H2 inbox (SKIP limpio si falta `ID3D12GraphicsCommandList7`) y nuevos tests GPU Debug Layer `0/0` (`mesh_block3_root_sig_isolation_auto`/`_topo_off`). Los caminos calientes `Tier-0 Indexed` no añaden trabajo salvo la salida a llamadas host (`ABI 11`, `MHMI v1`, `MHPL v1`, `MHPC v2` intactos).

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.132 | 13.90..15.03 | 1.403 | +0.00 % | −25.17 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 14.153 | 13.39..15.80 | 1.393 | +0.14 % | −25.06 % |
| mesh-hybrid C++ `v0.10.6` `mh_fallback` | 18.886 | 18.64..23.26 | 0.889 | +33.64 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.6` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **13.573** | **13.07..17.48** | **0.343** | **−3.96 %** | **−28.13 %** |
| mesh-hybrid C++ `v0.10.6` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 14.486 | 14.21..14.98 | 0.936 | +2.50 % | −23.30 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 73.984 | 72.83..89.35 | 1.417 | +0.00 % | −68.34 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 160.269 | 148.60..175.19 | 1.407 | +116.63 % | −31.42 % |
| mesh-hybrid C++ `v0.10.6` `mh_fallback` | 233.705 | 229.09..236.82 | 0.866 | +215.89 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.6` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **47.170** | **46.82..47.47** | **0.348** | **−36.24 %** | **−79.82 %** |
| mesh-hybrid C++ `v0.10.6` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 68.346 | 63.10..77.48 | 1.273 | −7.62 % | −70.76 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`); `topo_cache` hit/miss en warmup: `mh_fast` `hits=63/misses=1`; `mh_fast_dynamic` y `mh_fast_nofusion` `0/0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| mesh-hybrid C++ `v0.10.6` `mh_fast_nofusion` (`fusion=off`, `topo_cache=off`) | 13.845 | 13.27..19.94 | 1.875 |
| **mesh-hybrid C++ `v0.10.6` `Dynamic` (`topo_cache=off`, `fusion=auto`, `mh_fast_dynamic`)** | **11.976** | **11.87..43.30** | **0.616** |
| **mesh-hybrid C++ `v0.10.6` `Tier-0 Indexed` (`topo_cache=auto`, `fusion=auto`, `mh_fast`)** | **10.408** | **10.41..12.24** | **0.353** |

### 4. `Indirect` (9×9) e `IndirectLarge` (27×30) — `ExecuteIndirect(DISPATCH_MESH)` (validación agnóstica de GPU)

`N=1000`, `warmup=200`, `repeats=5`, `skipped_dispatches=0`; `ExecuteIndirect(DISPATCH_MESH)` no usa `TopologyCache`. Ambas sesiones verifican `direct_reference_match=true` contra `source=warmup_direct_same_session_gpu` (sin hashes hardcodeados).

| Modo | Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | `direct_reference_hash` / Match |
|---|---|---:|---|---:|---:|---|
| `Indirect` (9×9) | `mh_fallback` | 15.107 | 14.60..16.93 | 2.707 | +0.00 % | `0xc8ac65937b9d7649` / `true` (PASS) |
| `Indirect` (9×9) | **`mh_fast`** | **15.004** | **14.31..15.59** | 2.683 | **−0.68 %** | `0xc8ac65937b9d7649` / `true` (PASS) |
| `IndirectLarge` (27×30) | `mh_fallback` | 149.530 | 131.21..158.96 | 2.700 | +0.00 % | `0x46d12c32f7bd7fad` / `true` (PASS) |
| `IndirectLarge` (27×30) | **`mh_fast`** | **55.952** | **55.64..56.68** | 2.706 | **−62.58 %** | `0x46d12c32f7bd7fad` / `true` (PASS) |

### 5. `AsMs` — 9×9 con Amplification Shader (`49.11 %` cull)

`N=500`, `warmup=100`, `repeats=3`, `covered=25976/51044`, hash `0x02441de45ad058c5`, `skipped=0`, `failed=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| `mh_fallback` (`AS+MS`) | **12.797** | **12.36..12.81** | **3.846** |

### 6. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, `80` entradas en `PsoCount=16`) + `pso_cache.bin` v2 + PSO visible real del driver, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` | `rep1` fría (ms) | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `record_ms` med | `first_disp_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.913 | 0.913 | 5.992 | +0.00 % | −13.47 % | 20.587 | 0.023 |
| `ColdStart` / 1 | **`mh_prewarmed`** | **0.539** | **0.539** | **0.649** | **−40.94 %** | **−48.90 %** | 60.897 | 0.143 |
| `ColdStart` / 1 | `mh_cold` | 1.056 | 1.056 | 4.290 | +15.57 % | +0.00 % | 72.837 | 0.144 |
| `ColdStart` / 4 | `meshemu_cold` | 2.728 | 0.682 | 5.479 | +0.00 % | −27.80 % | 22.939 | 0.070 |
| `ColdStart` / 4 | **`mh_prewarmed`** | **1.194** | **0.298** | **1.351** | **−56.24 %** | **−68.41 %** | 59.271 | 0.143 |
| `ColdStart` / 4 | `mh_cold` | 3.779 | 0.945 | 17.602 | +38.51 % | +0.00 % | 58.626 | 0.147 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.532 | 0.596 | 17.742 | +0.00 % | −30.35 % | 25.933 | 0.096 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | **3.795** | **0.237** | **3.795** | **−60.18 %** | **−72.27 %** | 62.462 | 0.151 |
| `ColdStartHeavy` / 16 | `mh_cold` | 13.686 | 0.855 | 66.419 | +43.58 % | +0.00 % | 60.685 | 0.153 |

### 7. Evidencia `ColdStart` con Debug Layer (`-D3D12Debug`)

Verifica la ruta de arranque en frío con Debug Layer activa, `pipeline_lib.bin`/`meta_index.bin`/`pso_cache.bin` y `HARNESS_RS_VIS_ALL=1` (GPUs sin mesh nativo): **`d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`** en `mh_prewarmed` y `mh_cold` (assert del script).

| Modo / `PsoCount` | Config | `pso_create_ms` (`repeats=1`) | `per_pso` | `pso_cache` hits | `record_ms` |
|---|---|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 1.977 | 1.977 | n/a | 32.537 |
| `ColdStart` / 1 | **`mh_prewarmed`** | 2.005 | 2.005 | 2 | 101.938 |
| `ColdStart` / 1 | `mh_cold` | 5.627 | 5.627 | 0 | 99.476 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 17.980 | 1.124 | n/a | 22.176 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | 8.051 | 0.503 | 32 | 96.486 |
| `ColdStartHeavy` / 16 | `mh_cold` | 76.818 | 4.801 | 0 | 104.963 |

> **Comparación honesta `v0.10.6` frente a `MeshEmu 0.3.1-beta` y `v0.10.5`:**
> - **`Tier-0 Indexed` (`mh_fast`):** `Standard` **13.573 µs** (−3.96 % vs `MeshEmu` VS 14.132; CPU **0.343** vs 1.403 = **4.10×**), `Large` **47.170 µs** (−36.24 % vs `MeshEmu` VS 73.984; CPU **0.348** vs 1.417 = **4.06×**), `MultiDispatch` **10.408 µs** (CPU **0.353**), `IndirectLarge` **55.952 µs** (−62.58 % vs `mh_fallback` 149.530). Frente a `v0.10.5` el camino caliente queda prácticamente plano (variación iGPU: `Standard` 13.172→13.573 +3.04 %, `Large` 47.298→47.170 −0.27 %, `MultiDispatch` 10.473→10.408 −0.62 %, `IndirectLarge` 56.744→55.952 −1.40 %).
> - **`mh_fallback` en `Large`:** **233.705 µs** (+45.82 % vs `meshemu_fallback` 160.269; alta variabilidad iGPU ya observada en esta ruta: 122.023 µs en `v0.10.4`, 150.033 µs en `v0.10.5`, 233.705 µs en esta pasada). `Dynamic` `Large` **68.346 µs**, `Standard` **14.486 µs**.
> - **`Indirect`:** `mh_fast` **15.004 µs** (−0.68 % vs `mh_fallback` 15.107; `direct_reference_match=true`); `IndirectLarge` **55.952 µs** (−62.58 % vs `mh_fallback` 149.530); CPU ~2.68–2.70 µs.
> - **`ColdStart` / `ColdStartHeavy`:** `mh_prewarmed` **0.539 / 1.194 / 3.795 ms** (−40.94 % / −56.24 % / −60.18 % vs `meshemu_cold` 0.913 / 2.728 / 9.532; `rep1` fría **0.649 / 1.351 / 3.795 ms**). `record_ms` ~59.27–62.46 ms sigue por encima de `meshemu_cold` (~20.59–25.93 ms), y `mh_cold` (control sin cache) queda +15.57 % / +38.51 % / +43.58 % vs `meshemu_cold`.
> - **Debug Layer (`-D3D12Debug`):** `ColdStart` 1 PSO `mh_prewarmed` 2.005 ms / `mh_cold` 5.627 ms y `ColdStartHeavy` 16 PSOs `mh_prewarmed` 8.051 ms / `mh_cold` 76.818 ms; **0 errores y 0 warnings** en `ID3D12InfoQueue`. `ctest` **9/9 PASS**, incluidos los nuevos GPU `mesh_block3_root_sig_isolation_auto`/`_topo_off` (InfoQueue 0/0, sin SKIP) y `mesh_hooks_gpu` con Agility local y SKIP limpio en inbox Windows 10 21H2.
> - **Captura OFF:** las repeticiones medidas de los 8 modos tienen `MESH_HYBRID_CAPTURE=0` (`dispatch_events=0` en `capture.jsonl`); `AsMs` y las demos Debug Layer usan warmup capture separado y `capture=off` en reps.

---
# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hotfix `v0.10.5` (ABI 11, ExecuteIndirect/TopologyCache hardening + ctest Win10/NVIDIA)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-v0105-v1`, `version=v0.10.5`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1) (agnóstico de GPU; soporta `-D3D12Debug`).
> Pasada fresca final `v0.10.5` (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-23T19:28:47Z`—`19:32:21Z`; evidencia Debug Layer adicional: `19:32:48Z`—`19:33:15Z`.
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `4d6d210f052e4a933850f9ab528186e30fa03af602b996352c7527828496a9c3` (1 595 392 B), `mesh_warmer.exe` sha256 `76a380df872553840412ac31ad7b4c2eafc6116f57211212489550017b4056ad` (1 203 712 B).

## Hotfix `v0.10.5` — resultados (23/12/2026)

Nota de alcance: `v0.10.5` endurece `ExecuteIndirect(DISPATCH_MESH)` (validaciones previas al driver, fallback stand-in `DISPATCH`, `sig=null` fail-safe, caché de ops por `(cl,vtable)`), vtables privadas `MEM_IMAGE` + original exacto por vtable, `TopologyCache` (`PlanTopoMiss`/límites, `SanitizeResolvedIndexCount`, retención diferida hasta fence de submission, fail-safe Enhanced Barriers), root signature flags GFX/host (`ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`), stream/warmer normalizados, `cl_trace` JSON serializado y `ctest` GPU-agnóstico en Windows 10/NVIDIA. No modifica los caminos calientes de emulación (`ABI 11`, `MHMI v1`, `MHPL v1`, `MHPC v2` intactos).

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.493 | 13.94..14.82 | 1.477 | +0.00 % | −26.33 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 14.073 | 13.95..14.93 | 1.409 | −2.90 % | −28.46 % |
| mesh-hybrid C++ `v0.10.5` `mh_fallback` | 19.672 | 18.63..20.11 | 0.875 | +35.74 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.5` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **13.172** | **12.10..14.01** | **0.327** | **−9.11 %** | **−33.04 %** |
| mesh-hybrid C++ `v0.10.5` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 14.275 | 13.70..18.81 | 0.902 | −1.50 % | −27.44 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 71.357 | 70.96..74.00 | 1.443 | +0.00 % | −52.44 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 144.274 | 142.01..148.87 | 1.409 | +102.19 % | −3.84 % |
| mesh-hybrid C++ `v0.10.5` `mh_fallback` | 150.033 | 147.72..151.12 | 0.883 | +110.26 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.5` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **47.298** | **46.49..48.17** | **0.334** | **−33.72 %** | **−68.48 %** |
| mesh-hybrid C++ `v0.10.5` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 61.065 | 58.87..77.69 | 1.253 | −14.42 % | −59.30 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`); `topo_cache` hit/miss en warmup: `mh_fast` `hits=63/misses=1`; `mh_fast_dynamic` y `mh_fast_nofusion` `0/0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| mesh-hybrid C++ `v0.10.5` `mh_fast_nofusion` (`fusion=off`, `topo_cache=off`) | 13.277 | 13.27..14.91 | 1.906 |
| **mesh-hybrid C++ `v0.10.5` `Dynamic` (`topo_cache=off`, `fusion=auto`, `mh_fast_dynamic`)** | **12.069** | **11.89..18.05** | **0.637** |
| **mesh-hybrid C++ `v0.10.5` `Tier-0 Indexed` (`topo_cache=auto`, `fusion=auto`, `mh_fast`)** | **10.473** | **10.41..20.47** | **0.347** |

### 4. `Indirect` (9×9) e `IndirectLarge` (27×30) — `ExecuteIndirect(DISPATCH_MESH)` (validación agnóstica de GPU)

`N=1000`, `warmup=200`, `repeats=5`, `skipped_dispatches=0`; `ExecuteIndirect(DISPATCH_MESH)` no usa `TopologyCache`. Ambas sesiones verifican `direct_reference_match=true` contra `source=warmup_direct_same_session_gpu` (sin hashes hardcodeados).

| Modo | Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | `direct_reference_hash` / Match |
|---|---|---:|---|---:|---:|---|
| `Indirect` (9×9) | `mh_fallback` | 15.235 | 15.04..15.51 | 2.643 | +0.00 % | `0xc8ac65937b9d7649` / `true` (PASS) |
| `Indirect` (9×9) | **`mh_fast`** | **14.771** | **14.45..15.23** | 2.637 | **−3.04 %** | `0xc8ac65937b9d7649` / `true` (PASS) |
| `IndirectLarge` (27×30) | `mh_fallback` | 136.042 | 127.03..139.77 | 2.630 | +0.00 % | `0x46d12c32f7bd7fad` / `true` (PASS) |
| `IndirectLarge` (27×30) | **`mh_fast`** | **56.744** | **56.28..57.92** | 2.632 | **−58.29 %** | `0x46d12c32f7bd7fad` / `true` (PASS) |

### 5. `AsMs` — 9×9 con Amplification Shader (`49.11 %` cull)

`N=500`, `warmup=100`, `repeats=3`, `covered=25976/51044`, hash `0x02441de45ad058c5`, `skipped=0`, `failed=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| `mh_fallback` (`AS+MS`) | **12.848** | **12.39..13.71** | **3.840** |

### 6. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, `80` entradas en `PsoCount=16`) + `pso_cache.bin` v2 + PSO visible real del driver, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` | `rep1` fría (ms) | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `record_ms` med | `first_disp_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.900 | 0.900 | 6.301 | +0.00 % | −20.94 % | 19.644 | 0.098 |
| `ColdStart` / 1 | **`mh_prewarmed`** | **0.497** | **0.497** | **0.586** | **−44.72 %** | **−56.30 %** | 57.099 | 0.150 |
| `ColdStart` / 1 | `mh_cold` | 1.138 | 1.138 | 8.492 | +26.49 % | +0.00 % | 57.434 | 0.148 |
| `ColdStart` / 4 | `meshemu_cold` | 2.687 | 0.672 | 5.296 | +0.00 % | −31.76 % | 19.775 | 0.098 |
| `ColdStart` / 4 | **`mh_prewarmed`** | **1.133** | **0.283** | **1.228** | **−57.85 %** | **−71.24 %** | 57.130 | 0.148 |
| `ColdStart` / 4 | `mh_cold` | 3.938 | 0.985 | 21.877 | +46.54 % | +0.00 % | 56.239 | 0.149 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.493 | 0.593 | 17.452 | +0.00 % | −31.62 % | 19.804 | 0.021 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | **3.507** | **0.219** | **4.042** | **−63.05 %** | **−74.74 %** | 59.048 | 0.156 |
| `ColdStartHeavy` / 16 | `mh_cold` | 13.883 | 0.868 | 72.795 | +46.24 % | +0.00 % | 58.635 | 0.157 |

### 7. Evidencia `ColdStart` con Debug Layer (`-D3D12Debug`)

Verifica la ruta de arranque en frío con Debug Layer activa, `pipeline_lib.bin`/`meta_index.bin`/`pso_cache.bin` y `HARNESS_RS_VIS_ALL=1` (GPUs sin mesh nativo): **`d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`** en `mh_prewarmed` y `mh_cold` (assert del script).

| Modo / `PsoCount` | Config | `pso_create_ms` (`repeats=1`) | `per_pso` | `pso_cache` hits | `record_ms` |
|---|---|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 1.699 | 1.699 | n/a | 20.945 |
| `ColdStart` / 1 | **`mh_prewarmed`** | 1.750 | 1.750 | 2 | 106.626 |
| `ColdStart` / 1 | `mh_cold` | 5.594 | 5.594 | 0 | 95.127 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 21.461 | 1.341 | n/a | 44.685 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | 8.578 | 0.536 | 32 | 111.412 |
| `ColdStartHeavy` / 16 | `mh_cold` | 83.866 | 5.242 | 0 | 100.953 |

> **Comparación honesta `v0.10.5` frente a `MeshEmu 0.3.1-beta` y `v0.10.4`:**
> - **`Tier-0 Indexed` (`mh_fast`):** `Standard` **13.172 µs** (−9.11 % vs `MeshEmu` VS 14.493; CPU **0.327** vs 1.477 = **4.51×**), `Large` **47.298 µs** (−33.72 % vs `MeshEmu` VS 71.357; CPU **0.334** vs 1.443 = **4.32×**), `MultiDispatch` **10.473 µs** (CPU **0.347**), `IndirectLarge` **56.744 µs** (−58.29 % vs `mh_fallback` 136.042). Frente a `v0.10.4` el camino caliente queda prácticamente plano (variación iGPU: `Standard` 12.730→13.172 +3.47 %, `Large` 46.757→47.298 +1.16 %, `MultiDispatch` 10.408→10.473 +0.62 %, `IndirectLarge` 55.711→56.744 +1.85 %).
> - **`mh_fallback` en `Large`:** **150.033 µs** (+3.99 % vs `meshemu_fallback` 144.274; frente a `122.023 µs` en `v0.10.4` y `203.409 µs` en `v0.10.3`, variabilidad iGPU ya observada). `Dynamic` `Large` **61.065 µs**, `Standard` **14.275 µs**.
> - **`Indirect`:** `mh_fast` **14.771 µs** (−3.04 % vs `mh_fallback` 15.235; `direct_reference_match=true`); `IndirectLarge` **56.744 µs** (−58.29 % vs `mh_fallback` 136.042); CPU ~2.63–2.64 µs. Es el modo más tocado por el endurecimiento de `v0.10.5` y mantiene 0 skips y paridad de píxeles.
> - **`ColdStart` / `ColdStartHeavy`:** `mh_prewarmed` **0.497 / 1.133 / 3.507 ms** (−44.72 % / −57.85 % / −63.05 % vs `meshemu_cold` 0.900 / 2.687 / 9.493; `rep1` fría **0.586 / 1.228 / 4.042 ms**). `record_ms` ~57.10–59.05 ms sigue por encima de `meshemu_cold` (~19.64–19.80 ms), y `mh_cold` (control sin cache) queda +26.49 % / +46.54 % / +46.24 % vs `meshemu_cold`.
> - **Debug Layer (`-D3D12Debug`):** `ColdStart` 1 PSO `mh_prewarmed` 1.750 ms / `mh_cold` 5.594 ms y `ColdStartHeavy` 16 PSOs `mh_prewarmed` 8.578 ms / `mh_cold` 83.866 ms; **0 errores y 0 warnings** en `ID3D12InfoQueue`. `ctest` **7/7 PASS**, incluidos los nuevos GPU `mesh_execute_indirect_gpu` y `mesh_topo_debug_layer` (InfoQueue 0/0) y `mesh_coldstart_debug_layer` con referencia CPU determinista (`big_pixels_gt2=0`).
> - **Captura OFF:** las repeticiones medidas de los 8 modos tienen `MESH_HYBRID_CAPTURE=0` (`dispatch_events=0` en `capture.jsonl`); `AsMs` y las demos Debug Layer usan warmup capture separado y `capture=off` en reps.

---
# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hotfix `v0.10.4` (ABI 11, vtables por instancia + fix cold-start NVIDIA)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-v0104-v1`, `version=v0.10.4`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1) (agnóstico de GPU; soporta `-D3D12Debug`).
> Pasada fresca final `v0.10.4` (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-23T02:55:09Z`—`02:58:38Z`; evidencia Debug Layer adicional: `02:59:32Z`—`02:59:58Z`.
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `e4ceb232316623bacc25a4d145c1517cc6e252d76aaacb838846bf3a4106320e` (1 562 112 B), `mesh_warmer.exe` sha256 `4be701c92e204e5b3e5b563e4391a92fd0d54a9af33a2c2bfeed35da1888ecb8` (1 197 568 B), `bench_harness.exe` sha256 `fc8ffe822362b343e7523db554e040934b2f711e7b0cac78f4f82c91a0fb8110` (61 440 B).

## Hotfix `v0.10.4` — resultados (23/12/2026)

Nota de alcance: `v0.10.4` corrige vtables por instancia (Agility `1.620.2+`, `cl + 0x5d8`), la vida útil del blob de `CreatePipelineLibrary` (cold-start NVIDIA `0x887A0005`) y añade diagnósticos DRED/Debug Layer; no modifica los caminos calientes de emulación (`ABI 11`, `MHMI v1`, `MHPL v1`, `MHPC v2` intactos).

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.071 | 13.87..14.97 | 1.481 | +0.00 % | −26.20 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 14.131 | 13.59..14.55 | 1.425 | +0.43 % | −25.89 % |
| mesh-hybrid C++ `v0.10.4` `mh_fallback` | 19.068 | 18.69..19.92 | 0.839 | +35.51 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.4` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **12.730** | **12.09..13.77** | **0.311** | **−9.53 %** | **−33.24 %** |
| mesh-hybrid C++ `v0.10.4` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 15.185 | 14.29..15.91 | 0.900 | +7.92 % | −20.36 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 70.813 | 69.68..86.79 | 1.450 | +0.00 % | −41.97 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 137.081 | 131.58..140.38 | 1.445 | +93.58 % | +12.34 % |
| mesh-hybrid C++ `v0.10.4` `mh_fallback` | 122.023 | 118.92..149.41 | 0.841 | +72.32 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.4` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **46.757** | **45.58..50.89** | **0.307** | **−33.97 %** | **−61.68 %** |
| mesh-hybrid C++ `v0.10.4` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`) | 58.916 | 58.15..88.68 | 1.198 | −16.80 % | −51.72 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`); `topo_cache` hit/miss en warmup: `mh_fast` `hits=63/misses=1`; `mh_fast_dynamic` y `mh_fast_nofusion` `0/0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| mesh-hybrid C++ `v0.10.4` `mh_fast_nofusion` (`fusion=off`, `topo_cache=off`) | 13.266 | 13.14..14.73 | 1.678 |
| **mesh-hybrid C++ `v0.10.4` `Dynamic` (`topo_cache=off`, `fusion=auto`, `mh_fast_dynamic`)** | **12.145** | **11.89..13.40** | **0.572** |
| **mesh-hybrid C++ `v0.10.4` `Tier-0 Indexed` (`topo_cache=auto`, `fusion=auto`, `mh_fast`)** | **10.408** | **10.41..38.24** | **0.303** |

### 4. `Indirect` (9×9) e `IndirectLarge` (27×30) — `ExecuteIndirect(DISPATCH_MESH)` (validación agnóstica de GPU)

`N=1000`, `warmup=200`, `repeats=5`, `skipped_dispatches=0`; `ExecuteIndirect(DISPATCH_MESH)` no usa `TopologyCache`. Ambas sesiones verifican `direct_reference_match=true` contra `source=warmup_direct_same_session_gpu` (sin hashes hardcodeados).

| Modo | Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | `direct_reference_hash` / Match |
|---|---|---:|---|---:|---:|---|
| `Indirect` (9×9) | `mh_fallback` | 15.012 | 14.89..17.68 | 1.998 | +0.00 % | `0xc8ac65937b9d7649` / `true` (PASS) |
| `Indirect` (9×9) | **`mh_fast`** | **15.170** | **14.90..15.31** | 1.980 | **+1.05 %** | `0xc8ac65937b9d7649` / `true` (PASS) |
| `IndirectLarge` (27×30) | `mh_fallback` | 125.033 | 124.35..126.87 | 2.198 | +0.00 % | `0x46d12c32f7bd7fad` / `true` (PASS) |
| `IndirectLarge` (27×30) | **`mh_fast`** | **55.711** | **55.57..55.85** | 2.003 | **−55.44 %** | `0x46d12c32f7bd7fad` / `true` (PASS) |

### 5. `AsMs` — 9×9 con Amplification Shader (`49.11 %` cull)

`N=500`, `warmup=100`, `repeats=3`, `covered=25976/51044`, hash `0x02441de45ad058c5`, `skipped=0`, `failed=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| `mh_fallback` (`AS+MS`) | **13.133** | **12.46..13.55** | **3.617** |

### 6. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, `80` entradas en `PsoCount=16`) + `pso_cache.bin` v2 + PSO visible real del driver, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` | `rep1` fría (ms) | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `record_ms` med | `first_disp_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.894 | 0.894 | 1.559 | +0.00 % | −22.74 % | 17.810 | 0.093 |
| `ColdStart` / 1 | **`mh_prewarmed`** | **0.567** | **0.567** | **0.741** | **−36.60 %** | **−51.02 %** | 59.118 | 0.151 |
| `ColdStart` / 1 | `mh_cold` | 1.157 | 1.157 | 4.896 | +29.43 % | +0.00 % | 55.661 | 0.151 |
| `ColdStart` / 4 | `meshemu_cold` | 2.610 | 0.653 | 5.280 | +0.00 % | −34.28 % | 18.343 | 0.021 |
| `ColdStart` / 4 | **`mh_prewarmed`** | **1.105** | **0.276** | **1.227** | **−57.66 %** | **−72.17 %** | 56.783 | 0.148 |
| `ColdStart` / 4 | `mh_cold` | 3.972 | 0.993 | 18.018 | +52.15 % | +0.00 % | 55.885 | 0.151 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.438 | 0.590 | 17.095 | +0.00 % | −31.15 % | 19.316 | 0.021 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | **3.644** | **0.228** | **3.644** | **−61.40 %** | **−73.42 %** | 55.890 | 0.157 |
| `ColdStartHeavy` / 16 | `mh_cold` | 13.708 | 0.857 | 67.043 | +45.24 % | +0.00 % | 56.689 | 0.157 |

### 7. Evidencia `ColdStart` con Debug Layer (`-D3D12Debug`)

Verifica la ruta de arranque en frío con Debug Layer activa, `pipeline_lib.bin`/`meta_index.bin`/`pso_cache.bin` y `HARNESS_RS_VIS_ALL=1` (GPUs sin mesh nativo): **`d3d12_debug_layer=true`, `d3d12_infoqueue_errors=0`, `d3d12_infoqueue_warnings=0`** en `mh_prewarmed` y `mh_cold` (assert del script).

| Modo / `PsoCount` | Config | `pso_create_ms` (`repeats=1`) | `per_pso` | `pso_cache` hits | `record_ms` |
|---|---|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 1.743 | 1.743 | n/a | 19.187 |
| `ColdStart` / 1 | **`mh_prewarmed`** | 1.923 | 1.923 | 2 | 91.901 |
| `ColdStart` / 1 | `mh_cold` | 5.180 | 5.180 | 0 | 90.705 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 17.074 | 1.067 | n/a | 23.045 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | 7.870 | 0.492 | 32 | 90.834 |
| `ColdStartHeavy` / 16 | `mh_cold` | 73.663 | 4.604 | 0 | 89.145 |

> **Comparación honesta `v0.10.4` frente a `MeshEmu 0.3.1-beta` y `v0.10.3`:**
> - **`Tier-0 Indexed` (`mh_fast`):** `Standard` **12.730 µs** (−9.53 % vs `MeshEmu` VS 14.071; CPU **0.311** vs 1.481 = **4.76×**), `Large` **46.757 µs** (−33.97 % vs `MeshEmu` VS 70.813; CPU **0.307** vs 1.450 = **4.72×**), `MultiDispatch` **10.408 µs** (CPU **0.303**), `IndirectLarge` **55.711 µs** (−55.44 % vs `mh_fallback` 125.033).
> - **`mh_fallback` en `Large`:** **122.023 µs** (−10.98 % vs `meshemu_fallback` 137.081; frente a `203.409 µs` en `v0.10.3` y `132.548 µs` en `v0.10.0`, vuelve al rango de `v0.10.0`/`v0.10.2`). `Dynamic` `Large` **58.916 µs**, `Standard` **15.185 µs**.
> - **`Indirect`:** `mh_fast` **15.170 µs** (+1.05 % vs `mh_fallback` 15.012; `direct_reference_match=true`); `IndirectLarge` **55.711 µs** (−55.44 % vs `mh_fallback` 125.033); CPU ~1.98–2.20 µs.
> - **`ColdStart` / `ColdStartHeavy`:** `mh_prewarmed` **0.567 / 1.105 / 3.644 ms** (−36.60 % / −57.66 % / −61.40 % vs `meshemu_cold` 0.894 / 2.610 / 9.438; `rep1` fría **0.741 / 1.227 / 3.644 ms**). `record_ms` ~55.89–59.12 ms sigue por encima de `meshemu_cold` (~17.81–19.32 ms), y `mh_cold` (control sin cache) queda +29.43 % / +52.15 % / +45.24 % vs `meshemu_cold`.
> - **Debug Layer (`-D3D12Debug`):** `ColdStart` 1 PSO `mh_prewarmed` 1.923 ms / `mh_cold` 5.180 ms y `ColdStartHeavy` 16 PSOs `mh_prewarmed` 7.870 ms / `mh_cold` 73.663 ms; **0 errores y 0 warnings** en `ID3D12InfoQueue` (incluye los fixes de `GetGPUDescriptorHandleForHeapStart` solo en heaps `SHADER_VISIBLE`, `rawIb` `COMMON`->`UAV` y `HARNESS_RS_VIS_ALL=1`).
> - **Captura OFF:** las repeticiones medidas de los 8 modos tienen `MESH_HYBRID_CAPTURE=0` (`dispatch_events=0` en `capture.jsonl`); `AsMs` y las demos Debug Layer usan warmup capture separado y `capture=off` en reps.

---
# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hotfix `v0.10.3` (ABI 11, vtables + Enhanced Barriers + fix NVIDIA warmer)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-v0103-v1`, `version=v0.10.3`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1) (agnóstico de GPU: sin hashes hardcodeados en `Indirect`/`IndirectLarge`).
> Pasada fresca final `v0.10.3` (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-22T23:42:35Z`—`23:46:00Z`.
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `697dede40b6625751a822f3132045dd472320c8bf8c53af136b77d987e4d5f80` (1 705 984 B), `mesh_warmer.exe` sha256 `be0cfbf6e53eae5c2e716dbaffc1f2715f8a28f03d3912aa2cacbe2e4ad42663` (1 197 568 B).

## Hotfix `v0.10.3` — resultados (22/12/2026)

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.372 | 14.25..15.01 | 1.445 | +0.00 % | −27.73 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 13.934 | 13.53..16.08 | 1.458 | −3.05 % | −29.93 % |
| mesh-hybrid C++ `v0.10.3` `mh_fallback` | 19.885 | 18.97..38.11 | 0.921 | +38.36 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.3` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **13.189** | **12.07..14.29** | **0.292** | **−8.24 %** | **−33.68 %** |
| **mesh-hybrid C++ `v0.10.3` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`)** | 15.258 | 14.17..16.25 | 0.835 | +6.17 % | −23.27 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 73.434 | 72.43..83.40 | 1.452 | +0.00 % | −63.90 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 151.755 | 148.53..167.93 | 1.502 | +106.66 % | −25.39 % |
| mesh-hybrid C++ `v0.10.3` `mh_fallback` | 203.409 | 190.94..215.27 | 0.831 | +177.00 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.3` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **47.043** | **44.97..48.26** | **0.285** | **−35.94 %** | **−76.87 %** |
| **mesh-hybrid C++ `v0.10.3` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`)** | **64.535** | 62.28..70.02 | 1.285 | **−12.12 %** | −68.27 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| mesh-hybrid C++ `v0.10.3` `mh_fast_nofusion` (`fusion=off`, `topo_cache=off`) | 13.524 | 13.27..23.36 | 1.650 |
| **mesh-hybrid C++ `v0.10.3` `Dynamic` (`topo_cache=off`, `fusion=auto`, `mh_fast_dynamic`)** | 12.775 | 12.14..111.77 | 0.603 |
| **mesh-hybrid C++ `v0.10.3` `Tier-0 Indexed` (`topo_cache=auto`, `fusion=auto`, `mh_fast`)** | **10.408** | **10.41..11.10** | **0.297** |

### 4. `Indirect` (9×9) e `IndirectLarge` (27×30) — `ExecuteIndirect(DISPATCH_MESH)` (validación agnóstica de GPU)

`N=1000`, `warmup=200`, `repeats=5`, `skipped_dispatches=0`; `ExecuteIndirect(DISPATCH_MESH)` no usa `TopologyCache`. Ambas sesiones verifican `direct_reference_match=true` contra `source=warmup_direct_same_session_gpu` (sin hashes hardcodeados).

| Modo | Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | `direct_reference_hash` / Match |
|---|---|---:|---|---:|---:|---|
| `Indirect` (9×9) | `mh_fallback` | 14.237 | 13.86..14.95 | 4.262 | +0.00 % | `0xc8ac65937b9d7649` / `true` (PASS) |
| `Indirect` (9×9) | `mh_fast` | 14.283 | 13.95..14.80 | 4.268 | +0.32 % | `0xc8ac65937b9d7649` / `true` (PASS) |
| `IndirectLarge` (27×30) | `mh_fallback` | 147.870 | 132.33..149.21 | 4.313 | +0.00 % | `0x46d12c32f7bd7fad` / `true` (PASS) |
| `IndirectLarge` (27×30) | **`mh_fast`** | **55.617** | **54.78..64.08** | 4.276 | **−62.39 %** | `0x46d12c32f7bd7fad` / `true` (PASS) |

### 5. `AsMs` — 9×9 con Amplification Shader (`49.11 %` cull)

`N=500`, `warmup=100`, `repeats=3`, `covered=25976/51044`, hash `0x02441de45ad058c5`, `skipped=0`, `failed=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| `mh_fallback` (`AS+MS`) | **14.319** | **12.39..14.38** | **3.960** |

### 6. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, `80` entradas en `PsoCount=16`) + `pso_cache.bin` v2 + PSO visible real del driver, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` | `rep1` fría (ms) | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `record_ms` med | `first_disp_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.933 | 0.933 | 1.744 | +0.00 % | −14.00 % | 20.225 | 0.096 |
| `ColdStart` / 1 | **`mh_prewarmed`** | **0.526** | **0.526** | **0.746** | **−43.66 %** | **−51.54 %** | 60.607 | 0.141 |
| `ColdStart` / 1 | `mh_cold` | 1.085 | 1.085 | 5.436 | +16.28 % | +0.00 % | 59.374 | 0.143 |
| `ColdStart` / 4 | `meshemu_cold` | 2.733 | 0.683 | 5.280 | +0.00 % | −26.82 % | 20.327 | 0.096 |
| `ColdStart` / 4 | **`mh_prewarmed`** | **1.093** | **0.273** | **1.392** | **−60.01 %** | **−70.74 %** | 57.935 | 0.142 |
| `ColdStart` / 4 | `mh_cold` | 3.735 | 0.934 | 17.057 | +36.66 % | +0.00 % | 58.594 | 0.143 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.587 | 0.599 | 18.726 | +0.00 % | −35.09 % | 20.454 | 0.023 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | **3.761** | **0.235** | **3.837** | **−60.77 %** | **−74.54 %** | 58.465 | 0.148 |
| `ColdStartHeavy` / 16 | `mh_cold` | 14.770 | 0.923 | 75.658 | +54.06 % | +0.00 % | 58.956 | 0.148 |

> **Comparación honesta `v0.10.3` vs `v0.10.2`, `v0.10.0` y `MeshEmu 0.3.1-beta`:**
> - **Camino rápido `Tier-0 Indexed`:** consistente en todos los modos — `Standard` **13.189 µs** (−8.24 % vs `MeshEmu` VS `14.372`, CPU **0.292** vs `1.445 µs` = **4.95×**), `Large` **47.043 µs** (−35.94 % vs `MeshEmu` VS `73.434`, CPU **0.285** vs `1.452 µs` = **5.09×**), `MultiDispatch` **10.408 µs** / CPU **0.297 µs**, `IndirectLarge` **55.617 µs** (−62.39 % vs `mh_fallback`).
> - **`ColdStart` / `ColdStartHeavy`:** `mh_prewarmed` **0.526 / 1.093 / 3.761 ms** (**−43.7 % / −60.0 % / −60.8 %** vs `meshemu_cold`; `rep1` fría **0.746 / 1.392 / 3.837 ms** = **2.34× / 3.79× / 4.88×** más rápido que `meshemu_cold` y **19.7×** vs `mh_cold` en 16 PSOs). `record_ms` bajó respecto a `v0.10.2` (`~58–61 ms` vs `~79–100 ms`), aunque sigue por encima de `~20 ms` en `meshemu_cold`.
> - **Observaciones a vigilar (sin ocultar):**
>   - `Large mh_fallback` volvió a subir a **`203.409 µs`** (`190.94..215.27 µs`, frente a `177.072 µs` en `v0.10.2`, `132.548 µs` en `v0.10.0` y el spot-check de `152.94 µs`); también `MeshEmu` FALLBACK subió de `138.51` a `151.76 µs` en esta pasada, pero el delta de `mh_fallback` sigue siendo mayor (+177 % vs +107 % sobre `MeshEmu` VS) y merece perfilado dedicado.
>   - `Indirect` e `IndirectLarge` registran **~4.27–4.31 µs CPU/disp** (vs `~1.88 µs` en `v0.10.2`), sin afectar al tiempo GPU (`14.283` / `55.617 µs`).

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hotfix `v0.10.2` (ABI 11, compatibilidad real-world)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-v0102-v1`, `version=v0.10.2`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final `v0.10.2` (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-22T19:36:08Z`—`19:39:47Z`.
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `92098a56c0158ea9bf085eed5beece2a47a8705319345091ccfd76227a6609c2` (1 547 264 B), `mesh_warmer.exe` sha256 `3e6f014ef74ad405a81baa0378ca72bd05e5e4b8243127f3dce43a859eb7ad9d` (1 159 680 B).

## Hotfix `v0.10.2` — resultados (22/12/2026)

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.046 | 13.64..14.55 | 1.460 | +0.00 % | −27.63 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 13.973 | 13.67..14.84 | 1.434 | −0.52 % | −28.01 % |
| mesh-hybrid C++ `v0.10.2` `mh_fallback` | 19.410 | 17.86..20.31 | 0.869 | +38.19 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.2` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **12.438** | **12.31..13.52** | **0.276** | **−11.45 %** | **−35.92 %** |
| **mesh-hybrid C++ `v0.10.2` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`)** | 14.341 | 13.86..15.60 | 0.859 | +2.10 % | −26.12 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs `mh_fallback` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 72.580 | 69.02..74.73 | 1.482 | +0.00 % | −59.01 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 138.506 | 134.01..165.28 | 1.436 | +90.83 % | −21.78 % |
| mesh-hybrid C++ `v0.10.2` `mh_fallback` | 177.072 | 169.80..185.54 | 0.856 | +143.97 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.2` `Tier-0 Indexed` (`topo_cache=auto`, `mh_fast`)** | **46.653** | **45.16..48.80** | **0.281** | **−35.72 %** | **−73.65 %** |
| **mesh-hybrid C++ `v0.10.2` `Dynamic` (`topo_cache=off`, `mh_fast_dynamic`)** | **60.075** | 57.35..61.86 | 1.191 | **−17.23 %** | −66.07 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| mesh-hybrid C++ `v0.10.2` `mh_fast_nofusion` (`fusion=off`, `topo_cache=off`) | 15.352 | 13.27..18.73 | 1.663 |
| **mesh-hybrid C++ `v0.10.2` `Dynamic` (`topo_cache=off`, `fusion=auto`, `mh_fast_dynamic`)** | 11.949 | 11.83..12.25 | 0.597 |
| **mesh-hybrid C++ `v0.10.2` `Tier-0 Indexed` (`topo_cache=auto`, `fusion=auto`, `mh_fast`)** | **10.408** | **10.41..10.56** | **0.284** |

### 4. `Indirect` (9×9) e `IndirectLarge` (27×30) — `ExecuteIndirect(DISPATCH_MESH)`

`N=1000`, `warmup=200`, `repeats=5`, `skipped_dispatches=0`; `ExecuteIndirect(DISPATCH_MESH)` no usa `TopologyCache`.

| Modo | Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | Píxeles |
|---|---|---:|---|---:|---:|---|
| `Indirect` (9×9) | `mh_fallback` | 15.421 | 14.48..15.44 | 1.857 | +0.00 % | PASS (`0xc8ac65937b9d7649`) |
| `Indirect` (9×9) | `mh_fast` | 15.446 | 13.91..16.54 | 1.889 | +0.16 % | PASS (`0xc8ac65937b9d7649`) |
| `IndirectLarge` (27×30) | `mh_fallback` | 137.924 | 123.43..151.28 | 1.868 | +0.00 % | PASS (`0x46d12c32f7bd7fad`) |
| `IndirectLarge` (27×30) | **`mh_fast`** | **54.605** | **53.84..55.72** | 1.879 | **−60.41 %** | PASS (`0x46d12c32f7bd7fad`) |

### 5. `AsMs` — 9×9 con Amplification Shader (`49.11 %` cull)

`N=500`, `warmup=100`, `repeats=3`, `covered=25976/51044`, hash `0x02441de45ad058c5`, `skipped=0`, `failed=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp |
|---|---:|---|---:|
| `mh_fallback` (`AS+MS`) | **13.702** | **13.30..17.94** | **3.548** |

### 6. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, `80` entradas en `PsoCount=16`) + `pso_cache.bin` v2 + PSO visible real del driver (`v0.10.2`), `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` | `rep1` fría (ms) | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `record_ms` med | `first_disp_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.929 | 0.929 | 1.608 | +0.00 % | −34.19 % | 20.701 | 0.095 |
| `ColdStart` / 1 | **`mh_prewarmed`** | **0.709** | **0.709** | **0.703** | **−23.74 %** | **−49.81 %** | 94.859 | 0.140 |
| `ColdStart` / 1 | `mh_cold` | 1.412 | 1.412 | 4.913 | +51.96 % | +0.00 % | 99.618 | 0.141 |
| `ColdStart` / 4 | `meshemu_cold` | 2.637 | 0.659 | 5.206 | +0.00 % | −56.33 % | 21.776 | 0.095 |
| `ColdStart` / 4 | **`mh_prewarmed`** | **1.283** | **0.321** | **1.283** | **−51.35 %** | **−78.75 %** | 100.256 | 0.143 |
| `ColdStart` / 4 | `mh_cold` | 6.039 | 1.510 | 20.330 | +129.00 % | +0.00 % | 98.609 | 0.143 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.371 | 0.586 | 17.184 | +0.00 % | −38.66 % | 22.215 | 0.096 |
| `ColdStartHeavy` / 16 | **`mh_prewarmed`** | **3.710** | **0.232** | **3.710** | **−60.41 %** | **−75.71 %** | 79.345 | 0.147 |
| `ColdStartHeavy` / 16 | `mh_cold` | 15.277 | 0.955 | 68.704 | +63.03 % | +0.00 % | 80.358 | 0.148 |

> **Comparación honesta `v0.10.2` vs `v0.10.0` y `MeshEmu 0.3.1-beta`:**
> - **Camino rápido `Tier-0 Indexed`:** iguala o mejora a `v0.10.0` — `Standard` **12.438 µs** (vs 12.998 `v0.10.0`, **−11.45 %** vs `MeshEmu` VS `14.046`, CPU **0.276** vs `1.460 µs`), `Large` **46.653 µs** (vs 46.810 `v0.10.0`, **−35.72 %** vs `MeshEmu` VS `72.580`, CPU **0.281** vs `1.482 µs`), `MultiDispatch` **10.408 µs** / CPU **0.284 µs**, `IndirectLarge` **54.605 µs** (vs 57.24 `v0.10.0`, **−60.41 %** vs `mh_fallback`).
> - **`Dynamic` (`topo_cache=off`):** `Standard` **14.341 µs** (vs 16.799 `v0.10.0`), `Large` **60.075 µs** (vs 59.669 `v0.10.0`, **−17.23 %** vs `MeshEmu` VS), `MultiDispatch` **11.949 µs** (vs 11.814 `v0.10.0`).
> - **Notas de transparencia (regresiones observables en esta pasada):**
>   - `Large` `mh_fallback` midió `177.072 µs` (vs `132.548 µs` en `v0.10.0`), mientras que `IndirectLarge` `mh_fallback` se mantuvo en `137.924 µs`; conviene vigilarlo en la próxima pasada/perfilado.
>   - En `ColdStart`, `pso_create_ms` sigue dominando claramente a `MeshEmu` (**−23.7 % / −51.3 % / −60.4 %** mediana; `rep1` fría **0.703 / 1.283 / 3.710 ms** vs `1.608 / 5.206 / 17.184 ms` = **2.29× / 4.06× / 4.63×** más rápido, y **18.5×** vs `mh_cold` en 16 PSOs), pero `record_ms` subió a `~79–100 ms` (vs `~21–22 ms` `meshemu_cold`) y `first_dispatch_gpu_ms` a `~0.140–0.148 ms` (vs `~0.095 ms`).

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 9 (`v0.10.0`, paridad `mesh-hybrid-rs v0.10.0`: Tier-0 Indexed + TopologyCache VRAM)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-hito9-v1`, `version=v0.10.0`, `abi=11`, `sanitized=true`; **0 rutas locales / hostname**).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final Hito 9 (9 ejecuciones en secuencia, 8 modos, `MESH_HYBRID_CAPTURE=0` en repeticiones medidas):
> `2026-12-21T23:51:30Z`—`2026-12-22T01:45:35Z` (`AsMs` re-ejecutado aislado para medir con `capture=off` en reps).
> Host: Windows 10 IoT Enterprise LTSC `10.0.19044`, **AMD Radeon (TM) Graphics** (`MeshShaderTier=0` real, `HighestShaderModel=0x67`), Agility SDK `D3D12Core.dll` 1.618.3.
> Binarios C++: `d3d12.dll` sha256 `79108f6495595d877041594aae0d5aa649f8893b7eba1add30a16446687c07cf` (1 481 728 B), `mesh_warmer.exe` sha256 `f21bf6a0e767c45f58c0271b56647fdb765a7d7050de93b9b29f8b0085994e04`.
> Referencia Rust `v0.10.0` (`refs/mesh-hybrid-rs`, commit `affa8fe`): datos de `docs/benchmark_hito6_results.json` (`d3d12.dll` sha256 `4bc19a577accd5c51827186810751a2c8104bf8b72d5e9b5b443f41c66a3e1b5`).

## Hito 9 — resultados (`v0.10.0`, 22/12/2026)

`Tier-0 Indexed` (`MESH_HYBRID_TOPO_CACHE=auto`, por defecto) y `Dynamic` (`MESH_HYBRID_TOPO_CACHE=off`) se reportan como **filas explícitas** para mesh-hybrid C++ y para la referencia Rust `v0.10.0`.

### 1. `Standard` — 9×9 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs C++ `mh_fast` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 14.117 | 13.64..14.42 | 1.486 | +0.00 % | +8.61 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 14.280 | 13.68..14.74 | 1.475 | +1.16 % | +9.87 % |
| mesh-hybrid C++ `v0.10.0` `mh_fallback` | 19.011 | 18.28..19.61 | 0.842 | +34.67 % | +46.26 % |
| **mesh-hybrid C++ `v0.10.0` `Tier-0 Indexed` (topo_cache=auto, `mh_fast`)** | 12.998 | 12.84..13.63 | 0.280 | −7.93 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.0` `Dynamic` (topo_cache=off, `mh_fast_dynamic`)** | 16.799 | 13.72..17.82 | 0.817 | +19.00 % | +29.25 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_fallback` (packed FP16) | 18.117 | 17.03..19.64 | 0.518 | +28.33 % | +39.38 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Tier-0 Indexed` (topo_cache=auto)** | 11.469 | 10.41..11.63 | 0.377 | −18.76 % | −11.76 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Dynamic` (topo_cache=off)** | 12.991 | 11.85..14.61 | 0.515 | −7.97 % | −0.05 % |

### 2. `Large` — 27×30 directo

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `skipped_dispatches=0`, `failed_files=0`; todas las configs **PASS** contra la referencia CPU determinista (`max_channel_delta=1/255`, `big>2/255=0`).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs C++ `mh_fast` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode | 70.512 | 70.21..71.19 | 1.411 | +0.00 % | +50.64 % |
| `MeshEmu 0.3.1-beta` FALLBACK | 138.959 | 135.84..156.56 | 1.528 | +97.07 % | +196.86 % |
| mesh-hybrid C++ `v0.10.0` `mh_fallback` | 132.548 | 130.98..151.69 | 0.842 | +87.98 % | +183.16 % |
| **mesh-hybrid C++ `v0.10.0` `Tier-0 Indexed` (topo_cache=auto, `mh_fast`)** | 46.810 | 46.75..47.35 | 0.284 | −33.61 % | +0.00 % |
| **mesh-hybrid C++ `v0.10.0` `Dynamic` (topo_cache=off, `mh_fast_dynamic`)** | 59.669 | 59.04..62.18 | 1.217 | −15.38 % | +27.47 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_fallback` (packed FP16) | 128.438 | 118.73..135.24 | 0.537 | +82.15 % | +174.38 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Tier-0 Indexed` (topo_cache=auto)** | 47.011 | 45.67..49.74 | 0.380 | −33.33 % | +0.43 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Dynamic` (topo_cache=off)** | 60.011 | 59.61..71.06 | 0.805 | −14.89 % | +28.20 % |

### 3. `MultiDispatch` — 9×9 directo (`N=32`, `warmup=32`, `repeats=5`, hash `0xc8ac65937b9d7649`)

Todas las configs **PASS** (`max_channel_delta=1/255`, `big>2/255=0`). `mh_fast` (Tier-0 Indexed) usa `topo_cache` (`topo_cache_hits=8`, `topo_cache_misses=1` en warmup) y `mh_fast_dynamic`/`mh_fast_nofusion` (`topo_cache=off`) muestran `barrier_fusion_flushes=2` y `topo_cache_hits+misses=0`.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `MeshEmu` VS | Δ GPU vs C++ `mh_fast` |
|---|---:|---|---:|---:|---:|
| `MeshEmu 0.3.1-beta` VS-mode (ref. benchmark Rust) | 15.226 | 13.42..29.36 | 1.416 | +0.00 % | +46.30 % |
| mesh-hybrid C++ `v0.10.0` `mh_fast_nofusion` (fusion=off, topo_cache=off) | 13.130 | 13.13..13.14 | 1.544 | −13.77 % | +26.16 % |
| **mesh-hybrid C++ `v0.10.0` `Dynamic` (topo_cache=off, fusion=auto, `mh_fast_dynamic`)** | 11.814 | 11.78..12.02 | 0.519 | −22.41 % | +13.51 % |
| **mesh-hybrid C++ `v0.10.0` `Tier-0 Indexed` (topo_cache=auto, fusion=auto, `mh_fast`)** | 10.408 | 10.41..32.94 | 0.278 | −31.65 % | +0.00 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Tier-0 Indexed` (topo_cache=auto, fusion=auto)** | 10.408 | 10.41..10.70 | 0.450 | −31.65 % | +0.00 % |
| **mesh-hybrid-rs Rust `v0.10.0` `Dynamic` (topo_cache=off, fusion=auto)** | 11.629 | 11.62..23.98 | 0.359 | −23.63 % | +11.73 % |

Nota honesta: `mh_fast` rep3 = `32.94 µs` (outlier de ruido iGPU; mediana `10.41 µs`). El benchmark Rust de referencia solo mide `Tier-0 Indexed`/`Dynamic` en `MultiDispatch` (no `rs_fallback`).

### 4. `Indirect` — 9×9 (`ExecuteIndirect(DISPATCH_MESH)`)

`N=1000`, `warmup=200`, `repeats=5`, hash `0xc8ac65937b9d7649`, `execute_indirect_mesh_events=1`, `dispatch_events=0`, `variant_fast_count=8`, `indirect_fast_evidence=true`, `skipped_dispatches=0`. `ExecuteIndirect(DISPATCH_MESH)` **no usa `TopologyCache`** (solo `DispatchMesh` directo), por lo que la fila `Dynamic (topo_cache=off)` no aplica en estos modos.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | Δ GPU vs Rust `rs_fast` |
|---|---:|---|---:|---:|---:|
| mesh-hybrid C++ `v0.10.0` `mh_fallback` (Tier-1 FP16) | 15.365 | 14.76..15.56 | 1.917 | +0.00 % | +10.27 % |
| **mesh-hybrid C++ `v0.10.0` `mh_fast` (R16, Sin `TopologyCache`)** | 14.735 | 14.34..15.59 | 1.917 | −4.10 % | +5.76 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_fallback` | 15.011 | 13.85..15.51 | 1.909 | −2.30 % | +7.74 % |
| **mesh-hybrid-rs Rust `v0.10.0` `rs_fast`** | 13.933 | 13.82..17.54 | 1.897 | −9.32 % | +0.00 % |

### 5. `IndirectLarge` — 27×30 (`ExecuteIndirect(DISPATCH_MESH)`)

`N=1000`, `warmup=200`, `repeats=5`, hash `0x46d12c32f7bd7fad`, `execute_indirect_mesh_events=1`, `dispatch_events=0`, `variant_fast_count=8`, `indirect_fast_evidence=true`, `skipped_dispatches=0`. `ExecuteIndirect(DISPATCH_MESH)` **no usa `TopologyCache`** (solo `DispatchMesh` directo), por lo que la fila `Dynamic (topo_cache=off)` no aplica en estos modos.

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs `mh_fallback` | Δ GPU vs Rust `rs_fast` |
|---|---:|---|---:|---:|---:|
| mesh-hybrid C++ `v0.10.0` `mh_fallback` (Tier-1 FP16) | 123.561 | 122.48..125.10 | 1.861 | +0.00 % | +120.30 % |
| **mesh-hybrid C++ `v0.10.0` `mh_fast` (R16, Sin `TopologyCache`)** | 57.243 | 56.19..59.85 | 1.832 | −53.67 % | +2.06 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_fallback` | 124.153 | 119.70..125.11 | 1.931 | +0.48 % | +121.36 % |
| **mesh-hybrid-rs Rust `v0.10.0` `rs_fast`** | 56.087 | 54.89..56.67 | 1.883 | −54.61 % | +0.00 % |

### 6. `AsMs` (9×9, `AS + MS`, culling 49.11%, `N=500`, `warmup=100`, `repeats=3`, hash `0x02441de45ad058c5`)

Repeticiones medidas con `MESH_HYBRID_CAPTURE=0` (`capture="off_reps"`, `reps_dispatch_events_max=0`); warmup de evidencia con `MESH_HYBRID_CAPTURE=1` (`emulated_dispatches=1`, `skipped=0`, `failed_files=0`). `covered=25976/51044` (49.11% cull).

| Config | GPU µs/disp (mediana) | Min..Max | CPU µs/disp | Δ GPU vs Rust `rs_asms` |
|---|---:|---|---:|---:|
| mesh-hybrid C++ `v0.10.0` `mh_fallback` (`AS+MS`) | 12.503 | 12.28..12.91 | 3.399 | +8.89 % |
| **mesh-hybrid-rs Rust `v0.10.0` `rs_asms`** | 11.482 | 11.32..11.77 | 3.202 | +0.00 % |
| mesh-hybrid C++ Hito 8B `cpp_asms` (ref. Rust) | 13.604 | 13.55..14.06 | 3.520 | +18.48 % |

### 7. `ColdStart` (`PsoCount=1/4`) y `ColdStartHeavy` (`PsoCount=16`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1) + `EmuStandInPso` + `pso_cache.bin` v2, `0` blobs rechazados; `dxil_parses=0`. En las repeticiones medidas `MESH_HYBRID_CAPTURE=0` (`dispatch_mesh_events=0`); la evidencia `topo_cache hit=8 / miss=1` proviene del warmup capture (`mh_prewarmed`/`mh_cold`).

### `ColdStart` — `PsoCount=1` (`repeats=5`)

| Config | `pso_create_ms` mediana | `per_pso` mediana | `first_dispatch_gpu_ms` | Δ vs `meshemu_cold` | Δ vs `mh_cold` |
|---|---:|---:|---:|---:|---:|
| `MeshEmu 0.3.1-beta` `meshemu_cold` | 0.978 | 0.978 | 0.024 | +0.00 % | −24.45 % |
| **mesh-hybrid C++ `v0.10.0` `mh_prewarmed`** | 0.597 | 0.597 | 0.141 | −38.97 % | −53.89 % |
| mesh-hybrid C++ `v0.10.0` `mh_cold` | 1.295 | 1.295 | 0.043 | +32.36 % | +0.00 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_cold` | 1.197 | 1.197 | 0.148 | +22.34 % | −7.57 % |
| **mesh-hybrid-rs Rust `v0.10.0` `rs_prewarmed`** | 0.477 | 0.477 | 0.149 | −51.21 % | −63.14 % |

### `ColdStart` — `PsoCount=4` (`repeats=5`)

| Config | `pso_create_ms` mediana | `per_pso` mediana | `first_dispatch_gpu_ms` | Δ vs `meshemu_cold` | Δ vs `mh_cold` |
|---|---:|---:|---:|---:|---:|
| `MeshEmu 0.3.1-beta` `meshemu_cold` | 2.583 | 0.646 | 0.098 | +0.00 % | −31.05 % |
| **mesh-hybrid C++ `v0.10.0` `mh_prewarmed`** | 1.134 | 0.284 | 0.146 | −56.08 % | −69.72 % |
| mesh-hybrid C++ `v0.10.0` `mh_cold` | 3.746 | 0.936 | 0.148 | +45.03 % | +0.00 % |

### `ColdStartHeavy` — `PsoCount=16` (`repeats=3`)

| Config | `pso_create_ms` mediana | `per_pso` mediana | `first_dispatch_gpu_ms` | Δ vs `meshemu_cold` | Δ vs `mh_cold` |
|---|---:|---:|---:|---:|---:|
| `MeshEmu 0.3.1-beta` `meshemu_cold` | 9.267 | 0.579 | 0.098 | +0.00 % | −30.72 % |
| **mesh-hybrid C++ `v0.10.0` `mh_prewarmed`** | 3.505 | 0.219 | 0.153 | −62.18 % | −73.80 % |
| mesh-hybrid C++ `v0.10.0` `mh_cold` | 13.376 | 0.836 | 0.154 | +44.34 % | +0.00 % |
| mesh-hybrid-rs Rust `v0.10.0` `rs_cold` | 13.069 | 0.817 | 0.143 | +41.02 % | −2.30 % |
| **mesh-hybrid-rs Rust `v0.10.0` `rs_prewarmed`** | 3.379 | 0.211 | 0.154 | −63.54 % | −74.74 % |

### 8. Muestras oficiales `D3D12MeshShaders` (4/4, 8 s, `CAPTURE=1`, `skip=0`)

- **`MeshletRender`:** `OK`, `dispatch_mesh=22` eventos (throttling), `FAST=30` líneas de log (`topo_cache miss=3` + `hit=27` registrados; `DiagLog` limita a 8 por mensaje), `count=Some(275454)`, `dispatch_seq` máximo `437` (captura ON), `failed_files=0`. Con `MESH_HYBRID_CAPTURE=0`: **60 fps sostenidos** tras el arranque (50 fps a los 4 s, 60 fps a los 6-8 s) → **~460 frames en 8 s** (~1380 `DispatchMesh`; 3 por frame), en línea con Rust `v0.10.0` (`FAST=1389`).
- **`MeshletInstancing`:** `OK`, `dispatch_mesh=24`, `emulated=24`, `FAST=9` líneas (`topo_cache miss=1 / hit=8` registrados, `count=Some(68436)`), `failed_files=0`.
- **`MeshletCull`:** `OK`, `dispatch_mesh=55`, `emulated=55`, `FALLBACK=9` líneas, `convert_ok=4`, `failed_files=0`.
- **`DynamicLOD`:** `OK`, `dispatch_mesh=16`, `emulated=16`, `FALLBACK=8` líneas, `convert_ok=1`, `failed_files=0`.
- Validación: `scripts/validate_samples.ps1 -Config Release -TimeoutSec 8` → `ok=true`, `hard_failures=[]`, `skipped=0`.

### Notas honestas (Hito 9)

- **`Tier-0 Indexed` C++ vs Rust `v0.10.0`:** `Large` **paridad** (`46.81` vs `47.01 µs`, −0.43 %); `MultiDispatch` **paridad** (`10.408` vs `10.4075 µs`); `Standard` C++ `13.00` vs Rust `11.47 µs` (+13.33 %). `Dynamic (topo_cache=off)`: `Large` `59.67` vs `60.01 µs` (−0.57 %); `MultiDispatch` `11.81` vs `11.63 µs` (+1.59 %).
- **Variabilidad iGPU:** `mh_fast_dynamic` en `Standard` tiene mediana `16.80 µs` con mínimo `13.72 µs` (valor del smoke previo); `mh_fast` en `MultiDispatch` tiene un outlier `32.94 µs` en rep3 (mediana `10.41 µs`).
- **`mh_fast` vs `MeshEmu` VS:** `Standard` −7.93 %, `Large` −33.61 %; CPU `0.28 µs` vs `1.41-1.49 µs`. `mh_fallback` en `Large` `132.55` vs `meshemu_fallback` `138.96` (−4.61 %).
- **ColdStart:** `mh_prewarmed` `0.597 / 1.134 / 3.505 ms` (−38.97 % / −56.08 % / −62.18 % vs `meshemu_cold`), frente a Rust `rs_prewarmed` `0.477 / 3.379 ms` en `PsoCount=1/16`. `mh_cold` sigue siendo más lento que `meshemu_cold` en `PsoCount=1` (`1.295` vs `0.978 ms`) y `ColdStartHeavy` (`13.376` vs `9.267 ms`).
- **AsMs / Indirect:** C++ `AsMs` `12.50 µs` vs Rust `11.48 µs` (+8.89 %); `Indirect` `14.74` vs Rust `13.93 µs` (+5.76 %); `IndirectLarge` `57.24` vs Rust `56.09 µs` (+2.06 %).
- **Captura OFF:** todas las repeticiones medidas de los 8 modos tienen `MESH_HYBRID_CAPTURE=0` y `dispatch_mesh_events=0` en su `capture.jsonl`; `AsMs` se re-midió aislado con `capture=off` en reps y warmup capture separado.

---
# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 8B (`v0.9.0`, paridad `mesh-hybrid-rs v0.9.0`: Tier-1 FP16 + Tier-0 Pull-VS)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-hito8b-v1`, `version=v0.9.0`).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final Hito 8B (9 ejecuciones en secuencia, 8 modos):
> `2026-12-21T18:54:14Z`–`18:57:26Z`. Host: Windows 10, **AMD Radeon (TM) Graphics**
> (`MeshShaderTier=0`, Agility SDK `D3D12Core.dll` 1.618.3).
> Binarios: `d3d12.dll` sha256 `cebc5c99ee381d9c77064f3b2cf5f59fbd7ed33d872840ef02485f8591728376`,
> `mesh_warmer.exe` sha256 `3ee84e76c84d3ac67e1b1d38387ce27363494ae7eec9d3badecbda68056900df`.

## Hito 8B — resultados (`v0.9.0`, 21/12/2026)

### A. `Standard` (9×9), `Large` (27×30), `Indirect` (9×9), `IndirectLarge` (27×30), `MultiDispatch` (9×9, N=32) y `AsMs` (9×9, 49.11% AS cull)

`N=1000` (`AsMs`: `N=500`, `MultiDispatch`: `N=32`), `repeats=5` intercaladas (`AsMs`: `repeats=3`), `skipped_dispatches=0`, `failed_files=0`. Todas las configuraciones **PASS** con hashes exactos (`0xc8ac65937b9d7649` en 9×9; `0x46d12c32f7bd7fad` en 27×30; `0x02441de45ad058c5` en `AsMs`). `mh_fallback` usa **Tier-1 Packed Vertex Scratch FP16** (`MESH_HYBRID_PACKED_ATTR=auto`, `vertex_bytes` `24 -> 20 B`).

| Modo | Config | GPU µs/disp (mediana) | Min | Max | Δ vs `meshemu_vs` | Δ vs `mh_fallback` | CPU µs/disp |
|---|---|---:|---:|---:|---:|---:|---:|
| `Standard` | `meshemu_vs` | 13.95 | 13.65 | 14.21 | 0.00% | −19.95% | 1.56 |
| `Standard` | `meshemu_fallback` | 13.99 | 13.89 | 15.59 | +0.29% | −19.72% | 1.57 |
| `Standard` | `mh_fallback` (Tier-1 FP16) | 17.42 | 16.59 | 19.49 | +24.93% | 0.00% | 0.89 |
| `Standard` | `mh_fast` | **12.75** | **12.42** | 14.97 | **−8.58%** | **−26.82%** | **0.85** |
| `Large` | `meshemu_vs` | 71.43 | 69.52 | 76.04 | 0.00% | −39.98% | 1.41 |
| `Large` | `meshemu_fallback` | 132.69 | 129.37 | 141.92 | +85.77% | +11.50% | 1.41 |
| `Large` | `mh_fallback` (Tier-1 FP16) | **119.00** *(−10.3% vs MeshEmu FB)* | 111.66 | 135.25 | +66.61% | 0.00% | 0.80 |
| `Large` | `mh_fast` | **57.74** | **57.61** | 58.94 | **−19.16%** | **−51.48%** | **0.80** |
| `Indirect` | `mh_fallback` (Tier-1 FP16) | 16.02 | 15.00 | 16.34 | n/a | 0.00% | 1.90 |
| `Indirect` | `mh_fast` | **15.67** | **14.54** | 18.32 | n/a | **−2.20%** | 1.89 |
| `IndirectLarge` | `mh_fallback` (Tier-1 FP16) | **121.78** *(−11.5% vs Hito 8A)* | 117.47 | 134.04 | n/a | 0.00% | 1.88 |
| `IndirectLarge` | `mh_fast` | **54.92** | **54.38** | 57.57 | n/a | **−54.90%** | 1.88 |
| `MultiDispatch` | `mh_fast_nofusion` (`fusion=off`) | 13.27 | 13.27 | 43.24 | n/a | n/a | 1.55 |
| `MultiDispatch` | `mh_fast` (`fusion=auto`) | **11.81** | **11.74** | 11.91 | n/a | **−11.00%** vs `off` | **0.49** (**3.16×**) |
| `AsMs` | `mh_fallback` (`AS+MS`) | **12.70** | **11.94** | 18.50 | n/a | n/a | 7.43 |

### B. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1, 5 stages por PSO incluyendo `VsTier0`: `80` entradas en `PsoCount=16`) + `EmuStandInPso` ligero + `pso_cache.bin` v2, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` mediana | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `first_dispatch_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 1.011 | 1.011 | 0.00% | −14.35% | 0.096 |
| `ColdStart` / 1 | `mh_prewarmed` | **0.539** | **0.539** | **−46.63%** | **−54.29%** | 0.092 |
| `ColdStart` / 1 | `mh_cold` | 1.180 | 1.180 | +16.75% | 0.00% | 0.093 |
| `ColdStart` / 4 | `meshemu_cold` | 2.662 | 0.665 | 0.00% | −32.80% | 0.021 |
| `ColdStart` / 4 | `mh_prewarmed` | **1.252** | **0.313** | **−52.98%** | **−68.40%** | 0.093 |
| `ColdStart` / 4 | `mh_cold` | 3.961 | 0.990 | +48.81% | 0.00% | 0.093 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.621 *(max 18.12 ms)* | 0.601 | 0.00% | −31.92% | 0.098 |
| `ColdStartHeavy` / 16 | `mh_prewarmed` | **3.517** *(rep1 **5.83 ms**)* | **0.220** | **−63.44%** | **−75.11%** | 0.092 |
| `ColdStartHeavy` / 16 | `mh_cold` | 14.133 *(rep1 77.09 ms)* | 0.883 | +46.89% | 0.00% | 0.093 |

> **Impacto Hito 8B frente a `MeshEmu 0.3.1-beta` y Hito 8A:**
> - **Tier-1 Packed Vertex Scratch FP16** recorta `mh_fallback` en `Large` de `131.16` a **`119.00 µs`** (−9.3 %, superando además a `meshemu_fallback` `132.69 µs` en **−10.3 %**) y en `IndirectLarge` de `137.66` a **`121.78 µs`** (−11.5 %), con `max_delta=0` en píxeles.
> - **`mh_fast`** mejora frente a `MeshEmu VS` en `Standard` (**−8.58 % GPU**, **1.84× CPU**), `Large` (**−19.16 % GPU**, **1.76× CPU**), `MultiDispatch` (**11.81 µs GPU**, **0.49 µs CPU** = **3.16×** vs `fusion=off`), y en `ColdStart`/`ColdStartHeavy` (**−46.6 % / −53.0 % / −63.4 %** frente a `meshemu_cold`, **13.2×** más rápido en `rep1` frío vs `mh_cold`, aun precalentando la 5ª etapa `VsTier0`).

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 8A (`v0.9.0-alpha.0`, `meta_index.bin` + `EmuStandInPso` + `Barrier Fusion`)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-hito8a-v1`).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final Hito 8A (9 ejecuciones en secuencia, 8 modos):
> `2026-12-21T18:16:17Z`–`18:19:26Z`. Host: Windows 10, **AMD Radeon (TM) Graphics**
> (`MeshShaderTier=0`, Agility SDK `D3D12Core.dll` 1.618.3).
> Binarios: `d3d12.dll` sha256 `1a9eda40eb39db8027a7913d6ebd5b8d8ddf2c72431fc13562775a496a0b8a08`,
> `mesh_warmer.exe` sha256 `9d317822d7e80ee3701575325db2dd28105ed14198a8e0601f2b81fe0604a68c`.

## Hito 8A — resultados (21/12/2026)

### A. `Standard` (9×9), `Large` (27×30), `Indirect` (9×9), `IndirectLarge` (27×30), `MultiDispatch` (9×9, N=32) y `AsMs` (9×9, 49.11% AS cull)

`N=1000` (`AsMs`: `N=500`, `MultiDispatch`: `N=32`), `repeats=5` intercaladas (`AsMs`: `repeats=3`), `skipped_dispatches=0`, `failed_files=0`. Todas las configuraciones **PASS** con hashes exactos (`0xc8ac65937b9d7649` en 9×9; `0x46d12c32f7bd7fad` en 27×30; `0x02441de45ad058c5` en `AsMs`).

| Modo | Config | GPU µs/disp (mediana) | Min | Max | Δ vs `meshemu_vs` | Δ vs `mh_fallback` | CPU µs/disp |
|---|---|---:|---:|---:|---:|---:|---:|
| `Standard` | `meshemu_vs` | 13.95 | 13.69 | 14.44 | 0.00% | −24.26% | 1.57 |
| `Standard` | `meshemu_fallback` | 14.42 | 13.63 | 15.08 | +3.36% | −21.72% | 1.55 |
| `Standard` | `mh_fallback` | 18.42 | 18.11 | 19.19 | +32.03% | 0.00% | 0.85 |
| `Standard` | `mh_fast` | **12.81** | **11.85** | 12.97 | **−8.18%** | **−30.46%** | **0.85** |
| `Large` | `meshemu_vs` | 71.62 | 69.91 | 72.93 | 0.00% | −45.39% | 1.40 |
| `Large` | `meshemu_fallback` | 139.16 | 136.33 | 150.32 | +94.30% | +6.11% | 1.40 |
| `Large` | `mh_fallback` | 131.16 | 127.48 | 138.72 | +83.12% | 0.00% | 0.78 |
| `Large` | `mh_fast` | **58.51** | **57.25** | 59.19 | **−18.32%** | **−55.39%** | **0.79** |
| `Indirect` | `mh_fallback` | 15.99 | 14.72 | 18.66 | n/a | 0.00% | 1.95 |
| `Indirect` | `mh_fast` | **15.12** | **14.24** | 15.41 | n/a | **−5.45%** | 1.88 |
| `IndirectLarge` | `mh_fallback` | 137.66 | 130.41 | 149.19 | n/a | 0.00% | 1.91 |
| `IndirectLarge` | `mh_fast` | **55.88** | **55.12** | 56.16 | n/a | **−59.41%** | 1.89 |
| `MultiDispatch` | `mh_fast_nofusion` (`fusion=off`) | 13.27 | 13.27 | 20.99 | n/a | n/a | 1.73 |
| `MultiDispatch` | `mh_fast` (`fusion=auto`) | **11.82** | **11.77** | 11.99 | n/a | **−10.93%** vs `off` | **0.52** (**3.33×**) |
| `AsMs` | `mh_fallback` (`AS+MS`) | **12.59** | **11.60** | 27.77 | n/a | n/a | 7.23 |

### B. `ColdStart` (`PsoCount=1/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`meta_index.bin` (`MHMI` v1) + `pipeline_lib.bin` (`MHPL` v1) + `EmuStandInPso` ligero + `pso_cache.bin` v2, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` mediana | Δ vs `meshemu_cold` | Δ vs `mh_cold` | `first_dispatch_gpu_ms` |
|---|---|---:|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 1.057 | 1.057 | 0.00% | −4.09% | 0.099 |
| `ColdStart` / 1 | `mh_prewarmed` | **0.324** (−75.6% vs v0.8.0) | **0.324** | **−69.36%** | **−70.61%** | 0.093 |
| `ColdStart` / 1 | `mh_cold` | 1.102 | 1.102 | +4.26% | 0.00% | 0.093 |
| `ColdStart` / 4 | `meshemu_cold` | 2.691 | 0.673 | 0.00% | −19.44% | 0.095 |
| `ColdStart` / 4 | `mh_prewarmed` | **0.814** (−78.8% vs v0.8.0) | **0.203** | **−69.76%** | **−75.64%** | 0.083 |
| `ColdStart` / 4 | `mh_cold` | 3.340 | 0.835 | +24.14% | 0.00% | 0.021 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 9.689 | 0.606 | 0.00% | −22.14% | 0.097 |
| `ColdStartHeavy` / 16 | `mh_prewarmed` | **2.322** (rep1 **2.57 ms**) | **0.145** | **−76.03%** | **−81.34%** | 0.093 |
| `ColdStartHeavy` / 16 | `mh_cold` | 12.445 (rep1 56.36 ms) | 0.778 | +28.44% | 0.00% | 0.093 |

> **Salto cualitativo Hito 8A:** por primera vez `mesh-hybrid` supera a `MeshEmu` en **todos los ejes simultáneamente**: GPU y CPU en `Standard` (**12.81 vs 13.95 µs**, **0.85 vs 1.57 µs** CPU), GPU y CPU en `Large` (**58.51 vs 71.62 µs**, **0.79 vs 1.40 µs** CPU), y arranque `ColdStart` (**−69.4 %** en 1 PSO, **−69.8 %** en 4 PSOs y **−76.0 %** en 16 PSOs pesados, con **2.57 ms vs 56.36 ms** en `rep1` frío = **21.9×** frente a `mh_cold`).

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 7 (ABI 11, `pipeline_lib.bin` + `pso_cache.bin` v2, `AS + MS`)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-benchmark-hito7-v1`).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final Hito 7 (8 ejecuciones en secuencia, 7 modos):
> `2026-12-20`. Host: Windows 10, **AMD Radeon (TM) Graphics**
> (`MeshShaderTier=0`, Agility SDK `D3D12Core.dll` 1.618.3).
> Binario: `d3d12.dll` sha256 `85cd8354beab96fbdbf6a64bb2830fafbc4025551166d64b16e1471f22379abf`.

## Hito 7 — resultados (20/12/2026)

### A. `Standard` (9×9), `Large` (27×30), `Indirect` (9×9), `IndirectLarge` (27×30) y `AsMs` (9×9, 49.11% AS cull)

`N=1000` (`AsMs`: `N=500`), `repeats=5` intercaladas (`AsMs`: `repeats=3`), `skipped_dispatches=0`, `failed_files=0`. `Standard` usa `Warmup=500`; `AsMs` usa `Warmup=100` y culling determinista real de Amplification Shader (`covered=25976/51044`, hash `0x02441de45ad058c5`).

| Modo | Config | GPU µs/disp (mediana) | Min | Max | Δ vs `meshemu_vs` | Δ vs `mh_fallback` | CPU µs/disp |
|---|---|---:|---:|---:|---:|---:|---:|
| `Standard` | `meshemu_vs` | 15.08 | 13.60 | 34.95 | 0.00% | +0.53% | 1.67 |
| `Standard` | `meshemu_fallback` | 14.46 | 13.59 | 58.26 | −4.11% | −3.60% | 1.71 |
| `Standard` | `mh_fallback` | 15.00 | 14.06 | 67.88 | −0.53% | 0.00% | 1.74 |
| `Standard` | `mh_fast` | 16.09 | 14.19 | 48.26 | +6.70% | +7.27% | 1.76 |
| `Large` | `meshemu_vs` | 74.02 | 70.72 | 114.34 | 0.00% | −47.98% | 1.48 |
| `Large` | `meshemu_fallback` | 140.76 | 135.96 | 144.51 | +90.16% | −1.08% | 1.57 |
| `Large` | `mh_fallback` | 142.29 | 135.06 | 159.55 | +92.23% | 0.00% | 1.66 |
| `Large` | `mh_fast` | **57.56** | **54.08** | 58.96 | **−22.24%** | **−59.55%** | 1.67 |
| `Indirect` | `mh_fallback` | 24.88 | 23.29 | 28.09 | n/a | 0.00% | 1.85 |
| `Indirect` | `mh_fast` | **22.16** | **20.37** | 31.97 | n/a | **−10.93%** | 1.86 |
| `IndirectLarge` | `mh_fallback` | 140.85 | 133.99 | 154.88 | n/a | 0.00% | 1.85 |
| `IndirectLarge` | `mh_fast` | **58.43** | **55.82** | 71.03 | n/a | **−58.52%** | 1.87 |
| `AsMs` | `mh_fallback` (`AS+MS`) | **17.48** | **16.03** | 150.55 | n/a | n/a | 8.05 |

### B. `ColdStart` (`PsoCount=1/2/4`, `repeats=5`) y `ColdStartHeavy` (`PsoCount=16`, `repeats=3`)

`pipeline_lib.bin` (`ID3D12PipelineLibrary1`, `MHPL` v1) + `pso_cache.bin` v2, `0` blobs rechazados.

| Modo / `PsoCount` | Config | `pso_create_ms` mediana | `per_pso` mediana | `rep1` frío real (ms) | `first_dispatch_gpu_ms` |
|---|---|---:|---:|---:|---:|
| `ColdStart` / 1 | `meshemu_cold` | 0.922 | 0.922 | 6.08 | 0.099 |
| `ColdStart` / 1 | `mh_prewarmed` | **1.328** (−34.9% vs v0.7.1) | 1.328 | **1.44** (**4.22×** vs `meshemu_cold`) | 0.096 |
| `ColdStart` / 1 | `mh_cold` | 1.369 | 1.369 | 4.16 | 0.178 |
| `ColdStart` / 2 | `meshemu_cold` | 1.508 | 0.754 | 6.67 | 0.050 |
| `ColdStart` / 2 | `mh_prewarmed` | 2.252 | 1.126 | **2.73** (**2.44×** vs `meshemu_cold`) | 0.026 |
| `ColdStart` / 2 | `mh_cold` | 2.114 | 1.057 | 8.15 | 0.096 |
| `ColdStart` / 4 | `meshemu_cold` | 2.663 | 0.666 | 5.09 | 0.098 |
| `ColdStart` / 4 | `mh_prewarmed` | **3.833** (−18.5% vs v0.7.1) | 0.958 | **4.26** (**3.89×** vs `mh_cold`) | 0.096 |
| `ColdStart` / 4 | `mh_cold` | 3.828 | 0.957 | 16.56 | 0.096 |
| `ColdStartHeavy` / 16 | `meshemu_cold` | 10.961 | 0.685 | 25.82 | 0.177 |
| `ColdStartHeavy` / 16 | `mh_prewarmed` | **15.912** (−30.0% vs `mh_cold`) | 0.994 | **15.96** (**5.21×** vs `mh_cold`) | **0.096** (−45.7%) |
| `ColdStartHeavy` / 16 | `mh_cold` | 22.737 | 1.421 | 83.13 | 0.097 |

> Nota honesta: en la micro-escena `Standard` (9×9) el overhead fijo de barrera/iGPU deja a `mh_fast` (~16.09 µs) ~1 µs por encima de `meshemu_vs` (15.08 µs); en `Large` (27×30, carga representativa) `FAST_R16_DIRECT` + *dirty-tracking* logra **57.56 µs vs 74.02 µs (−22.24%)** y en `IndirectLarge` **58.43 µs (−58.52%)**. En `ColdStart`/`ColdStartHeavy`, `rep1` mide la compilación realmente fría (driver AMD sin caché interna para esos shaders); en `rep2..repN` el driver reutiliza su caché interna de sesión.

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 6.1 (ABI 11, `pso_cache.bin` v2)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-bench-hito6_1-v1`, `pso_cache_version=2`).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Pasada fresca final Hito 6.1 (7 configuraciones en secuencia):
> `2026-12-19T21:30:57Z`–`21:33:38Z`. Host: Windows 10, **AMD Radeon (TM) Graphics**
> (`MeshShaderTier=0`, Agility SDK `D3D12Core.dll` 1.618.3).
> Binarios: `d3d12.dll` sha256 `480810e1d08e7a6832e963d26d974fe60f4442a032a593e8bec9c493c195a79a`,
> `mesh_warmer.exe` sha256 `b4259c06b77a7e96d25133ea49e5d93d1df6f71f7bea7fdda859b3804eaa3ed7`.

## Hito 6.1 — resultados (19/12/2026)

### A. `Standard` (9×9, directo), `Large` (27×30, directo), `Indirect` (9×9) e `IndirectLarge` (27×30)

`N=1000`, `warmup=200`, `repeats=5` intercaladas. Todos los modos con `pass_all=true` y hashes exactos (`0xc8ac65937b9d7649` en 9×9; `0x46d12c32f7bd7fad` en 27×30), `skipped_dispatches=0`.

| Modo | Config | GPU µs/disp (mediana) | Media ± std | Δ vs `meshemu_vs` | Δ vs `mh_fallback` | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---|
| `Standard` | `meshemu_vs` | 19.593 | 19.567 ± 1.852 | 0.00% | −18.71% | 1.456 | PASS |
| `Standard` | `meshemu_fallback` | 19.955 | 23.444 ± 9.362 | +1.85% | −17.21% | 1.544 | PASS |
| `Standard` | `mh_fallback` | 24.101 | 45.045 ± 47.591 | +23.01% | 0.00% | 2.278 | PASS |
| `Standard` | `mh_fast` | 20.633 | 20.785 ± 2.181 | +5.31% | **−14.39%** | 2.277 | PASS |
| `Large` | `meshemu_vs` | 77.930 | 78.770 ± 4.822 | 0.00% | −50.98% | 1.486 | PASS |
| `Large` | `meshemu_fallback` | 137.906 | 142.521 ± 14.581 | +76.96% | −13.25% | 1.568 | PASS |
| `Large` | `mh_fallback` | 158.960 | 153.576 ± 20.565 | +103.98% | 0.00% | 2.286 | PASS |
| `Large` | `mh_fast` | 81.566 | 76.037 ± 8.819 | +4.67% | **−48.69%** | 2.323 | PASS |
| `Indirect` | `mh_fallback` | 21.625 | 21.363 ± 2.594 | n/a | 0.00% | 2.659 | PASS |
| `Indirect` | `mh_fast` | 24.202 | 25.604 ± 5.240 | n/a | +11.91% | 2.805 | PASS |
| `IndirectLarge` | `mh_fallback` | 142.489 | 145.418 ± 12.175 | n/a | 0.00% | 2.686 | PASS |
| `IndirectLarge` | `mh_fast` | 87.474 | 86.007 ± 8.880 | n/a | **−38.61%** | 2.982 | PASS |

### B. `ColdStart` (`PsoCount=1/2/4`, `repeats=5` procesos frescos) + `pso_cache.bin` v2

| `PsoCount` | Config | `pso_create_ms` mediana | Media ± std | `per_pso` mediana | `entries` | Hits verificados |
|---:|---|---:|---:|---:|---:|---|
| 1 | `meshemu_cold` | 0.909 | 1.110 ± 0.469 | 0.909 | — | — |
| 1 | `mh_prewarmed` | **2.041** (antes ~8.45) | 2.029 ± 0.265 | 2.041 | 4 | `cs_fast` + `gfx_fast`, 0 rej. |
| 1 | `mh_cold` | 1.883 | 2.429 ± 1.353 | 1.883 | — | — |
| 2 | `meshemu_cold` | 1.575 | 1.837 ± 0.624 | 0.788 | — | — |
| 2 | `mh_prewarmed` | **2.834** (antes ~9.89) | 2.893 ± 0.126 | 1.417 | 8 | `cs_fast` + `gfx_fast`, 0 rej. |
| 2 | `mh_cold` | 2.861 | 4.061 ± 2.808 | 1.431 | — | — |
| 4 | `meshemu_cold` | 2.693 | 3.292 ± 1.407 | 0.673 | — | — |
| 4 | `mh_prewarmed` | **4.705** | 4.759 ± 0.293 | 1.176 | 16 | 4 `cs_fast` + 4 `gfx_fast` (958 B), 0 rej. |
| 4 | `mh_cold` | 4.391 | 7.240 ± 6.278 | 1.098 | — | — |

### C. Perfilado `PSO[0]` (`MESH_HYBRID_PROFILE_PSO=1`, antes vs. después)

| Etapa | Hito 6 baseline (ms) | Hito 6.1 (ms) | Cambio |
|---|---:|---:|---:|
| `hash_ms` | 0.047 | 0.051 | — |
| `meta_ms` | 2.922 | **0.010** | **−99.7%** (ruta rápida `PSV0`/`SFI0`) |
| `standin_ms` | 3.742 | **0.131** | **−96.5%** (`NullVsBytecode()` precompilado) |
| `rs_ms` | 0.004 | 0.002 | — |
| `conv_ms` | 0.652 | 0.539 | lectura bundle v11 |
| `val_ps_ms` | 0.034 | 0.060 | — |
| `cs_fast_ms` | 0.928 | 0.697 | incl. `pso_cache_init=0.563` |
| `gfx_fast_ms` | 0.321 | 0.276 | hit `CachedPSO` GFX |
| `fb_ms` | 0.005 | 0.008 | `fallback_deferred=1` |
| `reg_ms` | 0.021 | 0.049 | — |
| **Total `PSO[0]`** | **8.677** | **1.824** | **−79.0%** |

> Nota: `rep1` de `PsoCount=4` muestra la diferencia real con caché fría de driver AMD (`mh_cold` **18.46 ms** vs `mh_prewarmed` **5.26 ms**); en `rep2..rep5` el driver reutiliza su propia caché interna.

---

# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 6 (ABI 11)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (`schema=mesh-hybrid-bench-hito6-v1`; secciones `standard`, `large`, `indirect`,
> `coldstart`, `coldstart_multi` y `samples` con agregados, medianas y evidencia por
> configuración; sin rutas locales ni hostname; los datos detallados por repetición y
> logs se regeneran con el script).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Última pasada fresca Hito 6 (5 modos en secuencia, código final Hito 6/ABI 11):
> `2026-12-19T18:09:36Z` (Standard), `18:10:22Z` (Large), `18:10:47Z` (Indirect),
> `18:11:27Z` (ColdStart `PsoCount=1`) y `18:11:55Z` (ColdStart `PsoCount=2`).
> Host: Windows 10 IoT Enterprise LTSC 19044, GPU **AMD Radeon (TM) Graphics**
> (iGPU, `MeshShaderTier=0` real, sin mesh shaders hardware; Agility SDK
> `D3D12Core.dll` 1.618.3, SM 6.7 expuesto). DLL del proxy:
> `build/bin/Release/d3d12.dll` sha256
> `8b7ad536e7329dd980f2accac268999cfa16df5cad2a09b69a28dcc2ae941227` (build final)
> (`mesh_warmer.exe` sha256 `2e322ef71a1187bd7f06b48fd47ca92502d986882fab3c184e030f4ba81e621a`).
> `pso_cache.bin`: sha256 `3d924ac944516d564021c82bd68f7690a663adbcf2c4aba0d883acc7949a4ea1`
> (`PsoCount=1`, 2 entradas) y `08ca3425357e919262ca3e935f35f6e6f8739aa666d4857ede1a34319030273e`
> (`PsoCount=2`, 4 entradas). MeshEmu de referencia: `refs/MeshEmu` `0.3.1-beta`
> (ABI v10). El historial completo de la pasada Hito 5B se conserva más abajo.

## Hito 6 — resultados (19/12/2026)

> **Trazabilidad de binario:** esta pasada Hito 6 se ejecutó con el build final
> del DLL sha256
> `8b7ad536e7329dd980f2accac268999cfa16df5cad2a09b69a28dcc2ae941227`.
> Una pasada previa de Hito 6 (07:03–07:07Z) se había ejecutado con el DLL
> `ab98a055...` antes de las correcciones de revisión (Medio #1 en la ruta de
> fallo de `CreateCommandSignature` y Bajo #2 de registro de estados); sus
> cifras quedan sustituidas por esta pasada sobre el binario final.

Pasada fresca con el código final de Hito 6 (ABI 11; `shared/mesh_registry.h`,
`tools/registry_schema.py` y `shared/pso_cache.h` sin cambios). Los 5 modos se
ejecutaron completos con `scripts/run_benchmark.ps1` (`exit 0`) sobre el mismo
harness, shaders (`ms_game.hlsl` + `ps_simple.hlsl`) y host que la pasada
histórica 5B. Los valores absolutos de la iGPU varían entre pasadas; comparar
sobre todo los deltas intra-pasada. La evidencia de variante se toma de la
captura de warmup (`MESH_HYBRID_CAPTURE=1`); las repeticiones miden con captura OFF.

### 6.1 Modo `Standard` — 9×9 grupos, `DispatchMesh` directo

`-Mode Standard -Frames 1000 -Repeats 5 -Warmup 200`
(`generated_at_utc=2026-12-19T18:09:36Z`). 5 repeticiones intercaladas,
timestamp queries GPU alrededor del bucle de 1000 dispatches.

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 14.119 | 14.024 ± 0.308 | 0.00 % | −3.33 % | −10.35 % | 1.415 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 14.605 | 14.675 ± 1.107 | +3.44 % | 0.00 % | −7.27 % | 1.462 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro, `MESH_HYBRID_AUTO_FAST=0`) | 15.750 | 16.193 ± 1.689 | +11.55 % | +7.84 % | 0.00 % | 2.148 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 vía registro (`STATIC_FAST_PATH`, `compacted=1 index_r16=1 idx_size=2`) | 15.324 | 15.719 ± 1.830 | +8.53 % | +4.93 % | −2.70 % | 2.209 | PASS |

Evidencia: las 4 configuraciones producen la misma imagen byte a byte
(`pixel_hash=0xc8ac65937b9d7649`, cobertura 51 044) validada contra la
referencia CPU determinista (`hash=0x878a633aa52341e1`, 7 650 triángulos,
`max_channel_delta=1/255`, `big>2/255=0`, `differing_pixels_max=3908`).
Registro caliente: `bench-ms-game-fast` `STATIC_FAST_PATH` con flags
`NAN_SANITIZED|INDEX_ONLY_FASTPATH|ASSET_VERIFIED`, `fast_flags=0x1c3`,
`fallback_flags=0x5`. Captura de warmup: `mh_fast` `variant_fast_count=8`,
`mh_fallback` `variant_fallback_count=8`; `dispatch_events=1`,
`skipped_dispatches=0`, `pso_failed_events=0`. El PSO de `mh_fast` aparece en
logs como `fast=1 fallback=0 fallback_deferred=1 auto_fast=0 nan_free=1
fast_flags=0x1c3`; la línea de dispatch es
`DispatchMesh emulado variant=FAST auto_fast=0 nan_free=1 fast_flags=0x1c3 ... groups=81 chunks=1 ... compacted=1 index_r16=1 idx_size=2 mesh_group_id=1337`.
Es decir, el benchmark ejercita FAST resuelto por el registro `STATIC_FAST_PATH`
y el FALLBACK perezoso (`deferred=1`), no el Zero-Config Fast Path.
Outliers de esta pasada: `mh_fast` rep1 18.883 µs (+23 % sobre su mediana),
`mh_fallback` rep3 18.907 µs y `meshemu_fallback` rep4 16.357 µs.

### 6.2 Modo `Large` — 27×30 = 810 grupos (~10×)

`-Mode Large -Frames 1000 -Repeats 5 -Warmup 200`
(`generated_at_utc=2026-12-19T18:10:22Z`). Misma escena/harness con
`HARNESS_GRID_X=27`, `HARNESS_GRID_Y=30` y transformación escalada; referencia
CPU determinista para 27×30 (`hash=0x294ff2e9ccc564e7`, cobertura 50 821,
76 260 triángulos).

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 71.066 | 73.057 ± 4.188 | 0.00 % | −49.33 % | −49.34 % | 1.442 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 140.258 | 141.753 ± 4.282 | +97.36 % | 0.00 % | −0.01 % | 1.437 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 140.266 | 144.057 ± 8.681 | +97.38 % | +0.01 % | 0.00 % | 2.119 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`compacted=1 index_r16=1 idx_size=2`) | 63.112 | 63.105 ± 0.352 | **−11.19 %** | **−55.00 %** | **−55.01 %** | 2.201 | PASS |

Con 810 grupos la ventaja de FAST compactado R16 es clara y muy estable
(std 0.352 µs): **−55.01 % frente a `mh_fallback`**, **−55.00 % frente a
`MeshEmu fallback`** y **−11.19 % frente a `MeshEmu VS`**. Las 4 configuraciones
coinciden byte a byte (`pixel_hash=0x46d12c32f7bd7fad`, cobertura 50 821;
`differing_pixels_max=4254`, `max_channel_delta=1/255`, `big>2/255=0`). Evidencia
de captura: `mh_fast` `variant_fast_count=8`, `mh_fallback`
`variant_fallback_count=8`, `skipped_dispatches=0`, `pso_failed_events=0`;
`mh_fast` con `fallback_deferred=1` y `auto_fast=0` (FAST por registro, grupos
810 `chunks=1`). Outliers: `meshemu_vs` rep2 80.495 µs y `mh_fallback` rep2
156.659 µs.

### 6.3 Modo `Indirect` — `ExecuteIndirect(DISPATCH_MESH)` (9×9)

`-Mode Indirect -Frames 1000 -Repeats 5 -Warmup 200`
(`generated_at_utc=2026-12-19T18:10:47Z`). Harness con
`HARNESS_DISPATCH_MODE=indirect`: firma simple `DISPATCH_MESH` (stride 12,
`MaxCommandCount=1`, `pCountBuffer=nullptr`, sin prefijos). `MeshEmu 0.3.1` no
participa en este modo; solo se compara `mh_fast` frente a `mh_fallback`.

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---|
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 15.050 | 15.165 ± 0.394 | 0.00 % | 2.592 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`STATIC_FAST_PATH`) | 15.041 | 16.127 ± 2.731 | **−0.06 %** | 2.735 | PASS |

En esta pasada las medianas quedan prácticamente empatadas (diferencia de
0.009 µs, −0.06 %), dentro del ruido: `mh_fast` tiene un outlier en rep5
(20.994 µs, +39.6 % sobre su mediana) que eleva su std a 2.731 µs. La pasada
previa (DLL `ab98a055...`, 07:03Z) dio −3.75 %; no hay ventaja medible estable
del modo indirecto en 9×9.

Evidencia de ejecución indirecta (captura de warmup):
- `mh_fast`: `execute_indirect_mesh_events=1`, `dispatch_events=0`,
  `variant_fast_count=8`, `indirect_fast_count=8`,
  `indirect_fast_evidence=true`, `skipped_dispatches=0`, `pso_failed_events=0`.
  Línea de log (repetida 8 veces en la captura):
  `ExecuteIndirect(DISPATCH_MESH) emulado k=0 variant=FAST auto_fast=0 nan_free=1 fast_flags=0x1c3 compacted=1 index_r16=1 prefix=0 count_buf=0 maxCount=1`.
- `mh_fallback`: `execute_indirect_mesh_events=1`, `variant_fast_count=0`,
  `variant_fallback_count=8`, `indirect_fast_evidence=false`.
- Ambas configuraciones pasan contra la referencia CPU 9×9 con
  `pixel_hash=0xc8ac65937b9d7649`, cobertura 51 044, `differing_pixels_max=3908`,
  `max_channel_delta=1/255`, `big>2/255=0`.

### 6.4 Modo `ColdStart` — creación de PSO + primer frame (`PsoCount=1`)

`-Mode ColdStart -Repeats 5` (`generated_at_utc=2026-12-19T18:11:27Z`). Cada
repetición es un proceso fresco; harness en modo `cold` (1 frame, sin warmup,
`CreatePipelineState` cronometrado y primer frame medido con fence/timestamp).
`meshemu_cold` arranca sin caché PSO; `mh_prewarmed` ejecuta antes
`mesh_warmer.exe` (4/4 PSOs compilados, `commit=ok`, 2 entradas
`CsFast`/`CsFallback`, `pso_cache.bin` sha256 `3d924ac9...`) y copia
`pso_cache.bin`; `mh_cold` no copia `pso_cache.bin`. `mh_prewarmed` y `mh_cold`
usan bundle ABI11 con FALLBACK perezoso (`fallback_deferred=1`). Referencia CPU
9×9; PASS en todas las repeticiones (`pixel_hash=0xc8ac65937b9d7649`).

| Configuración | PSO create ms (mediana) | Media ± std | 1er frame ms (mediana) | GPU 1er dispatch ms (mediana) | Grabación ms (mediana) | Δ PSO vs MeshEmu | Δ vs `mh_cold` | Píxeles |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_cold` | 1.004 | 1.126 ± 0.397 | 0.226 | 0.0208 | 15.928 | 0.00 % | — | PASS |
| `mh_prewarmed` | 8.447 | 18.883 ± 23.782 | 0.502 | 0.0989 | 16.360 | +740.96 % | +3.27 % | PASS |
| `mh_cold` | 8.180 | 15.561 ± 16.562 | 0.494 | 0.0982 | 16.148 | +714.31 % | 0.00 % | PASS |

Evidencia y notas de medida:
- `mh_prewarmed` carga `pso_cache.bin` (2 entradas) y registra 5 hits
  (`cs_fast`, 1 por repetición), `0` rechazados, `0` ignorados; `mh_cold`
  registra `pso_cache no encontrado` y `miss cs_fast` (esperado). Warmer:
  `pso_cache_written=true`, `entries=2`, `psos_total=4`/`compiled=4`/`failed=0`,
  timestamp `2026-12-19T18:11:23Z`.
- La primera repetición de `mesh-hybrid` es un outlier alto en `pso_create_ms`
  (`mh_prewarmed` rep1=61.424 ms, `mh_cold` rep1=45.187 ms); el resto queda en
  ~8.0-9.4 ms. `first_dispatch_gpu_ms` es bimodal (~0.022 vs ~0.099 ms). Las
  medias son mucho mayores que las medianas; comparar medianas.
- `mh_prewarmed` vs `mh_cold` difiere +3.27 % en mediana (dentro del ruido): con
  el FALLBACK perezoso el coste dominante es el PSO stand-in + variante FAST
  (driver/DXC), no la variante FALLBACK; el `CachedPSO` de `cs_fast` confirma
  hits reales pero no muestra ganancia medible en esta pasada. `mesh-hybrid`
  sigue ~8.4× más lento creando PSO que `MeshEmu` (8.45 vs 1.00 ms).

### 6.5 Modo `ColdStart` multi-PSO — `PsoCount=2` (5 repeticiones)

`-Mode ColdStart -Repeats 5 -PsoCount 2` (`generated_at_utc=2026-12-19T18:11:55Z`).
Cada proceso fresco crea 2 PSOs (`HARNESS_PSO_COUNT=2`, shaders
`ps_simple.dxil` y `ps_simple_1.dxil`; solo se dibuja el `[0]`, mismo
`pixel_hash`). El warmer compiló 8/8 PSOs (`bundles_total=2`, `psos_total=8`,
`psos_compiled=8`, `failed=0`, `commit=ok`, timestamp `2026-12-19T18:11:51Z`) y
generó `pso_cache.bin` con 4 entradas (sha256 `08ca3425...`).

| Configuración | PSO create total ms (mediana) | Por PSO ms (mediana) | Media ± std (total) | 1er frame ms | GPU 1er dispatch ms | Grabación ms | Δ PSO vs MeshEmu | Píxeles |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_cold` | 1.600 | 0.800 | 1.877 ± 0.665 | 0.460 | 0.0959 | 16.761 | 0.00 % | PASS |
| `mh_prewarmed` | 9.889 | 4.944 | 15.842 ± 13.620 | 0.250 | 0.0218 | 16.371 | +517.93 % | PASS |
| `mh_cold` | 9.746 | 4.873 | 17.317 ± 16.855 | 0.282 | 0.0230 | 16.038 | +508.99 % | PASS |

Evidencia y notas:
- `mh_prewarmed`: 4 entradas cargadas, 10 hits `cs_fast` (2 por repetición), `0`
  rechazados, `0` ignorados. `mh_cold`: `no encontrado` + `miss cs_fast`
  (esperado).
- Repetición 1 (outlier): `mh_prewarmed` total 40.202 ms
  (`pso_create_ms_each=[38.4877, 1.6946]`); `mh_cold` total 47.466 ms
  (`[42.4323, 5.0096]`); `meshemu_cold` rep1 3.066 ms. Repeticiones 2-5:
  ~9.45-10.09 ms totales en `mesh-hybrid`.
- `mh_prewarmed` vs `mh_cold`: +1.47 % en mediana (dentro del ruido); el
  FALLBACK perezoso no reduce de forma apreciable `pso_create_ms` y `CachedPSO`
  no muestra ganancia medible en esta pasada.
- Deltas frente a `MeshEmu`: total +517.93 % / +508.99 % (por PSO +517.93 % /
  +508.99 %). Todas las repeticiones PASS (`pixel_hash=0xc8ac65937b9d7649`).

### Nota de honestidad

- **FALLBACK perezoso + CachedPSO:** en esta pasada `mh_fast` registra
  `fallback_deferred=1` y `mh_prewarmed` consume `pso_cache.bin` con hits reales
  (`cs_fast`, 0 rechazados/0 ignorados), pero `pso_create_ms` no baja de forma
  apreciable: `mh_prewarmed` vs `mh_cold` es +3.27 % (`PsoCount=1`) y +1.47 %
  (`PsoCount=2`), dentro del ruido. El coste dominante es la creación del PSO
  stand-in + variante FAST (driver/DXC), no la variante FALLBACK.
  `mesh-hybrid` sigue ~8.4× más lento que `MeshEmu` creando PSO con `PsoCount=1`
  (8.45 vs 1.00 ms) y ~6.2× con `PsoCount=2` (9.89 vs 1.60 ms).
- **`Standard` vs `Large`:** en 81 grupos la ventaja de FAST es pequeña
  (−2.70 % vs FALLBACK, pero +8.53 % vs MeshEmu VS esta pasada); en 810 grupos
  es clara (−55.01 % vs FALLBACK, −11.19 % vs MeshEmu VS, std 0.352 µs). No usar
  `Standard` para extrapolar ancho de banda.
- **`Indirect`:** solo compara `mh_fast` vs `mh_fallback` (−0.06 %, empate
  técnico con outlier en rep5); `MeshEmu` no tiene modo indirecto en este
  harness. La captura confirma que `ExecuteIndirect(DISPATCH_MESH)` se emuló de
  verdad (`execute_indirect_mesh_events=1`, `dispatch_events=0`).
- **Auto-FAST (`MESH_HYBRID_AUTO_FAST` ON por defecto):** el benchmark `mh_fast`
  usa un registro explícito `STATIC_FAST_PATH` y sus logs muestran `auto_fast=0`;
  el Zero-Config Fast Path se ejercita en `scripts/validate_samples.ps1`
  (`MeshletInstancing`: `emu: auto_fast=1`, `fallback_deferred=1`, 24/24
  dispatches emulados con `fast_flags=0x187`) y en la verificación descrita en
  `docs/HITO6_CONTRACT.md`.
- **Samples (`validate_samples.ps1`, `2026-12-19T18:12:48Z`):** `ok=true`;
  `MeshletCull` 55 dispatches (0 emulados, 55 skipped, 3 fallos esperados
  AS/topología), `DynamicLOD` 16 (0 emulados, 16 skipped, 1 fallo esperado AS),
  `MeshletInstancing` 24 (24 emulados, `variant_fast=8`, 0 fallos); sin crashes
  ni `hard_failures`.
- **Ruido del host:** durante la pasada había `SCSKiller.exe` en bandeja (~10 s
  de CPU acumulada) y otros procesos de fondo, sin RTSS/Afterburner ni
  `powershell` externo; la iGPU y la carga de CPU siguen variando entre pasadas,
  así que las medianas y los deltas intra-pasada son la referencia robusta.

## Historial — Hito 5B (pasada 2026-12-19T05:05-05:06Z)

A continuación se conserva la pasada Hito 5B (mismo formato) como historial.
DLL de aquella pasada: sha256
`c344ef8fecd94b6656629a9c82cd2aabd787941457efddc0f80f35251f2667e2`.

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (secciones `standard`, `large` y `coldstart` con agregados, medianas y evidencia
> por configuración; los datos detallados por repetición y logs se regeneran con el script).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Última ejecución fresca (3 modos en secuencia, código final Hito 5B/ABI 11):
> `2026-12-19T05:05:30Z` (Standard), `2026-12-19T05:06:18Z` (Large) y
> `2026-12-19T05:06:55Z` (ColdStart). Host: Windows 10 IoT Enterprise LTSC 19044,
> GPU **AMD Radeon (TM) Graphics** (iGPU, `MeshShaderTier=0` real, sin mesh shaders
> hardware; Agility SDK `D3D12Core.dll` 1.618.3, SM 6.7 expuesto).
> DLL del proxy: `build/bin/Release/d3d12.dll` sha256
> `c344ef8fecd94b6656629a9c82cd2aabd787941457efddc0f80f35251f2667e2`
> (`mesh_warmer.exe` sha256 `0063634e64fdaa436bb2b7b272311635aedf6f2d3c357d89fc4e6538275e015a`).
> MeshEmu de referencia: `refs/MeshEmu` `0.3.1-beta` (ABI v10).

### Resumen ejecutivo

Mismo harness, mismos shaders (`ms_game.hlsl` + `ps_simple.hlsl`), mismo host y mismo
runtime Agility 1.618.3 para todas las configuraciones. Resultado honesto de esta
pasada (el host estuvo ruidoso: un `powershell.exe` externo de otra sesión consumía
~100 % de un núcleo y RTSS/Afterburner estaban cargados; los valores absolutos de
Standard salieron ~7× más altos que en una pasada silenciosa previa, así que deben
compararse sobre todo los **deltas relativos intra-pasada**):

- **Ancho de banda (escena `Large`, 27×30 = 810 grupos, ~10× la escena clásica):**
  la variante FAST compactada con índices `R16_UINT` y `ExecuteIndirect(DRAW_INDEXED)`
  por grupo es **−56.04 % en GPU** frente a `mh_fallback` (66.24 vs 150.70 µs/dispatch),
  **−56.36 %** frente a `MeshEmu fallback` (151.81 µs) y **−20.10 %** frente a
  `MeshEmu VS-mode` (82.91 µs), con la misma imagen byte a byte que el resto de
  configuraciones (`pixel_hash=0x46d12c32f7bd7fad`, cobertura 50 821). La ventaja de
  FAST compactado R16 es clara y reproducible en este workload.
- **Escena clásica `Standard` (9×9 = 81 grupos):** en esta pasada ruidosa `mh_fast`
  quedó 107.81 µs/dispatch (**−17.54 %** frente a `MeshEmu VS` 130.75 y **−18.21 %**
  frente a `mh_fallback` 131.82), pero con alta dispersión (`mh_fast` rep5=39.14 µs
  como outlier; std=35.79). En la pasada silenciosa previa (03:51Z) los valores fueron
  ~14–16 µs y `mh_fast` quedó +8.91 % frente a `MeshEmu VS` y −2.65 % frente a
  `mh_fallback`. El orden relativo FAST vs FALLBACK es pequeño en 81 grupos; no usar
  el porcentaje de esta pasada como concluyente.
- **ColdStart (creación de PSO + primer frame, 5 procesos frescos):** `mesh-hybrid`
  sigue siendo más lento creando PSO que `MeshEmu` (mediana **11.36 ms** precalentado
  con `pso_cache.bin` y **18.59 ms** en frío vs **1.88 ms** de `MeshEmu` en esta
  pasada), porque crea varios PSOs emulados (CS/VS FAST y FALLBACK + stand-in) y
  compila shaders traducidos. El `CachedPSO` de los PSOs compute (generado por
  `mesh_warmer.exe`) sí se consume de forma efectiva (`emu: pso_cache hit` ×2 por rep,
  10 hits totales, 0 rechazados, 0 ignorados) y reduce la mediana de creación de PSO
  **−38.88 %** frente a la misma build sin cache en esta pasada (en la pasada previa
  silenciosa fue −5.78 %; ambas direcciones favorables, magnitud ruidosa por outliers).

### 1. Modo `Standard` — 9×9 grupos, direct DispatchMesh

`-Mode Standard -Frames 1000 -Repeats 5 -Warmup 200` (`generated_at_utc=2026-12-19T05:05:30Z`).
5 repeticiones intercaladas, timestamp queries GPU alrededor del bucle de 1000 dispatches.

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 130.75 | 126.74 ± 10.52 | 0.00 % | −0.32 % | −0.82 % | 1.55 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 131.16 | 125.61 ± 9.64 | +0.32 % | 0.00 % | −0.50 % | 1.58 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 131.82 | 128.48 ± 8.69 | +0.82 % | +0.50 % | 0.00 % | 2.50 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`compacted=1 index_r16=1 idx_size=2`) | 107.81 | 97.67 ± 35.79 | −17.54 % | −17.81 % | −18.21 % | 2.53 | PASS |

Evidencia de variante (`capture.jsonl`): `mh_fast` con `variant=FAST ... compacted=1
index_r16=1 idx_size=2`, `from_cache=1 nan_free=1 fast_flags=0x1c3
(AVAILABLE|INDEX_ONLY|NAN_FREE_FAST|INDEX_R16|COMPACTED)`, `layout_hash=0x983fa4a8d7cae8a3`,
`artifact_crc32=0x55405bfb`, `mesh_group_id=1337`, `max_groups=1024`, `idx_region=774144`;
`prewarm_nanfree/failed/` conserva el fallo esperado `artifact_crc_mismatch` previo a
regenerar el registro; `logs/failed/` vacío en warmup final y reps (`skipped=0`).
Las 4 configuraciones producen la **misma imagen** (`pixel_hash=0xc8ac65937b9d7649`,
cobertura 51 044) validada contra la referencia CPU determinista
(`hash=0x878a633aa52341e1`, 7 650 triángulos, `max_channel_delta=1/255`, `big>2/255=0`).

### 2. Modo `Large` — 27×30 = 810 grupos (~10×)

`-Mode Large -Frames 1000 -Repeats 5 -Warmup 200` (`generated_at_utc=2026-12-19T05:06:18Z`).
Misma escena/harness con `HARNESS_GRID_X=27`, `HARNESS_GRID_Y=30` y transformación
escalada; referencia CPU determinista para 27×30 (`hash=0x294ff2e9ccc564e7`,
cobertura 50 821, 76 260 triángulos).

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 82.91 | 83.14 ± 8.83 | 0.00 % | −45.38 % | −44.98 % | 1.58 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 151.81 | 153.88 ± 9.59 | +83.10 % | 0.00 % | +0.74 % | 1.53 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 150.70 | 151.42 ± 4.62 | +81.76 % | −0.74 % | 0.00 % | 2.42 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`compacted=1 index_r16=1 idx_size=2`) | 66.24 | 67.90 ± 2.82 | **−20.10 %** | **−56.36 %** | **−56.04 %** | 2.37 | PASS |

Con 810 grupos la escritura/lectura de índices domina el coste GPU: FAST compactado
R16 escribe 6 B/triángulo en lugar de 12 B/triángulo, elimina el relleno degenerado
(90/98 primitivas vivas por grupo) y usa un `ExecuteIndirect(DRAW_INDEXED)` con
argumentos por grupo en vez de un draw fijo. Las 4 configuraciones producen la misma
imagen byte a byte (`pixel_hash=0x46d12c32f7bd7fad`, cobertura 50 821; `big>2/255=0`,
`max_channel_delta=1/255`). Evidencia ABI11 de `mh_fast` (`compacted=1 index_r16=1
idx_size=2`, `fast_flags=0x1c3`) comprobada en warmup y en cada repetición; `failed/`
vacío y `skipped=0`.

### 3. Modo `ColdStart` — creación de PSO + primer frame

`-Mode ColdStart -Repeats 5` (`generated_at_utc=2026-12-19T05:06:55Z`). Cada repetición
es un **proceso fresco**; harness en modo `cold` (1 frame, sin warmup,
`CreatePipelineState` cronometrado y primer frame medido con fence/timestamp).
Referencia CPU 9×9; todas las repeticiones PASS (`pixel_hash=0xc8ac65937b9d7649`,
cobertura 51 044). `meshemu_cold` prepara su conversión una vez y arranca sin caché PSO
persistente. `mh_prewarmed` y `mh_cold` usan bundle ABI11 + registro NanFree;
`mh_prewarmed` ejecuta antes `mesh_warmer.exe --sdk-version 618 --sdk-path .\D3D12\`
(4/4 PSOs compilados, `pso_cache.bin` con 2 entradas compute: `cs_fast` y
`cs_fallback`) y copia `cache/pso_cache.bin`; `mh_cold` no copia `pso_cache.bin`.
`pso_cache.bin` sha256 `3d924ac944516d564021c82bd68f7690a663adbcf2c4aba0d883acc7949a4ea1`.

| Configuración | PSO create ms (mediana) | Media ± std | Primer frame ms (mediana) | GPU 1er dispatch ms (mediana) | Grabación ms (mediana) | Δ PSO vs MeshEmu | Δ vs `mh_cold` | Píxeles |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_cold` | 1.883 | 1.524 ± 0.539 | 0.734 | 0.182 | 36.598 | 0.00 % | — | PASS |
| `mh_prewarmed` | 11.360 | 17.618 ± 13.645 | 0.795 | 0.196 | 32.770 | +503.37 % | **−38.88 %** | PASS |
| `mh_cold` | 18.587 | 24.421 ± 23.300 | 0.720 | 0.196 | 46.756 | +887.21 % | 0.00 % | PASS |

Notas de medida:
- La primera repetición de cada configuración `mesh-hybrid` mostró un outlier alto en
  `pso_create_ms` (`mh_cold` rep1=65.05 ms, `mh_prewarmed` rep1=41.38 ms), de ahí que
  las medias sean mucho mayores que las medianas; la comparación debe hacerse con
  medianas.
- `mh_prewarmed` registró en cada repetición `emu: pso_cache cargado` (2 entradas) y
  `emu: pso_cache hit` para `cs_fast`/`cs_fallback` (10 hits totales en 5 reps),
  `0` rechazados y `0` ignorados. El cache solo persiste blobs **compute**: el stream
  gfx del warmer es sintético y no coincide con los subobjetos reales del juego, por
  lo que los blobs gfx se rechazaban con `0x80070057`; se decidió no persistirlos y
  mantenerlos en la ruta fail-safe (los PSO gfx se siguen calentando/compilando en el
  warmer y el commit de caché del driver).
- En esta pasada ruidosa las métricas de `first_frame`/`record` están dominadas por
  la grabación CPU y el ruido del host; lo robusto es que `CachedPSO` se aplica
  realmente (hits CS, sin rechazos) y que la creación de PSO de `mesh-hybrid` sigue
  siendo notablemente más lenta que `MeshEmu` por el coste de crear varios PSOs
  emulados y compilar shaders traducidos.
- Referencia de una pasada silenciosa previa (03:51Z): `meshemu_cold` 0.880 ms,
  `mh_prewarmed` 8.500 ms (−5.78 % vs `mh_cold` 9.021 ms); mismo orden y dirección.

## Metodología

- **Harness:** `scripts/bench_harness.cpp` (D3D12 standalone, MSVC + `d3d12.lib
  dxgi.lib`), basado en `refs/MeshEmu/tests/harness.cpp`: escena de `GX×GY` grupos
  (por defecto 9×9; `HARNESS_GRID_X/Y`), render target 256×256 RGBA8, `DispatchMesh`
  directo N veces en una command list, warmup separado y timestamp queries GPU
  (`EndQuery` antes/después del bucle) para aislar el coste GPU. `-Mode ColdStart`
  usa el modo `cold` del harness: mide `CreatePipelineState`, grabación, submit/fence
  del primer frame y timestamp queries alrededor del único `DispatchMesh`.
- **Shaders:** `ms_game.hlsl` (`HARNESS_MS_GAME=1`, 128 threads, thread t escribe
  vertex t; `numTris` 90/98 variables) + `ps_simple.hlsl`, compilados con DXC
  1.9.2602.17 (`ms_6_6` / `ps_6_6`). Root signature del harness: `b0: 5 dwords MESH`,
  `b1: 1 dword index_size=4` (evidencia por-draw), flags `DENY_*`.
- **Referencia de píxeles:** WARP no soporta mesh shaders en este host
  (`MeshShaderTier=0`, SM 6.2); `scripts/bench_reference.py` genera una referencia
  CPU determinista parametrizada por `--grid-x/--grid-y` y compara con el criterio de
  `refs/MeshEmu/tests/compare.py` (`max_channel_delta=1/255`, `big>2/255 = 0`).
- **Entorno limpio:** `baseEnv` del script elimina `MESH_HYBRID_CAPTURE`,
  `MESH_HYBRID_DUMP`, `MESH_HYBRID_REGISTRY`, `MESH_HYBRID_STRICT_NAN`,
  `MESH_HYBRID_PSO_CACHE`, `MESHEMU_NO_VS_MODE` y overrides del host. Las
  repeticiones miden con captura OFF; la evidencia de variante/registro/conversión
  se toma de la captura de warmup con `MESH_HYBRID_CAPTURE=1`.
- **Caché traducida ABI 11:** `cache/translated/v11/<layout_hash_hex16>/`; el
  formato `mesh_registry.bin` v1 y `meta.bin` v1 no cambian (solo ABI 11 y flags
  `INDEX_R16=1<<7`, `COMPACTED=1<<8`). La escena `ms_game` usa `max_verts=64,
  max_prims=98`: `max_groups = min(3264, 65536/64) = 1024`, `idx_region = 774144`.
- **Agility SDK:** este host Windows 10 expone SM 6.5 en el runtime inbox; el
  harness y el sample optan a `D3D12\D3D12Core.dll` 1.618.3 (SM 6.7) y el warmer
  recibe `--sdk-version 618 --sdk-path .\D3D12\` (con `D3D12Core.dll` junto a su exe
  y en el staging) para que la identidad de runtime de `pso_cache.bin` coincida.
- **Validación de resultados:** el script exige coincidencia de `pixel_hash`
  dentro de cada configuración, PASS contra la referencia, evidencia ABI11
  (`compacted=1 index_r16=1 idx_size=2`) en warmup y repeticiones, `from_cache=1
  nan_free=1`, `logs/failed/` vacío y `pso_failed=0`. En `ColdStart` exige además
  `emu: pso_cache cargado/hit`, `rechazado=0` e `ignorado=0` en cada repetición de
  `mh_prewarmed`.

- **Hito 6 (herramientas):** `-Mode Indirect` usa `HARNESS_DISPATCH_MODE=indirect`
  (`ExecuteIndirect(DISPATCH_MESH)` simple, `MaxCommandCount=1`, sin
  `pCountBuffer`); `-Mode ColdStart -PsoCount N` crea N PSOs
  (`HARNESS_PSO_COUNT=N`, `ps_simple_<i>.dxil`) y suma su tiempo en
  `pso_create_ms` (solo dibuja el `[0]`). `mh_fallback` fija
  `MESH_HYBRID_AUTO_FAST=0`; `mh_fast` usa registro `STATIC_FAST_PATH` y queda
  con `fallback_deferred=1` (`auto_fast=0` en la línea de dispatch).
- **Hito 6 (evidencia):** el modo `Indirect` exige además
  `execute_indirect_mesh_events >= 1` en la captura de warmup y la línea
  `ExecuteIndirect(DISPATCH_MESH) emulado ...`; `ColdStart -PsoCount N` usa
  `--all-bundles` y N variantes PS en el warmer.
## Validación de soporte ejecutada

- Build Release limpio `/W4` con 0 errores / 0 warnings; `ctest --test-dir build -C
  Release` 1/1 (`mesh_registry_tests`); `python -m unittest discover -s tests/python
  -v` 76 OK; `python tools/registry_schema.py --selftest` OK; `selftest.exe
  flags`/`topo` OK; `tools/dxil/smoke.py --selftest` OK (`i16=1 gv_i16=1 base0=1
  wave=1 atomic=1 args_region=1`, `mg=1024 idxreg=774144`).
- Sample real `D3D12MeshletRender` vía `scripts/build_and_warm.ps1 -Config Release`:
  exit 0 / `SAMPLE OK`, warmer 4/4 PSOs con `commit=ok`, `pso_cache_written=true`
  (`2` entradas CS tras la regeneración NanFree), sample `dispatch_mesh=22
  emulated=22 skipped=0`, `variant=FAST compacted=1 index_r16=1 idx_size=2
  chunks=3`, `from_cache=1 nan_free=1`, `failed/` vacío, `emu: pso_cache cargado`
  + hits CS, `0` rechazados / `0` ignorados.
- Los tres modos de `scripts/run_benchmark.ps1` (`Standard`, `Large`, `ColdStart`)
  ejecutados completos con exit 0 en la pasada fresca `2026-12-19T05:05–05:06Z`.

**Hito 6 (19/12/2026):** build Release limpio `/W4` 0 errores / 0 warnings;
`ctest --test-dir build -C Release` 1/1; `python -m unittest discover -s
tests/python` 89 OK; `selftest.exe flags` (`b4 fb_no_san_rej=1 cache_bad_fb_rej=1`)
y `topo` OK; `scripts/validate_samples.ps1 -Config Release` `ok=true`
(`2026-12-19T18:12:48Z`: `MeshletCull` 55/0 emulados, `DynamicLOD` 16/0,
`MeshletInstancing` 24/24 con `variant_fast=8` y `auto_fast=1`); los 5 modos de
benchmark ejecutados completos (`exit 0`) con el DLL final
`8b7ad536...` (`2026-12-19T18:09:36Z` Standard, `18:10:22Z` Large, `18:10:47Z`
Indirect, `18:11:27Z` ColdStart `PsoCount=1`, `18:11:55Z` ColdStart
`PsoCount=2`). Detalle de contrato y verificación en
[`docs/HITO6_CONTRACT.md`](HITO6_CONTRACT.md).

## Reproducción

Requisitos: VS/MSVC (C++20), CMake, Windows SDK con DXC, Python 3.10+,
`refs/MeshEmu` y `refs/D3D12MeshShaders` presentes, Agility `D3D12Core.dll` 1.618.3
(caché de `scripts/build_and_warm.ps1` o paquete NuGet).

```powershell
# Benchmark clásico 9x9
scripts/run_benchmark.ps1 -Mode Standard -Frames 1000 -Repeats 5 -Warmup 200
# Workload grande 27x30 (~10x grupos)
scripts/run_benchmark.ps1 -Mode Large -Frames 1000 -Repeats 5 -Warmup 200
# ExecuteIndirect(DISPATCH_MESH) 9x9 (solo mesh-hybrid: mh_fallback vs mh_fast)
scripts/run_benchmark.ps1 -Mode Indirect -Frames 1000 -Repeats 5 -Warmup 200
# Creación de PSO + primer frame (procesos frescos, 1 PSO)
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5
# Creación multi-PSO (2 PSOs por proceso fresco)
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5 -PsoCount 2
# Sample real + pso_cache (build_and_warm)
scripts/build_and_warm.ps1 -Config Release
# Samples MeshletCull / DynamicLOD / MeshletInstancing (copia temporal, refs/ intacto)
scripts/validate_samples.ps1 -Config Release
```

Cada ejecución de benchmark escribe `build/bench/results.json`,
`build/bench/summary.txt` y logs en `build/bench/logs/`; nunca modifica `refs/`.
`docs/benchmark_results.json` se construye a partir de los JSON por modo
(`build/bench_results/results_*.json`) y de
`build/samples_validation/samples_report.json`, y se sanea para no incluir rutas
locales ni hostname (`sanitized=true`). El contrato de Hito 6 (ABI 11, auto-FAST,
FALLBACK perezoso, `ExecuteIndirect`, observaciones cerradas) está en
[`docs/HITO6_CONTRACT.md`](HITO6_CONTRACT.md).

## Limitaciones y siguientes pasos (Hito 5C)

> **Nota Hito 6 (19/12/2026):** esta lista es el estado al cierre de Hito 5B.
> Hito 6 ya cubrió el benchmark indirecto (`-Mode Indirect`) y la validación de
> los samples (`scripts/validate_samples.ps1`). Las limitaciones vigentes de
> Hito 6 están en la sección `Limitaciones vigentes (Hito 6)` al final y en
> `docs/HITO6_CONTRACT.md`.


- **`ExecuteIndirect(DISPATCH_MESH)`**: implementado y con reset GPU del contador
  para registros con alguna dimensión 0; no se ejecutó un benchmark de rendimiento
  indirecto ni los samples `MeshletCull`/`DynamicLOD`/`MeshletInstancing` (el
  primero usa AS y sigue rechazándose por contrato). Queda como cobertura de Hito 5C.
- **CachedPSO gfx**: solo se persisten blobs compute; para cachear gfx offline haría
  falta un sidecar con el stream completo de pipeline state del juego.
- **`mesh_warmer` vs creación runtime**: el coste de `CreatePipelineState` en
  `mesh-hybrid` sigue siendo mucho mayor que `MeshEmu` en este harness; el
  `CachedPSO` ahorra una fracción significativa de mediana en creación de PSO.
  Reducir el número de PSOs emulados/optimizar el orden de creación es la línea
  natural de mejora.
- **Varianza del iGPU y del host**: el estado de reloj/power del iGPU y la carga de
  CPU del host provocan varianza entre pasadas idénticas (especialmente en escenas
  pequeñas); usar deltas relativos intra-pasada y repetir en host silencioso. Las
  métricas de `ColdStart` con 5 procesos son orientativas salvo las medianas de
  creación de PSO y la evidencia de cache hits.
- **Cuevas conocidas**: `VertexShader`/`gfx` sin `CachedPSO`; `ExecuteIndirect`
  indirecto compactado descarta grupos por encima de `max_groups` (política
  fail-safe MeshEmu); `MESH_HYBRID_NO_PSO_CACHE=1` deshabilita el cache PSO;
  `pso_cache.bin` tiene cota práctica de 256 MiB (`LoadPsoCache` rechaza ficheros
  mayores).

## Limitaciones vigentes (Hito 6)

- **`pso_cache.bin` solo compute:** persiste únicamente blobs `CsFast`/`CsFallback`
  (stages 0/1); `GfxFast`/`GfxFallback` (stages 2/3 reservados en
  `shared/pso_cache.h`) no se persisten porque el warmer no tiene el stream gfx
  real del juego.
- **Sin hooks de `ID3D12PipelineLibrary` ni subobjects:** un PSO de malla cargado
  desde una pipeline library no se emula (fail-safe skip).
- **Multi-cola solo fail-safe:** si otra cola ejecuta command lists emuladas se
  degrada de forma segura.
- **`ExecuteIndirect(DISPATCH_MESH)`:** soportado solo en la cola/grafo
  soportado; prefijos `ROOT_CONSTANT`/CBV/SRV/UAV validados contra la root
  signature; `compacted + prefijos` degrada a FALLBACK legacy non-compacted;
  `pCountBuffer` usa un pre-pass CS `cs_6_0` compilado con DXC COM (sin DXC se
  omite fail-safe); `MaxCommandCount=0` es no-op; límites `MaxCommandCount<=4096`
  y stride `<=512` B; cualquier caso no soportado hace skip sin llamar al
  `ExecuteIndirect` real.
- **Auto-FAST y regla 4:** `MESH_HYBRID_AUTO_FAST` ON por defecto promociona
  FAST sin entrada de registro solo si `kReasonNotFound`, sin AS, topología
  triángulo, layout-hash válido y bundle saneado (`NAN_SANITIZED`, nunca
  `NAN_FREE_FAST`); con entrada de registro desconocida/deformada/rechazada se
  mantiene el FALLBACK completo. `MESH_HYBRID_AUTO_FAST=0` lo desactiva.
- **FALLBACK perezoso:** no reduce de forma apreciable `pso_create_ms` en este
  host (variación dentro del ruido, +1.5–3.3 % en esta pasada); el coste
  dominante es el PSO stand-in + variante FAST.
- **Samples:** `MeshletCull`/`DynamicLOD` rechazan por contrato AS/topología
  (`E_INVALIDARG`, `hresult` vacío o `0x80070057`) y sus fallos se registran en
  `logs/failed/`; `MeshletInstancing` emula 24/24.
- **Varianza del iGPU y del host:** usar medianas, deltas intra-pasada y repetir
  en host silencioso; `ColdStart` tiene outliers en la primera repetición de cada
  configuración `mesh-hybrid`.


---

📡 daily picks: [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
