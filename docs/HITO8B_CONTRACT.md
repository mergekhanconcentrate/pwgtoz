# Hito 8B — Contrato Técnico (paridad con `mesh-hybrid-rs v0.9.0`)

Rama: `hito-8` → `master` (base `b353007`, Hito 8A `v0.9.0-alpha.0`). ABI del registro binario **sin cambios** (`kConvertAbiCurrent = 11`, `shared/mesh_registry.h` sincronizado byte a byte con `tools/registry_schema.py`). Estado: **cerrado, auditado y publicado (`v0.9.0`)**.

`build/bin/Release/d3d12.dll` SHA-256: `cebc5c99ee381d9c77064f3b2cf5f59fbd7ed33d872840ef02485f8591728376`.

## 1. Bloque 1 — Auditoría LLVM 3.7 (`CALL`) + *Stride* dinámico de `FALLBACK`
- **Auditoría `CALL` / `resolve_rel_val` (`src/dxil/llvm_ir.cpp` vs `refs/mesh-hybrid-rs/crates/mh-dxil/src/ir.rs`):**
  - El conversor C++ delega la decodificación de bitcode DXIL/LLVM 3.7 a `IDxcCompiler3::Disassemble` (`src/dxil/dxc_com.cpp`) y trabaja sobre texto LLVM IR desensamblado, no sobre un parser binario de bitcode propio.
  - Por tanto, el bug de IDs relativos *bare* / resta envolvente de 32 bits en parámetros fijos de `CALL` corregido en Rust `mh-dxil/src/ir.rs` no existe en C++.
- ***Stride* dinámico de `FALLBACK`:**
  - Confirmado cableado en runtime (`align256(max(used_idx_bytes, used_vtx_bytes))` con `used_vtx_bytes = groups * max_verts * vertex_bytes` y 32 slots disjuntos) y propagado en `meta_index.bin` (`MHMI v1`: `fb_max_verts`, `fb_vertex_bytes`).
  - Cubierto con test de regresión de 32 slots disjuntos (`kIdxRegion = 64 MiB`, `kVertexBytes = 36`) en `tests/cpp/test_hito8_barrier_fusion.cpp` y validación de metadatos/rechazos en `tests/cpp/test_hito8_meta_index.cpp`.

## 2. Bloque 2 — `Tier-1 Packed Vertex Scratch (FP16)` (`MESH_HYBRID_PACKED_ATTR=auto|off`)
- **Flag de variante (`src/dxil/dxil_converter.h`, `src/proxy/emu_logic.{h,cpp}`):**
  - `kVariantFlagPackedAttr = 1u << 9` (`0x200`), `kKnownVariantFlagsMask = 0x3FFu`. Permitido en `FALLBACK` y rechazado en `FAST` / `auto-FAST`.
  - Política `MESH_HYBRID_PACKED_ATTR=auto|off` (`auto` por defecto). `CacheMetaMatchesRequest` invalida hits empaquetados cuando el usuario pide `off`.
- **Conversión DXIL (`src/dxil/llvm_ir.{h,cpp}`, `src/dxil/dxil_converter.cpp`):**
  - `IsCompressibleAttr` (`!SV_* && comp==9 && interp!=1 && rows==1`) y `PlanLayoutPacked`: `SV_Position` y atributos no comprimibles permanecen en `float32` exacto; los interpolados `float32` comprimibles se empaquetan a `f16` (`dx.op.legacyF32ToF16` opcode 130 + `rawBufferStore.i16` en CS, `StructuredBuffer<uint>` + `f16tof32` en `GenVsPacked`), con fallback automático por atributo y flag `out_flags |= 0x20`.
- **Reducción de `vertex_bytes` verificada (idéntica a Rust `v0.9.0`):**
  - `MeshletRender` (`dc8fcd9ae1af148f`): `48 -> 36 B` (`fb_flags=0x205`).
  - `MeshletInstancing` (`9e491ecfe3c634b4`): `48 -> 36 B` (`fb_flags=0x205`).
  - `MeshletCull` (`4636dd0b45290697`): `48 -> 36 B` (`fb_flags=0x215`, AS+MS); secundarios `5d47f1414644e3a6` (`24 B`, `0x205`), `a10a2b8bb85c3ef7` (`32 B`, `0x5`), `b7d19921fc9b5789` (`32 B`, `0x5`).
  - `DynamicLOD` (`f51c32335a277038`): `64 -> 44 B` (`fb_flags=0x215`, AS+MS).
  - `ms_game` (`983fa4a8d7cae8a3`): `24 -> 20 B` (`0x205` vs `24 B` `0x5`).
- **Paridad de píxeles (`build/verify_hito8b/`):** `std_fast vs std_fb_unpacked` y `std_fast vs std_fb_packed`: `exact=True`, `max_delta=0`, `big_gt2=0` (`0xc8ac65937b9d7649`, 51044 px).

## 3. Bloque 3 — `Tier-0 Direct Pull-VS` (`MESH_HYBRID_TIER0=auto|off|force`)
- **Conversión Pull-VS (`src/dxil/llvm_ir.{h,cpp}`):**
  - Portados `AnalyzePullVsEligibility` y `ConvertMsToPullVs` desde `refs/mesh-hybrid-rs/crates/mh-dxil/src/pull_vs.rs`: `AddGroupBounds`, clonado doble pasada, slicing estático hacia atrás, poda de CFG/bloques vacíos, simplificación de phi, `vt` vía phi SSA, bloque `emu.invalid` con `SV_Position=NaN`, reconstrucción por eje usado y preservación de flags MS originales.
  - `PvsNormalizeQuotedLabels`: normaliza etiquetas de bloque entrecomilladas mangled por MSVC que emite `IDxcCompiler3::Disassemble` (p. ej. `"\01?GetVertexIndex@@YAIUMeshlet@@I@Z.exit":`).
- **Pipeline, caché y runtime (`shared/pso_cache.h`, `src/warmer/`, `src/proxy/`):**
  - `PsoStage::GfxTier0 = 5` y 6ª etapa `JobStage::VsTier0 = 5` (`"vs_tier0"`, `"tier0"`) en `mesh_warmer.exe`, propagando `kTier0Available` y `kFallbackPackedAttr` en `meta_index.bin` (`MHMI v1`).
  - `Bundle`: `tier0_vs.dxil` almacenado con `meta.reserved[0..1]` cuando `dxil_as_hash == 0` e incluido en `ComputeBundleCrc`.
  - `kEmuOffDwords = 6` (`[ox, oy, oz, nx, ny, nz]`) en `track.{h,cpp}`, `emu.cpp` y `warmer_d3d12.cpp` (necesario tanto para `EmuGroupBounds` como para interoperabilidad `ID3D12PipelineLibrary1`).
  - Dispatch directo en `src/proxy/emu.cpp`: `DrawInstanced(max_prims * 3, groups, 0, 0)` sin compute, scratch ni barreras (solo `DispatchMesh` directo; `ExecuteIndirect` sigue en `FAST`/`FALLBACK`). Política `MESH_HYBRID_TIER0`: `auto` (defecto, prefiere `FAST`), `force` (opt-in Tier-0) y `off`.
- **Validación `IDxcValidator` (`dxc::Assemble` `hr=0x00000000`):**
  - `MeshletRender` (`MeshletMS.cso`): `9956 B` (`eligible=1 mv=64 mp=126 nt=128 san=1`, `res=(9956, 3181013467, 0)`).
  - `MeshletInstancing` (`MeshletMS.cso`): `12348 B` (`eligible=1 mv=64 mp=126 nt=128 san=1`, `res=(12348, 3504685637, 0)`).
  - `ms_game.dxil`: `5496 B` (`eligible=1 mv=64 mp=98 nt=128 san=1`).
- **Paridad Tier-0 (`MESH_HYBRID_TIER0=force`):**
  - `std_fast vs std_tier0`: `exact=True`, `max_delta=0`, `big_gt2=0` (`0xc8ac65937b9d7649`, 51044 px).
  - `large_fast vs large_tier0`: `exact=True`, `max_delta=0`, `big_gt2=0` (`0x46d12c32f7bd7fad`, 50821 px).
  - `MeshletRender`: `hits=8 skipped=0 warn_err=0 failed_files=0`.
  - `MeshletInstancing`: `hits=8 skipped=0 warn_err=0 failed_files=0`.
- **Interoperabilidad cruzada bidireccional (`Rust v0.9.0 <-> C++`, `ms_game.dxil` + `ps_simple.dxil`, SDK 618):**
  - Warmup C++ (`--sdk-version 618 --sdk-path ".\D3D12\"`): `compiled=5 failed=0 mi_entries=1 mi_blobs=3 mi_bytes=15896`, `pso_cache.bin entries=5` (`cs_fast:ok, cs_fallback:ok, vs_fast:ok, vs_fallback:ok, vs_tier0:ok`).
  - **C++ -> Rust `v0.9.0` (`auto`):** `meta_index_hit=1 pipeline_lib_hit=2`, `pixel_hash=0xc8ac65937b9d7649`, `covered_pixels=51044`, `variant=FAST`.
  - **C++ -> Rust `v0.9.0` (`force`):** `meta_index_hit=1 pipeline_lib_hit=2`, `pixel_hash=0xc8ac65937b9d7649`, `covered_pixels=51044`, `variant=TIER0 tier0=1`.
  - **Rust `v0.9.0` -> C++ (`auto`):** `meta_index_hit=1 pipeline_lib_hit=2`, `pixel_hash=0xc8ac65937b9d7649`, `covered_pixels=51044`, `variant=FAST`.
  - **Rust `v0.9.0` -> C++ (`force`):** `meta_index_hit=1 pipeline_lib_hit=2`, `pixel_hash=0xc8ac65937b9d7649`, `covered_pixels=51044`, `variant=TIER0 tier0=1`.

## 4. Bloque 4 — Verificación previa a auditoría (`v0.9.0`)
- Build Release x64 `/W4`: **0 errores, 0 warnings** (`mesh_dxil.lib`, `d3d12.dll`, `mesh_registry_tests.exe`, `mesh_warmer.exe`).
- `ctest --test-dir build -C Release --output-on-failure`: **1/1 PASS** (`0.65s`, 9/9 suites incluyendo `test_hito8_meta_index`, `test_hito8_barrier_fusion` y `test_hito8b_tiers`).
- Python `unittest`: **91/91 OK**; `python tools/registry_schema.py --selftest`: **OK**.
- `dumpbin` sobre `build\bin\Release\d3d12.dll`: **0 imports estáticos** de `d3d12.dll` ni `dxcompiler.dll`, **70 exports exactos** (69 con nombre + `stub_Ordinal99 @99 NONAME`).
- `scripts/validate_samples.ps1 -Config Release` (`auto`): **4/4 OK** (`MeshletRender`, `MeshletInstancing`, `MeshletCull`, `DynamicLOD`, `skipped=0`, `logs/failed/` vacío).
- Higiene: `git status -s refs/` vacío y cero rutas personales (`C:\Users`) en `src/`, `shared/`, `tests/`, `tools/` y `docs/benchmark_results.json`.
- **Auditoría de cierre (`v0.9.0`):** se corrigió además `tools/analyze_meshes.py` (y `tests/python/test_analyze_cache_root.py`) para reconocer `VARIANT_FLAG_PACKED_ATTR = 1<<9` (`0x3FF`) y `tier0_vs.dxil`/`as_cs.dxil` en `meta.reserved[0..2]` y `bundle_crc32`, verificando `91/91` tests Python OK y la batería completa de 9 benchmarks cara a cara contra `MeshEmu 0.3.1-beta` (`docs/BENCHMARK.md`, `docs/benchmark_results.json`).
