# tools/dxil — prueba manual de `mesh_dxil`

`src/dxil/` implementa el traductor DXIL (Hito 3) como librería C++20
(`mesh_dxil`) que enlaza `d3d12_proxy`/`mesh_warmer`. **La integración en la
build la hace CMake vía `dx12-proxy`/`verifier`** (`file(GLOB_RECURSE
src/dxil/*.cpp)` + `dxc_sdk`, `MESH_HYBRID_WITH_DXC=1`); este directorio solo
contiene una prueba manual fuera de `build/` y no modifica `CMakeLists.txt`.

`selftest.cpp` ejercita la API pública: `ConvertMeshShader` (FAST compacted R16
ABI 11 + FALLBACK), SM real del MS (6.5 → `cs_6_5`/`vs_6_5`), desensamblado con debug
`-Zi -Qembed_debug`, `LoadBundle`, rechazos `AMPLIFICATION`/topología, JSON de
fallo con `"0x%08x"`, secuencia de cache poisoning (force_fallback →
allow_fast → hit), B2 (hash mismatch), B9 (bundle corrupto), límites
acotados, `lower16` (incluido PS `ps_6_3 -Zi` con `%.i16`), `NullVsBytecode` y
`ConvertDumpDirectory`.

## Compilación manual (fuera de `build/`)

Desde un *Developer Command Prompt* de VS (x64), con `dxcompiler.dll` y
`dxil.dll` del Windows SDK junto al `.exe` (o en `PATH`):

```bat
cl /nologo /std:c++20 /permissive- /W4 /EHsc /utf-8 /Zc:__cplusplus ^
   /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
   /DMESH_HYBRID_WITH_DXC=1 /Ishared /Isrc\dxil ^
   /Fe:%TEMP%\selftest.exe /Fo:%TEMP%\ ^
   tools\dxil\selftest.cpp src\dxil\dxil_converter.cpp src\dxil\llvm_ir.cpp ^
   src\dxil\dxc_com.cpp src\dxil\registry_min.cpp
copy "%WindowsSdkDir%\bin\10.0.26100.0\x64\dxcompiler.dll" %TEMP%\
copy "%WindowsSdkDir%\bin\10.0.26100.0\x64\dxil.dll" %TEMP%\
```

## Uso

```bat
rem Compila MeshletMS/MeshletPS con flags reales del sample
rem (ms_6_5 -Zi -Qembed_debug / ps_6_3 -Zi -Qembed_debug) y con -O3,
rem y ejecuta selftest en ambos casos + ConvertDumpDirectory.
python tools\dxil\smoke.py --selftest %TEMP%\selftest.exe
```

`selftest.exe <dir>` espera `<dir>\ms.cso` y `<dir>\ps.cso`, y escribe
bundles de prueba en `cache*/` y fallos en `failed/` del directorio actual.
Modos adicionales:

- `selftest.exe flags`: test puro sin GPU/DXC de Hito 5A Fase 2 + Hito 5B
  ABI 11: validacion `NAN_FREE_FAST`, `INDEX_R16` (bit 7) y `COMPACTED`
  (bit 8) en variantes FAST/FALLBACK (conflictos, bits `AVAILABLE|INDEX_ONLY`
  exigidos, bit reservado `1<<9`), layout compacted (`kMaxFastGroups=3264` y
  cota uint16 `max_groups <= 65536/max_verts` en R16: 1024 con `max_verts=64`,
  256 con `max_verts=256`, `idx_region`, `kTrashOffset=256 MiB+64 KiB`,
  `kIndirectCountOffset`) y compatibilidad de cache NanFree vs sanitizado
  (`trust_asset_finite`, `force_fallback`). El selftest principal exige que la
  variante FAST salga compacted R16 (`flags=0x187`, `index_size=2`,
  `rawBufferStore.i16` de `trunc i32 (gv+v) to i16`, wave ops + `atomicBinOp`
  canonico + `BaseVertexLocation=0` + region de argumentos indirectos en el CS).
- `selftest.exe topo`: contrato de topologia sin DXC (registro vs metadata).
- `selftest.exe trysingle <shader.cso>`: convierte un MS suelto (p.ej.
  `-enable-16bit-types` para probar `lower16` real).
- `selftest.exe dump <log_dir> <cache_root> [registry.bin]`: ejecuta
  `ConvertDumpDirectory` sobre `capture.jsonl` + `shaders/<sha>.*.dxil`.

## Auditoria estatica de seguridad runtime

`audit_runtime_safety.py` verifica sobre un bundle ya generado (p.ej. tras
`smoke.py --keep` o `selftest`) que:

- las instrucciones de memoria originales del MS (`bufferLoad` /
  `rawBufferLoad` / `bufferStore` / `rawBufferStore` / `cbufferLoadLegacy` /
  `createHandle`) se conservan intactas en `fast_cs`, `fallback_cs` y
  `fast_vs` (solo se elimina `, !dbg`/comentarios);
- no aparece ningun `rawBufferLoad`/`bufferLoad` nuevo sobre handles del juego
  (los loads extra son solo de los recursos emu space999);
- en SM 6.5 legacy `createHandle(class, rangeId, index)` coincide con la
  posicion real de cada recurso en `dx.resources` (`rangeId` = ID/posicion en
  la lista SRV/UAV/CBV, `index` = lowerBound/registro) y los recursos emu
  anadidos (UAV `u0`, SRV `t0`/`t1`, CBV `b0` en space999) no colisionan con
  los del juego;
- el VS FALLBACK generado declara `StructuredBuffer<uint4/uint2/uint>` con
  stride 16/8/4 y su indice es
  `idx_region//unit + vid*(vertex_bytes//unit) + r` (elementos), align 4.

```bat
python tools\dxil\audit_runtime_safety.py --dxc "%WindowsSdkDir%\bin\10.0.26100.0\x64\dxc.exe" ^
    --ms <dir>\ms.cso --ps <dir>\ps.cso --bundle <dir>\cache\v11\<hash16>
```
