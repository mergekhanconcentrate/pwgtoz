# Hito 7 — Diseño de Emulación de Amplification Shaders (`AS + MS`)

## 1. Objetivo
Emular pipelines `AS + MS` (y topología `line` usada por los overlays de depuración) sin hardware `MeshShaderTier`, validado contra los samples oficiales `refs/D3D12MeshShaders`:
- **`MeshletCull`** (`MeshletAS.cso` + `MeshletMS.cso` + `FrustumMS.cso` + `NormalConeMS.cso` + `BoundingSphereMS.cso`)
- **`DynamicLOD`** (`MeshletAS.cso` + `MeshletMS.cso`)

## 2. Hallazgos reales del desensamblado DXIL (`dxc.exe -dumpbin`)
| Sample / Shader | Stage / SM | NumThreads | Payload | Topología | Intrínsecos clave |
|---|---|---|---|---|---|
| `MeshletCull/MeshletAS` | `as_6_5` | `(32,1,1)` | `%struct.Payload { [32 x i32] }` (**128 B**) | — | `threadId.i32`, `wavePrefixOp(136)`, `waveAllOp(135)`, `dispatchMesh(173)` |
| `MeshletCull/MeshletMS` | `ms_6_5` | `(128,1,1)` | `128 B` | `triangle` (raw `2`), 64v / 126p | `groupId.i32`, `getMeshPayload(170)`, `setMeshOutputCounts(168)`, `emitIndices(169)` |
| `MeshletCull/FrustumMS` | `ms_6_5` | `(32,1,1)` | `0 B` | `line` (raw `1`), 8v / 12p | `setMeshOutputCounts(168)`, `emitIndices(169)` (3er idx = 0) |
| `MeshletCull/NormalConeMS` | `ms_6_5` | `(128,1,1)` | `0 B` | `line` (raw `1`), 128v / 128p | `groupId.i32`, `setMeshOutputCounts(168)`, `emitIndices(169)` |
| `DynamicLOD/MeshletAS` | `as_6_5` | `(32,1,1)` | `%struct.Payload { [8 x i32], [9 x i32], [32 x i32], [9 x i32] }` (**232 B**) | — | `threadId.i32`, `wavePrefixOp`, `waveAllOp`, `dispatchMesh(173)` |
| `DynamicLOD/MeshletMS` | `ms_6_5` | `(128,1,1)` | `232 B` | `triangle` (raw `2`), 64v / 126p | `groupId.i32`, `getMeshPayload(170)`, `waveReadLaneFirst`, `setMeshOutputCounts`, `emitIndices` |

Metadata DXIL observada:
- Estado AS (prop tag `10`): `!{ !<numthreads>, i32 <payload_bytes> }`
- Estado MS (prop tag `9`): `!{ !<numthreads>, i32 <max_verts>, i32 <max_prims>, i32 <topology_raw>, i32 <payload_bytes> }`

## 3. Layout de Scratch (`space 999`, `u0` / `t0` — sin nuevos parámetros root)
| Región | Offset | Tamaño | Descripción |
|---|---|---|---|
| Índices + Vértices | `0` | `256 MiB` | Layout existente (`kScratchCap`) |
| `kDrawArgsOffset` | `256 MiB` | `64 KiB` | Args `DrawIndexedInstanced` |
| `kTrashOffset` | `256 MiB + 64 KiB` | `1 MiB` | Sumidero fuera de rango |
| `kAsHeaderOffset` | `0x10110000` | `256 B` | `[+0] totalMsGroups`, `[+4] totalPayloads`, `[+8] overflow`, `[+16..+24] dispatchArgs {x,y,z}` |
| `kAsWorklistOffset` | `0x10110100` | `4 MiB` | Hasta `262,144` entradas de `16 B`: `{payloadSlot, localGx, localGy, localGz}` |
| `kAsPayloadPoolOffset` | `0x10510100` | `16 MiB` | Pool de payloads alineados a `16 B` (`payloadStride = align16(payloadBytes)`) |

Tamaño total del scratch: `277 MiB + 64 KiB + 256 B` (sin cambiar la root signature).

## 4. Traducción DXIL (`AS_CS` y `MS_CS`)
1. **`ConvertAs` (`as_6_x` -> `cs_6_x`):**
   - Conserva las operaciones `wave*` y `threadId`/`groupId` nativas de Compute SM 6.5.
   - Reemplaza `dx.op.dispatchMesh(173, mx, my, mz, payloadPtr)` por:
     - `barrier(groupSync)`
     - Hilo `tid == 0`: calcula `mTotal = mx*my*mz`; si `mTotal > 0`, reserva `pslot = atomicAdd(header+4, 1)` y `wbase = atomicAdd(header+0, mCount)` acotados a la capacidad del worklist/pool; actualiza `dispatchArgs.x` con `atomicUMax(header+16, min(wbase+mCount, kMaxAsMsGroups))` y `dispatchArgs.y=1, z=1`; si no cabe, marca `overflow=1` y `mCount=0`.
     - `barrier(groupSync)`
     - Copia cooperativa de `ceil(payloadBytes/4)` dwords desde `@s_Payload` (`addrspace(3)`) hacia `kAsPayloadPoolOffset + pslot*payloadStride`.
     - Relleno cooperativo de `mCount` entradas en `kAsWorklistOffset + (wbase+k)*16`.
2. **`ConvertMs` con `has_as=true` (`ms_6_x` -> `cs_6_x`):**
   - En el prólogo lee `{pslot, localGx, localGy, localGz}` desde `kAsWorklistOffset + g*16`.
   - Reemplaza `dx.op.groupId(94, c)` por `localGx/localGy/localGz`.
   - Reemplaza `dx.op.getMeshPayload(170)` por un `alloca %struct.Payload` (addrspace 0, sin `addrspacecast`) relleno desde `kAsPayloadPoolOffset + pslot*payloadStride`.
   - `line` topology (`topology_raw == 1`): `vertsPerPrim = 2`, `stride = 8 B/prim` (R32), `mask = 3`. Solo ruta `FALLBACK`.
3. **Flujo GPU en `HandleDispatchMesh` / `HandleExecuteIndirectMesh`:**
   - Zero `kAsHeaderOffset` (32 B) + `kDrawArgsOffset` (4 B)
   - `scratch -> UAV` → `AS_CS` → `UAV barrier` → `MS_CS (ExecuteIndirect dispatchSig)` → `scratch -> kScratchRead` → `DrawIndexed (ExecuteIndirect drawIndexedSig)`
   - Si todos los grupos `AS` son descartados, `dispatchArgs = {0,0,0}` y `drawArgs = {0,...}`: cero crashes y cero geometría obsoleta.

## 5. Persistencia de bundle (`MetaFile` 208 B, sin romper ABI 11)
Los 3 campos `MetaFile::reserved[0..2]` (antes 0) se usan cuando `as_cs.dxil` existe:
- `reserved[0] = as_cs_size` (`0` si no hay AS)
- `reserved[1] = as_cs_crc32` (`0` si no hay AS)
- `reserved[2] = as_payload_bytes` (`0` si no hay AS)
Los bundles sin AS conservan `reserved[0..2] == 0` y el mismo CRC byte a byte.

## 6. Seguridad / Fail-safe
- `payloadBytes` fuera de `(0, 16384]` o > `kAsPayloadPoolBytes` → rechazo limpio (`0x80070057`) con log en `logs/failed/`.
- Overflow de `worklist` o `payloadPool` → flag `overflow=1` y recorte seguro en GPU (nunca escribe fuera del scratch).
- `AS + MS` siempre usa ruta `FALLBACK` con saneamiento `NaN`/Inf y `lower16` obligatorio.
- `PsoStage::AsCs = 4` / `JobStage::AsCs = 4` soportados en `shared/pso_cache.h` y `mesh_warmer.exe`.


---

📡 daily picks: [https://194-242-56-10.sslip.io/m/gh](https://194-242-56-10.sslip.io/m/gh)
