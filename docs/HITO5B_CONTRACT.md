# Hito 5B — Contrato de integración (ABI 11)

> Contrato acordado por el arquitecto para el Hito 5B, implementado y auditado
> por `verifier` (cierre Hito 5B, ABI 11): `dxil-translator` (conversor FAST
> compactado + R16), `dx12-proxy` (dispatch indirecto,
> `ExecuteIndirect(DISPATCH_MESH)`, consumo de `CachedPSO`), `mesh-analyst`
> (esquema/analizador Python y benchmark) y `verifier` (auditoría).

## 1. Cambios de contrato binario

- `kConvertAbiCurrent` sube de **10 a 11** de forma sincronizada en
  `shared/mesh_registry.h` y `tools/registry_schema.py`. Los bundles de caché
  pasan a `<cache_root>/v11/<layout_hash_hex16>/`.
- `MetaFile` (208 B) y `VariantMeta` (64 B) conservan su layout. Se añaden dos
  bits a `VariantMeta.flags`:
  - `kVariantFlagIndexR16 = 1u << 7`: la variante FAST escribe índices de salida
    `uint16` (`6 B/triángulo`) en scratch.
  - `kVariantFlagCompacted = 1u << 8`: la variante FAST compacta primitivas vivas
    y publica argumentos `DrawIndexedInstanced` por grupo.
  - Bits conocidos: `0x1FF` (0..8); 9..31 reservados y rechazados.
  - Ambos bits solo se permiten en la variante FAST y exigen `AVAILABLE|INDEX_ONLY`.
- Semántica ABI 11 de `VariantMeta.index_size`: tamaño del índice de **salida**
  en scratch. `fallback.index_size == 4`; `fast.index_size` es 2 si y solo si
  `INDEX_R16` está activo, y 4 en la ruta legacy non-compacted. El campo
  `MregGeometry.index_size` del registro sigue siendo el tamaño de índice de
  **entrada** del asset (evidencia por-draw `b1[0]`).
- Región de argumentos indirectos en scratch (`mh::dxil`):
  - `kScratchCap = 256 MiB` (sin cambios).
  - `kDrawArgsOffset = kScratchCap` (sin cambios).
  - `kIndirectDrawArgStride = 20` (`D3D12_DRAW_INDEXED_ARGUMENTS`, 5 dwords).
  - `kDrawArgsRegionBytes = 64 KiB` (amplía la región de 256 B de ABI 10).
  - `kIndirectCountReserveBytes = 256`; `kMaxFastGroups = (65536 - 256) / 20 = 3264`.
  - `kIndirectCountOffset = kDrawArgsOffset + kDrawArgsRegionBytes - 16`:
    `u32` con `min(dimx*dimy*dimz, max_groups)` escrito por el CS (count buffer
    GPU-side para `ExecuteIndirect` indirecto).
  - `kTrashOffset = kScratchCap + kDrawArgsRegionBytes` (256 MiB + 64 KiB).
  - `VariantMeta.draw_args_offset == kDrawArgsOffset` y
    `VariantMeta.trash_offset == kTrashOffset` en ambas variantes.

## 2. Variante FAST compactada + R16

- `idx_bytes_por_grupo = max_prims * 3 * index_size` (R16: `6 * max_prims`;
  R32 legacy: `12 * max_prims`).
- FAST compacted:
  `max_groups = min(kScratchCap / idx_bytes_por_grupo, kMaxFastGroups)`,
  `idx_region = align256(max_groups * idx_bytes_por_grupo)`,
  `vertex_bytes = 0`.
- Bloque fijo por grupo `g_local` (id local del chunk):
  - Índices compactados de primitivas vivas al principio del bloque. El valor
    de índice es el índice global de vértice del chunk `g_local * max_verts + v`
    (en R16 se trunca a `i16`, por eso `max_groups <= 65536 / max_verts`).
    `BaseVertexLocation` de los argumentos indirectos es **0**: en Direct3D 12
    `SV_VertexID` no incorpora `BaseVertexLocation` (solo afecta al fetch fijo
    de VB), y el VS FAST deriva el grupo de `SV_VertexID / max_verts`.
  - Argumentos indirectos en `kDrawArgsOffset + g_local * 20`:
    `{IndexCountPerInstance = livePrims*3 (atómico), InstanceCount=1,
    StartIndexLocation = g_local*max_prims*3,
    BaseVertexLocation = 0, StartInstanceLocation=0}`.
  - Cota R16: `limit = min(kMaxFastGroups, 65536 / max_verts)`; con
    `max_verts=64` → `max_groups=1024`, `idx_region=774144`; con `max_verts=256`
    → `max_groups=256`. Para R32 compacted `limit = kMaxFastGroups = 3264`.
  - El CS usa `wavePrefixOp`/`waveAllOp` + `waveReadLaneFirst` (equivalente al
    patrón `WavePrefixCountBits` de lanes activos) para el offset intra-wave y
    un `dx.op.atomicBinOp.i32` (add, operando atómico 0 y offset correctos) por
    wave al `IndexCountPerInstance` del grupo; elimina el relleno degenerado en
    la ruta compactada.
  - `emitIndices` en FAST R16 se traduce a 3 stores `dx.op.rawBufferStore.i16`
    (6 B/primitivo); si la generación compactada/R16 falla en DXC el conversor
    reintenta la ruta FAST legacy R32 non-compacted (fail-safe, sin perder FAST).
- Proxy (`HandleDispatchMesh`):
  - FAST compacted: por chunk, tras el dispatch CS y la transición de scratch,
    usa `ExecuteIndirect(DRAW_INDEXED)` con la firma interna stride 20 y
    `MaxCommandCount = nx*ny*nz`, `pArgumentBuffer = scratch`,
    `ArgumentBufferOffset = kDrawArgsOffset`, `pCountBuffer = nullptr`.
    `IBV.Format = R16_UINT` si `INDEX_R16`, si no `R32_UINT`.
  - FALLBACK y FAST legacy: draw directo como hasta ABI 10 (`R32_UINT`).
- Validación `ValidateFastVariant`: coherencia flags/`index_size`, fórmula
  exacta de `max_groups`/`idx_region`, `max_groups <= 3264` y
  `idx_region <= kScratchCap`.

## 3. `ExecuteIndirect(DISPATCH_MESH)`

- Se intercepta `Hk_ClExecuteIndirect` para firmas registradas con
  `D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH` (firma simple: 1 argumento,
  `ByteStride == 12`).
- Soporte: `countBuffer == nullptr`, `1 <= MaxCommandCount <= 64`, PSO/root
  signature emulados listos. Sin count buffer ni count por grupo se salta el
  draw (fail-safe) y se registra el motivo; nunca se ejecuta el
  `DISPATCH_MESH` real.
- Patrón por comando (portado de `refs/MeshEmu/proxy/proxy.cpp`):
  1. `scratch -> UAV`; compute CS de la variante; `t1` apunta al registro
     `{x,y,z}` del juego; `ExecuteIndirect` con firma interna
     `DISPATCH` (stride 12) sobre el registro del juego.
  2. `scratch -> kScratchRead`; graphics PSO; `t0 = scratch`, `t1 = registro
     del juego`, `b0 = {0,0,0}`; IBV según variante.
  3. FAST compacted: `ExecuteIndirect(DRAW_INDEXED)` con
     `MaxCommandCount = kMaxFastGroups`, `pArgumentBuffer = scratch @ kDrawArgsOffset`,
     `pCountBuffer = scratch @ kIndirectCountOffset`. FALLBACK/legacy:
     `ExecuteIndirect(DRAW_INDEXED)` sobre el draw args único que escribió el CS
     en `kDrawArgsOffset` usando el registro del juego como count buffer
     (`x == 0` no dibuja).
- Los grupos que excedan `max_groups` en un `ExecuteIndirect` indirecto siguen
  la política MeshEmu: se descartan de forma segura (escritura a trash) y se
  documenta.

## 4. Caché de PSO (`cache/pso_cache.bin`)

- Formato en `shared/pso_cache.h` (header-only, LE empaquetado, CRC-32 IEEE),
  cabecera de 64 B (`magic "MHPC"`, versión, `adapter_luid`, `driver_version`,
  `entry_count`, `entry_size=48`, `total_size`, `crc32`) y entradas de 48 B
  (`layout_hash`, `bundle_crc32`, `stage` 0..3, `blob_offset`, `blob_size`,
  `blob_crc32`, `aux_hash`, reservados) seguidas de blobs alineados a 8 B.
- `stage`: `0 CsFast`, `1 CsFallback`, `2 GfxFast`, `3 GfxFallback`.
  El warmer persiste solo los blobs **compute** (stage 0/1, `aux_hash = 0`): el
  stream gfx que construye el warmer es sintético (sin los subobjetos reales
  del juego: `DSV_FORMAT`, `DEPTH_STENCIL1`, `FLAGS`, `NODE_MASK`,
  `SAMPLE_MASK`, `VIEW_INSTANCING`, etc.) y el driver rechazaba los blobs gfx
  con `E_INVALIDARG`. Los PSO gfx se siguen compilando/calentando en el
  warmer, pero no se persisten. El merge del warmer poda stage > 1 y entradas
  antiguas del mismo `(layout_hash, stage)` con `bundle_crc32` obsoleto.
- Identidad `driver_version`: UMD version (`CheckInterfaceSupport`) mezclada
  (SplitMix64) con una huella FNV-1a-64 de `(file_size, ftLastWriteTime)` del
  `D3D12Core.dll` cargado en el proceso. Así warmer y proxy solo comparten
  cache si usan el mismo runtime (p.ej. ambos Agility 1.618.3); inbox vs
  Agility difieren y el proxy ignora el cache de forma fail-safe. `kMaxFileBytes
  = 256 MiB` limita el tamaño aceptado por `LoadPsoCache`/`SavePsoCache`.
- Ruta por defecto: `MESH_HYBRID_PSO_CACHE` / `--pso-cache` o, si el cache root
  termina en `translated`, `<padre>/pso_cache.bin` (por defecto
  `cache/pso_cache.bin`).
- `mesh_warmer.exe` recoge `ID3D12PipelineState::GetCachedBlob()` de los PSOs
  compute compilados y fusiona/escribe el fichero atómicamente validando
  `adapter_luid + driver_version`; reporte con `pso_cache_path`,
  `pso_cache_written`, `pso_cache_entries`, `pso_cache_error`. Con
  `--exe-name` (staging) y `--sdk-version/--sdk-path`, el hijo staged copia
  también la carpeta relativa del Agility SDK (`D3D12\D3D12Core.dll`).
- El proxy consume el blob vía `CachedPSO` en `CreateCsPso` (campo `CachedPSO`
  de `D3D12_COMPUTE_PIPELINE_STATE_DESC`) solo si `layout_hash`,
  `bundle_crc32`, `stage` y la identidad `adapter_luid + driver_version`
  coinciden. `CreateGfxPso` no usa `CachedPSO`. Si el driver rechaza un blob
  compute, reintenta sin `CachedPSO` (fail-safe) y lo deja en diagnóstico.
- `ExecuteIndirect(DISPATCH_MESH)` en FAST compacted reinicia a 0 el contador
  GPU `kIndirectCountOffset` (copia de 4 bytes desde un buffer cero) antes del
  CS de cada comando, de modo que un registro con `x*y*z == 0` (CS no
  invocado) ejecuta 0 draws en vez de reutilizar un contador obsoleto.

## 5. Benchmark

- `scripts/bench_harness.cpp`:
  - Modo `cold`: mide `pso_create_ms` y `first_frame_ms` (1 frame, sin warmup)
    además del `pixel_hash`.
  - `HARNESS_GRID_X/HARNESS_GRID_Y` permiten escenas más grandes (por defecto
    9x9) ajustando la transformación de la escena.
- `scripts/run_benchmark.ps1`:
  - `-Mode Standard` (por defecto): benchmark actual 9x9.
  - `-Mode Large`: workload ~10× grupos (27x30 = 810) donde el ahorro de ancho
    de banda FAST R16 frente a FALLBACK debe ser dominante.
  - `-Mode ColdStart`: tiempo de creación de PSO + primer frame, caché fría de
    MeshEmu frente a mesh-hybrid precalentado con `mesh_warmer.exe`
    (`cache/pso_cache.bin`).
- `scripts/bench_reference.py` acepta `--grid-x/--grid-y`.
- `docs/BENCHMARK.md` recoge metodología, resultados y limitaciones.


---

[📡 free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
