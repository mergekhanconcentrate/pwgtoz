# Mapa de Arquitectura — `mesh-hybrid` (Paso 0)

> Estado: consolidado a partir de `refs/SCSKiller`, `refs/MeshEmu` y `refs/D3D12MeshShaders` (solo lectura).
> Este documento **no contiene código de implementación**; define la arquitectura de referencia y la propuesta inicial del contrato binario `mesh_registry.bin`.

Rutas citadas: las de `refs/MeshEmu/...` y `refs/SCSKiller/...` son relativas a la raíz de cada referencia. Las de `refs/D3D12MeshShaders/...` son relativas a `refs/D3D12MeshShaders/Samples/Desktop/D3D12MeshShaders/src/` salvo indicación expresa.

---

## 0. Resumen ejecutivo

| Pieza | Referencia principal | Conclusión para `mesh-hybrid` |
|---|---|---|
| Proxy `d3d12.dll` | `refs/MeshEmu/proxy` (interceptación de dibujo) + `refs/SCSKiller/proxy` (carga segura, `.def` completo, hooks de device factory) | Un solo DLL con thunks MASM + `p_tbl` con fallback `E_NOTIMPL`; carga del real de System32 con guarda `real != self`; vtable patching multi-vtable; `CreatePipelineState` en `ID3D12Device2` slot 47; interceptar también `D3D12GetInterface`/`ID3D12DeviceFactory`. |
| Conversión Mesh→Compute+Vertex | `refs/MeshEmu/converter/convert.py` + port Rust `refs/MeshEmu/conv/src` | Pipeline DXIL/LLVM-text con DXC 1.8.2502 (sin SPIRV-Cross). Dos rutas: **VS mode** (`index_only`, ruta rápida) y **fallback v5** (CS escribe índices + vértices empaquetados). |
| Búfer compacto de índices | `convert.py:362-369, 545-653` | **No hay prefix sum ni atomic append**: bloques fijos `maxPrims*12` B por grupo, relleno con triángulos degenerados `(gv,gv,gv)`. Índice siempre `R32_UINT`. |
| Saneamiento NaN/Inf | — | **No existe en MeshEmu**. Requisito propio de `mesh-hybrid`: insertarlo en la reescritura DXIL/HLSL y degradar a triángulo degenerado. |
| `lower16` | `convert.py:956-1015`, `proxy.cpp:602-608, 1688-1692` | No es empaquetado de índices a 16 bits: es lowering de ops nativas FP16/`half` a 32 bits para GPUs sin `Native16BitShaderOps`. Se aplica **siempre** a mesh shaders y a shaders del juego cuando el dispositivo no lo soporta o el PSO falla. |
| Meshlets objetivo | `refs/D3D12MeshShaders` (`MeshletRender` como fixture base) | Formato `MSHL` v0 LE, meshlets máx. 64 vértices / 126 primitivas, `PackedTriangle` 10/10/10 bits, vértice canónico `POSITION+NORMAL` stride 24, sin skinning/morph. |

---

## 1. Proxy `d3d12.dll`

### 1.1 Exports

**MeshEmu** (`refs/MeshEmu/proxy`):
- `d3d12.def:1-21`: **19 exports**, solo ordinales `@99`–`@117`.
  - `@99 X_Ord99 NONAME` (ordinal sin nombre).
  - `@101 D3D12CreateDevice = Proxy_D3D12CreateDevice` — único export implementado en C++ (`proxy.cpp:1703`).
  - `@108 D3D12DeviceRemovedExtendedData = X_DRED DATA` — buffer de 256 B en cero (`proxy.cpp:23`), no reenvía al real.
  - `@110 D3D12GetInterface = X_D3D12GetInterface` — thunk, no interceptado.
- `exports.asm:1-30`: tabla `p_tbl QWORD 18 DUP(0)` y macro MASM `THUNK name, idx` → `jmp qword ptr [p_tbl + 8*idx]`.
- `proxy.cpp:25-44`: tabla `kExports[18]` (nombre/ordinal ↔ índice). `proxy.cpp:1749`: relleno con `GetProcAddress` sin comprobar nulos.

**SCSKiller** (`refs/SCSKiller/proxy`):
- `d3d12.def:1-101`: **99 exports** en 3 bloques:
  1. `@99`–`@117`: mismo set moderno; `@101 D3D12CreateDevice = Proxy_D3D12CreateDevice`, `@110 D3D12GetInterface = Proxy_D3D12GetInterface`, resto `stub_*` a `stubs.asm`.
  2. `@1`–`@51`: exports legados (`D3D11CreateDevice @22`, `D3D11CreateDeviceAndSwapChain @23`, `D3D11On12CreateDevice @24`, `CreateDirect3D11DeviceFromDXGIDevice @16`, `D3DKMT* @2-12,25-47`, `D3DPerformance_* @48-51`, `EnableFeatureLevelUpgrade @13`, `OpenAdapter10/10_2 @14-15`). Los `D3D11CreateDevice*` son `Proxy_D3D11CreateDevice*` (`proxy.cpp:6954-6962`).
  3. `@200`–`@228`: API propia de control (`SCSKiller_Stats`, `SCSKiller_StartWarm`, ...; `proxy.cpp:6663-6760`).
- `stubs.asm:1-77`: `STUB name` = `EXTERN real_&name:QWORD; stub_&name: jmp QWORD PTR [real_&name]`.
- `proxy.cpp:7189-7202`: resolución en `DllMain`; exports ausentes se rellenan con `not_here` → `E_NOTIMPL` (`proxy.cpp:6369`).

**Ninguna referencia usa forwarders de linker** (`Foo = d3d12core.Foo`): todo el reenvío es runtime vía stubs/thunks.

**Estado actual de `mesh-hybrid`** (`src/proxy/d3d12.def:1-12`): solo 8 nombres sin ordinales, faltan ordinales 99–117 y nombres como `SetAppCompatStringPointer`, `GetBehaviorValue`, `D3D12DeviceRemovedExtendedData`, `D3D12PIX*`. Debe alinearse con la tabla real de `System32\d3d12.dll` (usar `refs/SCSKiller/proxy/d3d12.def` como punto de partida y verificar en máquina).

### 1.2 Carga del `d3d12.dll` real

**MeshEmu** (`proxy.cpp:1731-1754`, llamado desde `DllMain` `:1756-1762`):
- `GetSystemDirectoryW` + `LoadLibraryW(sys + "\\d3d12.dll")` (`:1742-1744`) — ruta absoluta a System32, sin flags `LOAD_LIBRARY_*`.
- Sin guarda `real == self`, sin `LOAD_LIBRARY_SEARCH_SYSTEM32`. Si falla la carga, escribe log y sigue cargado con `p_tbl` a cero (`:1745-1748`).

**SCSKiller** (`proxy.cpp:7138-7233`):
- Mismo `GetSystemDirectoryW` + `LoadLibraryW` (`:7163-7172`); si falla devuelve `FALSE` desde `DllMain` (`:7173`).
- Guarda Agility SDK: si el exe exporta `D3D12SDKPath`/`D3D12SDKVersion` y `System32\d3d12.dll` aún no está cargado, devuelve `FALSE` para no adelantarse (`:7165-7171`).
- Cadena opcional `next=<archivo>` desde `scskiller.cfg`: rechaza rutas (`\ / :`, `..`), rechaza `mod == self` (`:7185`) y exige `D3D12CreateDevice` (`:7187`).
- `pin_self` con `GetModuleHandleExW(... PIN)` (`:6373-6376`) antes de instalar hooks.
- `preload.cpp:27-38`: anti-self-load explícito `if (real == (HMODULE)self) return FALSE;` (la redirección `<exe>.local` aplica también a rutas completas).
- `hook_opti` (`:7132-7135`): inline hook en la entrada de `System32\d3d12.dll!D3D12CreateDevice` para capturar dispositivos creados directamente contra el DLL de sistema.

**Recomendación `mesh-hybrid`**: ruta completa a System32 + `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` + comprobación explícita `real != self` + check `D3D12SDKPath` + `pin_self`. **Descartado explícitamente** el encadenado `next=` de SCSKiller y cualquier forwarding a otro proxy: regla 1 de `AGENTS.md` (un solo `d3d12.dll`, jamás encadenar proxies).

### 1.3 Intercepción de creación de PSO

Mecanismo común: **vtable patching**, no clases wrapper COM.

- **MeshEmu** (`proxy.cpp:122-152, 1662-1701`):
  - `SlotTab` admite hasta **8 vtables distintas** por slot, cada una con su original (`vt[8]/fn[8]`, indexado por `*(void***)self`), útil con debug layer o wrappers. `VirtualProtect` RWX por slot.
  - `HookDevice` hace `QueryInterface` a `ID3D12Device4` y parchea slots fijos: 10/11 (`CreateGraphics/ComputePipelineState`), 47 (`CreatePipelineState` de `ID3D12Device2`), 16 (`CreateRootSignature`), 41 (`CreateCommandSignature`), 44 (`CreatePipelineLibrary`), 9/51/12 (`CreateCommandAllocator/CommandList1/CommandList`), 13 (`CheckFeatureSupport`). Enum `DevSlot` en `:157-168`.
  - `Proxy_D3D12CreateDevice` (`:1703-1725`): si `D3D12CreateDevice(12_2)` falla reintenta `12_1` y marca `g_spoof122`.
  - **No usa `ID3D12Device10`**; siempre `ID3D12Device2::CreatePipelineState` slot 47 (`Hk_CreatePipelineState` `:892-973`).
  - Parseo del stream con `StreamView` (`:420-488`) usando tabla `tipo → {sizeof, alignof}` (`SubObjSize` `:420-452`, hasta `RASTERIZER2`); tipo desconocido ⇒ passthrough al original (`:896-899`).
  - Si hay subobjeto `MS`: extrae bytecodes `MS/PS/AS` (`:900-923`), identidad = **digest de 16 bytes en offset 4 del contenedor DXIL/DXBC** (`ShaderId` `:104-115`), vuelca a `dump\` y crea `.pair` para conversión en background (`DumpMeshPipeline` `:665-678`, `RequestConvert` `:643-663`).
  - Construye `baseStream` = subobjetos del app menos `MS/AS/PS/VS/CACHED_PSO/PRIMITIVE_TOPOLOGY` (`:935-950`) y devuelve al juego un **PSO "nulo"** con `kNullVs` sin PS (`:936-956`; `nullvs.hlsl:1-6` devuelve NaN en posición).
  - `BuildEmu` (`:681-753`) crea los PSO reales de emulación bajo demanda (compute + graphics) desde `cache\`; reintenta cada 3 s (`TryLateBuild` `:757-773`). Mapa `g_emuPso: unordered_map<ID3D12PipelineState*, EmuPso*>` (`:530-538`, `:962-968`).
  - `CreateRootSignature` (`:378-408`, `:271-376`): remapea visibilidad `MESH→VERTEX` y `AMPLIFICATION→HULL`, limpia `DENY_VERTEX/HULL`, anexa 4 root params en space 999 (`u0` UAV, `t0` SRV scratch, `t1` SRV args/dims, `b0` root constants `{ox,oy,oz}`) si caben en 64 DWORDs; genera además una **root signature variante de compute** (parámetros `MESH/ALL` → `ALL`; stage-only → placeholders en space 10000+i) preservando número/orden para reproducir root args gráficos por índice. `LOCAL_ROOT_SIGNATURE` no se reescribe.
  - `Hk_CheckFeatureSupport` (`:1638-1660`): reporta `MeshShaderTier = TIER_1` y feature level `12_2` si el real dice no soportado.
- **SCSKiller** (`proxy.cpp:3583-3604`, `:3527-3535`):
  - Vtable patch con **un solo original por método**; si otra vtable tiene original distinto, se salta el hook y lo loguea. `ID3D12DeviceFactory::CreateDevice` slot 9 e `ID3D12SDKConfiguration1::CreateDeviceFactory` slot 4 vía `D3D12GetInterface` (`:6507-6599`), con `loader_lock_held()`.
  - En `CreatePipelineState` no modifica el desc: serializa el stream canónico (tabla `tipo→{sizeof,align}`, `:770-831`) y registra clave/blob en `scskiller.db` (`:3472-3476`); `CachedPSO` se omite del registro. No tiene lógica de emulación de malla.

### 1.4 Intercepción de `DispatchMesh`

**SCSKiller: no intercepta `DispatchMesh` ni vtable de command list** (verificado en `refs/SCSKiller/proxy/*`).

**MeshEmu** (`Hk_ClDispatchMesh`, `proxy.cpp:1457-1522`):
- Firma: `static void STDMETHODCALLTYPE Hk_ClDispatchMesh(ID3D12GraphicsCommandList6* self, UINT x, UINT y, UINT z)`; slot `kClDispatchMesh = 79` (`:198`), instalado en `HookCommandList` (`:1596-1613`) para command lists creadas por los hooks de `CreateCommandList`/`CreateCommandList1` (excluye `COPY`).
- PSO activo: estado propio por command list en `ClState` (`:1070-1086`) dentro de `g_cl` (`unordered_map<void*, ClState*>`, `shared_mutex` + caché `thread_local`, `:1088-1110`). Guarda `pso`, `topo`, `hasIb/ib`, `gfx`/`cmp` (`BindState`), `scratchState`. Hooks: `Reset`/`ClearState` (`:1114-1122`), `SetPipelineState` (`:1124-1127`), `SetGraphics/ComputeRootSignature` (`:1129-1137`), 12 setters de root args (`:1140-1163`), `IASetPrimitiveTopology`/`IASetIndexBuffer` (`:1165-1175`).
- `EmuReady(self, s, e)` (`:1372-1380`) exige: emulación lista (`ready` o `TryLateBuild`), `EmuInit` hecho, y **`s->gfx.rs == e->rs`** (root signature activa exactamente la del PSO; no consulta `GetGraphicsRootSignature`). Si no está listo, **salta el draw** y contabiliza (`:1460-1465`).
- Contabilidad: `groups = (UINT64)x * y * z` (`:1466`); si 0 retorna. Si `groups > e->maxGroups` parte en chunks: slices Z completas, si no filas Y, si no runs X (`:1473-1482`). Por chunk sube `{n.x,n.y,n.z}` a un upload ring persistente 4096×16 B (`:1188, 1490-1495`).
- Secuencia por chunk (`:1497-1519`): transición scratch→UAV (`ToStates`, `:1329-1340`) → `SetPso(e->cs)` → `BindAsCompute(e->computeRs, s->gfx)` reproduciendo root args gráficos por índice (`:1343-1360`) → root UAV `u0`=scratch, root SRV `t1`=dims, root constants `b0`=offset chunk → `Dispatch(n.x,n.y,n.z)` (numthreads = los del MS original) → scratch→`kScratchRead` (`INDEX_BUFFER|NON_PIXEL_SHADER_RESOURCE|INDIRECT_ARGUMENT|COPY_SOURCE`, `:1324-1326`) → `SetPso(e->gfx)`, topología `TRIANGLELIST`, `IASetIndexBuffer(scratchVA, idxRegion, R32_UINT)` → root SRV `emuSrv=t0`=scratch, `emuArgs=t1`=dims, `emuOff=b0`=offset → `DrawIndexedInstanced(n.x*n.y*n.z*maxPrims*3, 1, 0, 0, 0)` (`:1517-1518`) → `RestoreAfterEmu` (`:1362-1368`).
- Sincronización: solo transiciones de estado y UAV barriers sobre scratch vía vtable real `ResourceBarrier` (slot 26) (`:1302-1320`); estado rastreado en `ClState::scratchState` (`:1076-1085`). Sin fences ni esperas CPU; compute y draw en el mismo command list.
- No rastrea render targets/viewport/scissor (`ClState` no los incluye).

### 1.5 Intercepción de `ExecuteIndirect`

**SCSKiller: no intercepta `ExecuteIndirect`.**

**MeshEmu**:
- `Hk_CreateCommandSignature` (`:1013-1045`, slot 41): escanea `pArgumentDescs` buscando `D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH` (`:1018-1019`). Si el runtime rechaza la firma, crea una **stand-in** con el argumento cambiado a `DISPATCH` (mismo layout/stride; solo clave, nunca se ejecuta) (`:1020-1031`). Registra `g_meshSigs: unordered_map<ID3D12CommandSignature*, UINT>` con `shared_mutex`: valor = `ByteStride` si `NumArgumentDescs == 1`, o `0` si no es emulable (`:1037-1039`).
- `Hk_ClExecuteIndirect` (`:1563-1594`, slot 59): si la firma no está en `g_meshSigs` → original (`:1576-1579`). Rechaza/loguea si `count != nullptr`, `stride == 0`, `maxCount > 64` o `!EmuReady` (`:1582-1593`).
- **No lee ni reescribe el argument buffer en CPU** (`EmulateIndirect`, `:1531-1561`): por cada comando `k`:
  1. `emuArgs` (root SRV `t1`) = VA del registro del juego + `k*stride`; `ExecuteIndirect` original con la firma `{DISPATCH}` (stride 12) sobre los args del propio juego (`:1545`) para que `{x,y,z}` del juego gobiernen el dispatch del CS. El CS escribe `D3D12_DRAW_INDEXED_ARGUMENTS` en `scratch[kDrawArgs]` (`kDrawArgs = 256 MB`, `:1187`).
  2. Dibujo con `ExecuteIndirect` original con `drawIndexedSig` sobre `scratch + kDrawArgs`, usando **los args del juego como count buffer** (`ei(self, g_emu.drawIndexedSig, 1, g_emu.scratch, kDrawArgs, args, off)`, `:1557`): el primer DWORD (`ThreadGroupCountX`) actúa como `IndexCountPerInstance` para `DRAW_INDEXED`; `x == 0` ⇒ 0 draws, `x >= 1` ⇒ 1 draw (`:1524-1529`).
- Limitaciones: no soporta count buffer; no chunk-ea (grupos > `maxGroups` escriben a zona "trash" y se pierden) (`:1528-1529`, `DESIGN.md:127-129`).
- `EmuInit` perezoso (`:1241-1296`): buffers `scratch` 256 MiB DEFAULT con UAV + 1 MiB trash (`:1185-1186, 1230-1239`), `upload` 4096×16 B (`:1188`), `stats` readback, `dispatchSig`/`drawIndexedSig` (`:1281-1292`).

### 1.6 Patrones reutilizables y riesgos del proxy

Patrones a copiar:
1. **Thunks MASM + tabla `p_tbl` + fallback `not_here` (`E_NOTIMPL`)** — `MeshEmu/exports.asm` + `SCSKiller/stubs.asm` + `SCSKiller/proxy.cpp:7198-7202`.
2. **Carga real desde System32 + check `real != self` + `pin_self` + check `D3D12SDKPath`** — `SCSKiller/proxy.cpp:7163-7173`, `preload.cpp:37-38`.
3. **`SlotTab` multi-vtable (hasta 8) con `VirtualProtect`** — `MeshEmu/proxy.cpp:122-152`; índices de slot validados en compilación (`SCSKiller/vtslots.cpp:11-19`, `MeshEmu/vtidx.c:8-23`).
4. **Parseo/construcción de `D3D12_PIPELINE_STATE_STREAM_DESC` con tabla `tipo→{sizeof,align}`** — `SCSKiller/proxy.cpp:770-831`, `MeshEmu/proxy.cpp:414-501`.
5. **Registro GPU-side por firma + expansión a CS+Draw sin lectura CPU** — `MeshEmu/proxy.cpp:1013-1045, 1531-1561`, `BindAsCompute`/`RestoreAfterEmu` (`:1343-1368`).
6. **Estado por command list O(1) por puntero + `shared_mutex` + `thread_local`** — `MeshEmu/proxy.cpp:1088-1110`.
7. **Logging con throttle atómico** (`LOG_N`, `MeshEmu/proxy.cpp:55-78`) sustituyendo `fflush` por línea por cola/flusher asíncrono (`SCSKiller` tiene hilo flusher cada 100 ms, `:1464-1471`).

Riesgos/errores a evitar:
- `LoadLibraryW`/`GetProcAddress` bajo loader lock en `DllMain` (ambas referencias) y ausencia de check `real == self` en MeshEmu.
- Export table incompleto: MeshEmu solo `@99-117`; un juego que importe ordinal legado 1–51 falla. Verificar `D3D12DeviceRemovedExtendedData` (función en SCSKiller vs `DATA` en MeshEmu).
- No interceptar `D3D12GetInterface`/`ID3D12DeviceFactory::CreateDevice` (MeshEmu): un juego que cree el dispositivo por factory evita los hooks.
- `patch()` con un solo original por método (SCSKiller) pierde hooks con dos vtables (debug layer / wrappers).
- Falta de reentrancia `thread_local` en `Hk_CreatePipelineState` (MeshEmu): un create reentrante del runtime puede registrarse dos veces.
- `Hk_CreateCommandSignature` con `NumArgumentDescs != 1` deja stride 0 y omite indirect (`:1037-1039`).
- `EmulateIndirect` depende del truco "primer DWORD como count" y no soporta count buffer.
- Identidad por digest de 16 bytes asume contenedor `DXBC` con digest en offset 4 (`:105-115`): blobs no estándar colisionan (`"none"`). En `mesh-hybrid` usar hash completo con verificación de longitud.
- `fflush` por línea en hook de render.
- No rastrear render targets/viewport/scissor si el fallback los necesita.
- `Hk_CheckFeatureSupport` spoofea `MeshShaderTier`/`12_2`; `mesh-hybrid` no debería spoofear si el objetivo es interceptar y caer a Compute+Vertex.

---

## 2. Conversor DXIL de MeshEmu

> El conversor **no vive en `proxy/proxy.cpp`**. Implementación de referencia: `refs/MeshEmu/converter/convert.py`; port Rust byte-idéntico: `refs/MeshEmu/conv/src/{ir.rs,dxc.rs,main.rs}` (`conv/src/ir.rs:1-3`, `CHANGELOG.md:17-21`). `proxy.cpp` solo invoca el conversor como proceso externo y traduce draw commands.

### 2.1 Pipeline

- **DXC 1.8.2502** (`get-dxc.ps1:5-7`) a `third_party\dxc`. **Sin SPIRV-Cross ni `-spirv`**.
- Desensamblado: `dxc.exe -dumpbin <dxil> -Fc <out.ll>` (`convert.py:59-63`).
- Ensamblado/validación: `dxasm.exe` propio (`converter/dxasm.cpp:1-75`) con `IDxcAssembler::AssembleToContainer` (`:41-60`) + `IDxcValidator::Validate(..., DxcValidatorFlags_InPlaceEdit)` con `dxil.dll` (firma in-place) (`:36-37, 63-69`). El port Rust usa `IDxcLibrary/Compiler/Assembler/Validator` por COM (`conv/src/dxc.rs:1-5, 91-123, 164-217`).
- VS passthrough HLSL del fallback: `dxc -T vs_6_6 -E main -O3` (`convert.py:1060-1063`).
- VS nulo del proxy: `nullvs.hlsl` → DXIL → `bin2h.py` → `kNullVs` (`proxy/build.cmd:6-7`, `proxy.cpp:16, 953`).
- Identidad de shader: digest 16 B en offset 4 del contenedor (`proxy.cpp:104-115`).
- Orden de `convert_pair` (`convert.py:1023-1071`): desensambla PS (inputs) → desensambla MS y aplica **siempre** `lower_native16` → evalúa `vs_mode_blocker` (`:677-704`) → si VS mode viable: `convert_ms_to_vs` + ensamblar + `check_linkage` VS/PS (`:926-943`) (fallo degrada a fallback, no aborta) → `convert_ms(..., index_only=vs_mode)` + `meta` → si no VS mode: `gen_vs` + compilar + `check_linkage` → escribe `.meta10` y **al final** renombra `.vs10.dxil` (su existencia marca el par como convertido).

### 2.2 Búfer compacto de índices

Dos esquemas con los mismos nombres de archivo:
- **VS mode (ruta rápida, ABI v7/v10)**: MS original ejecutado como VS + compute "index-only" que escribe solo índices y args de draw (`DESIGN.md:171-189`; `index_only=True` deja `layout={}` y `vertex_bytes=0`, `convert.py:338`; `storeVertexOutput` solo se emite si `sig_id in layout`, `:625-631`).
- **Fallback v5**: CS ejecuta el mesh shader completo y escribe índices + vértices empaquetados en scratch; VS passthrough generado lee `StructuredBuffer` (`DESIGN.md:343-353`, `convert.py:850-923`).

Layout de scratch (ABI v10, `convert.py:18-22, 36-38`, `proxy.cpp:1185-1186`):
- `SCRATCH_CAP = 256 << 20` (256 MiB).
- `[0, idxRegion)`: `uint3 indices[maxGroups][maxPrims]` — 3×uint32 (12 B)/primitiva; índice global = `G * maxVerts + local`; slots no usados = triángulo degenerado.
- `[idxRegion, ...)`: vértices empaquetados (`vertexBytes` cada uno) solo en fallback; `vertexBytes=0` en VS mode.
- `[256 MiB, +20)`: argumentos `DrawIndexed` (`DRAW_ARGS`), escritos por group 0 thread 0 (`:586-600`).
- `[256 MiB + 256, +1 MiB)`: zona trash para grupos ≥ `maxGroups` (`TRASH`; `proxy.cpp:1186`).

Cálculo (`convert.py:362-369`):
```
idx_bytes = max_prims * 12
vtx_bytes = max_verts * vertex_bytes
max_groups = SCRATCH_CAP // (idx_bytes + vtx_bytes)
idx_region = (max_groups * idx_bytes + 255) & ~255
while idx_region + max_groups * vtx_bytes > SCRATCH_CAP: max_groups -= 1
```

Algoritmo real:
- **No hay prefix sum, ni atomic append, ni compactación real**. Cada grupo escribe en su bloque fijo `maxPrims*12` B; las primitivas no emitidas se rellenan con triángulos degenerados `(gv, gv, gv)` (`gv = G * max_verts`) (`degenerate_fill`, `convert.py:461-487`). El VS consume `IndexCountPerInstance = groups * maxPrims * 3` y cada slot no usado tiene área cero.
- Direccionamiento del CS (prólogo inyectado, `:545-574`): lee `{dimx,dimy,dimz}` del root SRV `t1 space999`; `G = (gz*dimy + gy)*dimx + gx` con `SV_GroupID` crudo; `ib0 = G*idx_bytes` o `TRASH` si `G >= maxGroups`; `gv = G * max_verts`; offset de chunk `{ox,oy,oz}` se suma solo a las lecturas de `groupId`/`threadId` del código del juego (`:575-578, 617-624`).
- `EmitIndices` (`dx.op.emitIndices` id 169): escribe `(v0+gv, v1+gv, v2+gv)` con `rawBufferStore.i32(..., i8 7, ...)` (siempre **uint32**) (`:640-653`). Index buffer view `DXGI_FORMAT_R32_UINT` (`proxy.cpp:1510, 1552`). **No existe `R16_UINT`/uint16 en el índice**.
- Relleno degenerado: dos variantes (`:461-487`): **tail fill** si `SetMeshOutputCounts` post-domina todos los returns (`call_post_dominates`, `:284-318, 409-412`), reescribe la llamada para rellenar `[numPrims, maxPrims)` y elimina la llamada; **pre-fill** en prólogo con `GroupBarrier` (`dx.op.barrier(80,3)`) si no (`:579-583`).
- Args `DrawIndexed` (`:586-600`): `IndexCountPerInstance = min(dimx*dimy*dimz, maxGroups) * maxPrims * 3`, `InstanceCount=1`, `StartIndex/BaseVertex=0` en `DRAW_ARGS+16`. En `DispatchMesh` directo el proxy ignora esos args y calcula `draw = n.x*n.y*n.z * maxPrims * 3` (`proxy.cpp:1517`); en `ExecuteIndirect` sí se usan (`proxy.cpp:1557`).

Consumo en el VS:
- **VS mode**: no hay vertex buffer. `SV_VertexID` = valor de índice; `%emu.vid = loadInput.i32(4, ...)`, `G = vid / maxVerts`, `t = vid % maxVerts` (`:786-788`); lee `{dimx,dimy}` de `t1 space999`, descompone `G`, suma `{ox,oy,oz}`, reconstruye `gx,gy,gz` y `dx = gx*nthreads + t` (`:789-808`); `threadIdInGroup→t`, `groupId→(gx,gy,gz)`, `threadId→(dx,gy,gz)` (`:816-823`); `storeVertexOutput→storeOutput` sobre la firma de salida del MS (`:826-831`); elimina `setMeshOutputCounts`/`emitIndices`.
- **Fallback**: `gen_vs` genera HLSL con `StructuredBuffer<uintN> Emu : register(t0, space999)` y `uint vb = idx_region/unit + vid*stride/unit`, leyendo unidades alineadas de 16/8/4 B y reconstruyendo campos con `asfloat/asint` (`:850-923`). Layout alineado en `plan_layout` (`:251-273`): primero elementos de 16 B, luego 12 B emparejados con 4 B (o padding), luego 8 B y 4 B; stride múltiplo de 8 (o 16 si cuesta ≤4 B). Tiendas consecutivas se fusionan en `rawBufferStore` vectorial (`:493-537`).

### 2.3 Saneamiento de NaN/Inf

**No existe en MeshEmu.** Búsqueda exhaustiva de `isnan`, `isinf`, `NaN`, `sanitiz` en todo `refs/MeshEmu`: solo aparece:
- `proxy/nullvs.hlsl:1-6`: VS nulo que devuelve `asfloat(0x7fc00000u).xxxx` (NaN) para que no se rasterice nada — no es saneamiento.
- `docs/DESIGN.md:253`: descripción de un experimento v8 revertido.

No hay comprobaciones en CPU al empaquetar, ni `isnan` en HLSL, ni chequeos en compute. `SV_POSITION`, `SV_CLIPDISTANCE`, `SV_CULLDISTANCE` se copian tal cual (`convert.py:234, 826-831`). Los triángulos degenerados `(gv,gv,gv)` garantizan área cero pero no neutralizan NaN/Inf en primitivas emitidas. En VS mode los vértices nunca pasan por scratch ni CPU (`DESIGN.md:187`).

**Implicación para `mesh-hybrid`**: la salvaguarda propia (NaN/Inf → triángulo degenerado `(0,0,0)`) debe insertarse en la reescritura DXIL/HLSL (p.ej. en `EmitIndices` y/o en la salida de posición del VS), no "al empaquetar". Decidir si el reemplazo se aplica a la posición o a los tres vértices del triángulo.

### 2.4 `lower16`

**`lower16` no tiene relación con índices ni con `SV_VertexID`.** Significa bajar operaciones nativas de **16 bits** (`half`/`min16float`/FP16) a 32 bits para GPUs sin `Native16BitShaderOps` (`README.md:120-124`, `DESIGN.md:139-159`, `CHANGELOG.md:37-45`). El índice es siempre `R32_UINT`.

- Detección en proxy: flags de `ShaderFeatureFlags` en la parte `SFI0` (`proxy.cpp:781-791`); `kNeedsNative16 = 0x40000` = `D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS` (`:602`); `Needs16()` (`:606-608`). Capacidad: `D3D12_FEATURE_DATA_D3D12_OPTIONS4.Native16BitShaderOpsSupported` → `g_native16` (`:1688-1692`).
- Activación:
  - **Mesh shaders: siempre** se aplica `lower_native16` al desensamblar, sin mirar la GPU (`convert.py:1029`, `conv/src/main.rs:85, 187`, `DESIGN.md:152`).
  - PS del par mesh: si `g_native16 == 0` y `Needs16(ps)`, se baja por adelantado y se sustituye `psBytes` (`proxy.cpp:930-933`).
  - Pipelines propios del juego: si falla la creación, reintenta bajando cualquier shader con `Needs16` (`proxy.cpp:842-914`).
  - Precache: `--lower16` cuando `g_native16 == 0` (`proxy.cpp:636-638`, `conv/src/main.rs:286-289, 329-336`).
  - On-demand: `Lower16()` cachea en `precache\lower16\` y `cache\lower16\` (`proxy.cpp:610-626`).
- Qué hace `lower_native16` (`convert.py:956-1015`, `conv/src/ir.rs:1167+`):
  - Si no hay `half`/`i16`, devuelve el texto sin cambios.
  - `fpext half %x to float` → `fmul float %x, 1.0`.
  - Loads tipados `.f16` (`bufferLoad`, `textureLoad`, `sample*`, `textureGather*`, `:952-953`) → `.f32`; `ResRet.f16 → ResRet.f32`.
  - `annotateHandle` `ResourceProperties` con elemento F16 (8) → F32 (9); cuerpos de recurso `half → float`.
  - Metadatos `!{i32 0, i32 8} → !{i32 0, i32 9}`.
  - Limpia shader flag `0x20` (native low precision).
  - Declara variantes `.f32` necesarias y **lanza `ConvertError`** si queda cualquier otro uso de `half`/`i16` (`:1011-1014`; `DESIGN.md:151`).

### 2.5 Despacho y sincronización

- `DispatchMesh` directo: ver §1.4. El compute usa los `numthreads` del MS original copiados al metadata del CS (`convert.py:355-361`); se despacha `Dispatch(n.x,n.y,n.z)` por chunk; luego `DrawIndexedInstanced` contra el índice en scratch con `IASetIndexBuffer(scratchVA, idxRegion, R32_UINT)`.
- `ExecuteIndirect(DISPATCH_MESH)`: ver §1.5.
- Sincronización: transiciones scratch→UAV, UAV barrier al reentrar, scratch→`kScratchRead`, todo con `ResourceBarrier` real; sin fences ni esperas CPU.

### 2.6 Casos no soportados / fallback

Rechazos de conversión (`ConvertError`):
- No es mesh shader o SM < 6.6 (`convert.py:326-329`).
- Ops `getMeshPayload` o `storePrimitiveOutput` (`:330-332`).
- Sin output vertices / sin mesh state / topología ≠ triángulo (`:336-337, 353-359`).
- Op mesh no reconocida (`:654-655`).
- Tipo de `storeVertexOutput` no soportado (solo `f32/i32/f16/i16`) (`:515-529`).
- Elemento de firma array en `gen_vs` (`:882-883`); componente desconocido (`:843-847`).
- `lower_native16`: cualquier uso 16-bit distinto de loads tipados (`:1011-1014`).
- Linkage VS/PS no coincide (`:1041-1044, 1064-1068`).
- Amplification shaders: el par `<ms>_<ps>_<as>.pair` se salta con `skip ...: amplification shader` (`:1104-1109`, `conv/src/main.rs:147-151`); `BuildEmu` rechaza `e->amplification` (`proxy.cpp:684, 922`).

Bloqueadores de VS mode → fallback v5 (`vs_mode_blocker`, `convert.py:677-704`):
- `numthreads != (N,1,1)`; per-primitive outputs; groupshared `addrspace(3)`; barrier/wave/quad ops; escrituras UAV (`bufferStore/rawBufferStore/textureStore*/atomic*/bufferUpdateCounter`); `getMeshPayload`; `storeVertexOutput` no indexado por thread id. `MESHEMU_NO_VS_MODE=1` fuerza fallback (`:1034`, `DESIGN.md:184`). En el juego, 2 639 de 3 344 mesh shaders precachean en VS mode (`CHANGELOG.md:22-27`).

Ante fallo/feature no soportada:
- El app **nunca ve el PSO mesh real**: siempre recibe el **pipeline nulo** con `kNullVs` sin PS (`proxy.cpp:936-956`). Si `BuildEmu` falla, el pipeline sigue nulo y `EmuReady` devuelve false → `DispatchMesh`/`ExecuteIndirect` se saltan (no se dibuja, no hay fallback al pipeline original) (`:1460-1465, 1591-1593`).
- Causas de fallo de `BuildEmu`: `"amplification shader"` (`:684`), `"not converted"` (`:687-693`), `"root signature has no emulation params"` (`:704`), `"bad meta"` (`:707-708`), `"compute PSO failed"` (`:716-722`), `"graphics PSO failed"` (`:730-738`). Si un PSO precacheado falla, se marca `noPrecache`, escribe `.pair` y pide conversión por par (`:697-702`).
- Diagnóstico de fallos de driver: `ReportFailedShader`/`ReportFailedStream` registran HRESULT y flags `SFI0` en `dump\failed\<id>.<stage>.dxil` (`proxy.cpp:793-812`). **MeshEmu usa `dump\failed\`; `mesh-hybrid` exige `logs\failed\` con HRESULT + hash + `MeshGroupID`.**

### 2.7 Limitaciones y riesgos para `mesh-hybrid`

1. **Deformación/skinning/morph**: VS mode asume que el hilo `t` escribe solo el vértice `t` y sin comunicación entre hilos (`convert.py:677-704`); morph/skinning que cambie orden/número por hilo cae al fallback v5. Si el skinning es caro por vértice repetido, VS mode puede salir más caro que fallback: permitir forzar fallback por `MeshGroupID`.
2. **`SV_PrimitiveID` en PS** no está manejado (`DESIGN.md:391`, `convert.py:44-45, 239-240, 935-936`): rechazar/forzar fallback si el PS lo consume.
3. **Layout Hash / clave de caché**: MeshEmu no tiene Layout Hash; usa digest 16 B de MS/PS (`proxy.cpp:104-115`) + sufijo ABI (`.cs10/.vs10/.meta10`) + `lower16` en el stamp de precache (`conv/src/main.rs:246-254`). El layout de vértice depende de los inputs del PS (`plan_layout`, `convert.py:237-273`). Para `mesh-hybrid`, el Layout Hash debe cubrir como mínimo: digest MS + digest PS + digest AS + firma de salida/entrada + root signature + `convert_abi` + flag `lower16`.
4. **PSO cache / pipeline library**: MeshEmu neutraliza caches del app: `LoadPipeline` → `E_INVALIDARG` si hay MS (`:979-984`), `StorePipeline` ignora emulados (`:986-989`), `CACHED_PSO` se quita del stream (`:943`), hook de `CreatePipelineLibrary` (`:201, 991-1003`). Riesgo si no se hace: servir PSO emulado con versión vieja del conversor.
5. **Root signature**: si no cabe en 64 DWORDs tras añadir params (`:328-371`), `BuildEmu` falla (`"root signature has no emulation params"`) → geometría invisible. `LOCAL_ROOT_SIGNATURE` no se soporta (`:282-285`). `EmuReady` exige RS activa == RS del PSO (`:1375-1378`).
6. **VRAM**: 256 MiB fijos por proceso (`proxy.cpp:1185`, `convert.py:36`), compartidos. `ExecuteIndirect` con más grupos que `maxGroups` **pierde geometría** (`proxy.cpp:1528-1529`); `DispatchMesh` directo se chunk-ea.
7. **NaN/Inf**: sin saneamiento (ver §2.3).
8. **Precisión/`lower16`**: solo loads tipados f16 (`convert.py:952-953, 1011-1014`); cualquier otra op 16-bit aborta conversión.
9. **Shapes de test de MeshEmu**: `tests/ms_simple.hlsl` (fallback v5) y `tests/ms_game.hlsl` (VS mode), harness `tests/harness.cpp` con modos `direct|indirect|indirect3|multi|batch`, `HARNESS_WIDE=1`, `HARNESS_MS_GAME=1`, comparación contra WARP (`tests/compare.py`). El objetivo obligatorio `refs/D3D12MeshShaders` no está en MeshEmu; usar el harness como modelo.

---

## 3. `refs/D3D12MeshShaders` (objetivo de validación)

### 3.1 Proyecto, samples y build

- Solución MSBuild `D3D12MeshShaders.slnx:1-14`; proyectos: `MeshletRender`, `MeshletCull`, `MeshletInstancing`, `DynamicLOD`, `MeshletGenerator` (lib estática), `WavefrontConverter` (CLI offline) (`:6-13`).
- **Sample más representativo para validación base: `MeshletRender`** con `..\Assets\Dragon_LOD0.bin` (`MeshletRender/D3D12MeshletRender.cpp:15`): MS+PS sin AS, sin instancing, sin LOD; root signature extraída del bytecode del MS (`:247-248`); debug assert de layout de vértice de 2 elementos (`:282-296`); bindings root SRV (`:412-424`); `DispatchMesh(subset.Count, 1, 1)` (`:420-424`). Para AS/culling usar `MeshletCull` (`Dragon_LOD0.bin` + `Camera.bin`); para LODs discretos `DynamicLOD`.
- Sin CMake: compilar con Visual Studio/MSBuild (plataformas x64 y ARM64). NuGet `Microsoft.Direct3D.D3D12` 1.618.3 y `Microsoft.Direct3D.DXC` 1.8.2505.32 (`MeshletRender/packages.config:3-4`); `src/packages` no está en `refs/`. `vcpkg.json:6-10` con `directxtk12`, `directxtex`, `directxmesh`. **Regla 2 (`AGENTS.md`): `refs/` es solo lectura**. Para compilar/correr los samples, copiar la carpeta necesaria a `build/refs-samples/` (fuera de `refs/`) antes de restaurar NuGet/MSBuild; nunca crear `packages/`, `x64/`, `obj/` ni artefactos dentro de `refs/`.
- Shaders por `<CustomBuild>` con `dxc`: MS `-Tms_6_5`, PS `-Tps_6_3`, AS `-Tas_6_5`, todos con `-Zi -Qembed_debug` (`MeshletRender/D3D12MeshletRender.vcxproj:198-218`; `MeshletCull/D3D12MeshletCull.vcxproj:254-257`).
- Runtime: Agility SDK 618 (`D3D12SDKVersion = 618`, `D3D12SDKPath = ".\D3D12\"`, `D3D12MeshletRender.cpp:20-21`); requiere SM 6.5 y `D3D12_MESH_SHADER_TIER` (`:92-106`). Assets/`.cso` relativos al exe (`DXSampleHelper.h:47-66`).

### 3.2 Formato de meshlet

Structs idénticos en `MeshletRender/Model.h:17-68` (igual en `MeshletCull/Model.h` y `DynamicLOD/Model.h`):

```cpp
struct Attribute  { uint32_t Type; uint32_t Offset; };                         // 8 B
struct Subset     { uint32_t Offset; uint32_t Count; };                        // 8 B
struct MeshInfo   { uint32_t IndexSize, MeshletCount,
                    LastMeshletVertCount, LastMeshletPrimCount; };             // 16 B
struct Meshlet    { uint32_t VertCount, VertOffset, PrimCount, PrimOffset; };  // 16 B (offsets en elementos, no bytes)
struct PackedTriangle { uint32_t i0:10, i1:10, i2:10; };                       // 4 B (bits 30-31 sin usar)
struct CullData   { XMFLOAT4 BoundingSphere; uint8_t NormalCone[4]; float ApexOffset; }; // 24 B
```

- `Attribute::EType`: Position, Normal, TexCoord, Tangent, Bitangent, Count (`Model.h:17-27`).
- `VertOffset`/`PrimOffset` en unidades de elementos (`D3D12MeshletGenerator.cpp:162-186`). `PackedTriangle` guarda índices locales a la meshlet (`Generation.cpp:161-177`).
- `CullData`: `BoundingSphere.xyz` centro, `.w` radio; `NormalCone.xyz` eje SNORM 8-bit, `.w` = `sin(angle)` UNORM 8-bit (`D3D12MeshletGenerator.cpp:322-337`); cono degenerado sentinel `[127,127,127,255]` si `minDot < 0.1` (`:275-282`; shader detecta `(NormalCone >> 24) == 0xff`, `MeshletCull/MeshletUtils.hlsli:36-39`). `ApexOffset` = distancia centro→apex (`:285-320`).
- **Sin meshlets anidados, sin jerarquía/DAG, sin LODs dentro del `.bin`** (cada LOD es un archivo `Dragon_LOD0..5.bin` independiente, `DynamicLOD/D3D12DynamicLOD.cpp:54-62`). `MeshletSubsets` = subconjuntos por subset de índices/material, no LODs (`D3D12MeshletGenerator.cpp:148-160`).
- Nota sobre pipelines mesh: `D3D12MeshletRender.cpp:250-268` **no fija `D3D12_INPUT_LAYOUT_DESC`** en el PSO (queda vacío; el MS lee el vértice vía `StructuredBuffer<Vertex>` y el layout solo se aserta en debug `:284-296`). Por tanto el layout de vértice del sample no sale del subobjeto `INPUT_LAYOUT`, sino del análisis del MS/asset (`Attribute` + accesores del `.bin`).
- **No existe `MeshGroupID`** en el sample; equivalente lógico `(meshIndex, indexSubsetIndex, meshletSubset.Offset/Count)` y `(IndexSize, MeshletOffset)` por root constants (`MeshletRender/MeshletMS.hlsl:27-31`).

### 3.3 Búferes y empaquetado GPU

`Model::UploadGpuResources` (`MeshletRender/Model.cpp:336-350`) crea recursos separados:
- `IndexResource` (IB legado), `MeshletResource` (stride 16), `CullDataResource` (stride 24), `UniqueVertexIndexResource` (redondeado a múltiplo de 4 B, `:340`), `PrimitiveIndexResource` (stride 4), `MeshInfoResource` (16 B), uno o varios `VertexResources` + `VBViews` (`:357-368`); `IBView.Format = R32_UINT` si `IndexSize==4`, `R16_UINT` si 2 (`:353-355`).
- Shaders (`MeshletRender/MeshletMS.hlsl:58-61`): `Vertices` `StructuredBuffer<Vertex> t0`, `Meshlets` `StructuredBuffer<Meshlet> t1`, `UniqueVertexIndices` `ByteAddressBuffer t2` (índice 16 o 32 bits según `MeshInfo.IndexBytes == 4`, lee uint32 alineado y extrae mitad baja/alta para 16 bits, `:78-98`), `PrimitiveIndices` `StructuredBuffer<uint> t3` (3 índices locales de 10 bits, `:67-76`), `CullData` `StructuredBuffer<CullData> t4` (solo `MeshletCull`).
- `MeshInfo`: root constants `b1` `{IndexBytes, MeshletOffset}` en `MeshletRender` (`MeshletMS.hlsl:27-31, 55-56`, binding `D3D12MeshletRender.cpp:414, 422`); CBV `b1` en `MeshletCull` (`D3D12MeshletCull.cpp:697`); arrays de `MeshInfo`/SRVs por descriptor table en `DynamicLOD` (`DynamicLOD/Common.hlsli:12-17, 69-74`).
- Límites de shader: `out vertices ... verts[64]`, `out indices uint3 tris[126]` (`MeshletRender/MeshletMS.hlsl:120-121`; `DynamicLOD/Shared.h:16-18`; `MeshletInstancing/Shared.h:13-14`). Generador default 64/126; CLI acepta hasta 256 (`WavefrontConverter/Main.cpp:79-111`) pero los shaders del sample solo 64/126. 10 bits por índice local (`Model.h:56-61`).
- Formato de índice: `(indexCount > 65536 || Force32BitIndices) ? 4 : 2` (`WavefrontConverter/MeshProcessor.cpp:170-172`) — nota: usa `IndexCount`, no vértices.

### 3.4 Formato en disco `.bin` (MSHL v0) y generación offline

Cabecera/estructuras LE sin padding (`WavefrontConverter/Export.cpp:30-95, 298-325`; lector `MeshletRender/Model.cpp:42-158`):

```cpp
struct FileHeader  { uint32_t Prolog; /* 'MSHL' */ uint32_t Version; /* 0 */
                     uint32_t MeshCount, AccessorCount, BufferViewCount, BufferSize; }; // 24 B
struct MeshHeader  { uint32_t Indices, IndexSubsets, Attributes[5],
                     Meshlets, MeshletSubsets, UniqueVertexIndices,
                     PrimitiveIndices, CullData; };                                  // 48 B
struct BufferView  { uint32_t Offset, Size; };                                       // 8 B
struct Accessor    { uint32_t BufferView, Offset, Size, Stride, Count; };            // 20 B
```
- Metadatos: `24 + 48*MeshCount + 20*AccessorCount + 8*BufferViewCount` (con M=1, A=9, B=8 → 316 B). Secciones de datos alineadas a 4096 B con relleno de ceros (`Export.cpp:19, 77-95`); orden por mesh: índices, indexSubsets, buffers de vértices, meshlets, meshletSubsets, uniqueVertexIndices, primitiveIndices, cullData (`:107-278`).
- Herramienta: `WavefrontConverter` CLI (`Main.cpp:20-54`) + `MeshletGenerator` (`ComputeMeshlets`/`ComputeCullData`, `D3D12MeshletGenerator.h:56-111`). Flujo: import `.obj` → `Clean`/`AttributeSort`/`ReorderIB`/`OptimizeFacesLRU`/`OptimizeVertices`/`FinalizeIB`/`FinalizeVB` (`MeshProcessor.cpp:212-252`) → subsets por material (`:254-262`) → `ComputeMeshlets(maxVerts, maxPrims, ...)` (`:284-294`) → `ComputeCullData` con `CNORM_DEFAULT` (`:296-305`). Algoritmo greedy influido por meshoptimizer (`D3D12MeshletGenerator.cpp:205-206`; `Generation.cpp:196-387`); pesos fijos `reuseWeight=0.334, locWeight=0.333, oriWeight=0.333` (`Generation.cpp:100-102`), no hay flag CLI de peso de cono. Salida: `.bin` junto al `.obj` (`Main.cpp:289-297`).
- Parámetros CLI: `-v` max vértices (default 64, clamp 256), `-p` max prims (default 126, clamp 256), `-a` layout (`p n u t b`, `:` separa streams; default `pnutb`), `-s` escala, `-i` índices 32-bit, `-f` invertir winding, `-l` verbosidad (`Main.cpp:35-48, 71-213`; defaults `MeshProcessor.h:79-91`).
- Assert de `MeshletRender`: solo 2 atributos `POSITION` y `NORMAL` R32G32B32_FLOAT (`D3D12MeshletRender.cpp:282-296`). Input layout canónico `Model.cpp:24-31`: POSITION offset 0, NORMAL 12, TEXCOORD 24, TANGENT 32, BITANGENT 44 (append-aligned). Todos los assets: solo Position+Normal, stride **24**, un buffer interleaved.

### 3.5 Shaders y flujo

- **MeshletRender** (ruta estática simple): `[NumThreads(128,1,1)]`, `[OutputTopology("triangle")]`, `verts[64]`, `tris[126]` (`MeshletMS.hlsl:114-122`). Por threadgroup (`gid` = meshlet): `Meshlet m = Meshlets[MeshInfo.MeshletOffset + gid]` → `SetMeshOutputCounts(m.VertCount, m.PrimCount)` → hilos `< PrimCount` desempaquetan 10/10/10 en `tris[gtid]` → hilos `< VertCount` cargan índice global vía `UniqueVertexIndices` y `Vertices[vertexIndex]`, transforman por matrices y escriben `verts[gtid]`. **Sin `SV_CullPrimitive`** (culling solo por meshlet en AS en otros samples). PS Blinn-Phong (`MeshletPS.hlsl:30-66`).
- **MeshletCull** (AS+MS): AS de 32 hilos (`AS_GROUP_SIZE = THREADS_PER_WAVE = 32`, `MeshletCull/Shared.h:12-13`), un meshlet por hilo (`MeshletAS.hlsl:61-70`), `IsVisible` por bounding sphere contra 6 planos + normal cone (`:16-56`), compactación con `WavePrefixCountBits`/`WaveActiveCountBits` en payload groupshared (`:72-81`), `DispatchMesh(visibleCount, 1, 1, s_Payload)`. MS lee `in payload Payload`, `meshletIndex = payload.MeshletIndices[gid]`, emite meshlet completa (`MeshletMS.hlsl:65-99`). CPU despacha `DispatchMesh(DivRoundUp(meshletCount, 32),1,1)` (`D3D12MeshletCull.cpp:704-707`).
- **DynamicLOD**: AS con culling + `ComputeLOD` + compactación por LOD y payload con listas por grupo (`MeshletAS.hlsl:27-124`); MS deduce LOD del payload y empaqueta instancias de la última meshlet (`MeshletMS.hlsl:73-150`).
- **MeshletInstancing**: MS sin AS; `meshletIndex = gid / InstanceCount`, empaqueta hasta `min(MAX_VERTS/m.VertCount, MAX_PRIMS/m.PrimCount)` (`MeshletInstancing/MeshletMS.hlsl:133-190`); CPU trocea `DispatchMesh` para no superar 65536 threadgroups (`D3D12MeshletInstancing.cpp:482-504`).
- Root signatures declaradas en HLSL: `MeshletRender`: `CBV(b0), RootConstants(b1,2), SRV(t0..t3)` (`MeshletMS.hlsl:12-17`); `MeshletCull`: `CBV(b0..b2), SRV(t0..t4)` (`MeshletCommon.hlsli:14-18`); `DynamicLOD`: `CBV(b0), RootConstants(b1,2), DescriptorTable(CBV b2 x8, SRV t0 x32), SRV(t32)` (`Common.hlsli:12-17`); `MeshletInstancing`: `CBV(b0), RootConstants(b1,2), RootConstants(b2,3), SRV(t0..t4)`.

### 3.6 Assets observados (fixtures) y estabilidad

| Asset | Bytes | IndexSize | Índices | Tris | Vértices | Meshlets | maxV/maxP | Subsets | Cull |
|---|---:|---:|---:|---:|---:|---:|---|---:|---:|
| `Dragon_LOD0.bin` | 6 349 116 | 4 | 605 916 | 201 972 | 101 166 | 2 263 | 64/114 | 1/1 | 2 263 |
| `Dragon_LOD1.bin` | 3 174 716 | 4 | 301 608 | 100 536 | 50 447 | 1 132 | 64/109 | 1/1 | 1 132 |
| `Dragon_LOD2.bin` | 1 593 660 | 4 | 150 438 | 50 146 | 25 252 | 569 | 64/112 | 1/1 | 569 |
| `Dragon_LOD3.bin` | 811 324 | 4 | 75 114 | 25 038 | 12 700 | 283 | 64/116 | 1/1 | 283 |
| `Dragon_LOD4.bin` | 323 900 | 2 | 37 530 | 12 510 | 6 436 | 142 | 64/104 | 1/1 | 142 |
| `Dragon_LOD5.bin` | 180 540 | 2 | 18 756 | 6 252 | 3 306 | 72 | 64/106 | 1/1 | 72 |
| `ToyRobot.bin` | 872 764 | 4 | 68 436 | 22 812 | 16 413 | 311 | 64/106 | 1/1 | 311 |
| `Camera.bin` | 86 332 | 2 | 3 090 | 1 030 | 1 961 | 32 | 64/45 | 2/2 | 32 |

- Todos: prolog `0x4D53484C` (`MSHL`), version 0, 9 accessors, 8 bufferViews, stride 24, CullData 24 B, Meshlet 16 B.
- **Dos copias de `Dragon_LOD0.bin` no son idénticas**: `Assets/` (2 263 meshlets, SHA-256 `fcef3d4b...`) vs `MeshletRender/` (2 262 meshlets, SHA-256 `1c2154be...`). Los samples cargan la copia de `Assets/` (`D3D12MeshletRender.cpp:15`). Fijar explícitamente la copia en tests.
- **No hay skinning/morph/animación** en ningún sample; solo transformaciones por matrices en MS (`MeshletMS.hlsl:100-110`). Cualquier layout distinto de Position+Normal (stride 24) o con atributos de deformación ⇒ `DYNAMIC_FALLBACK`.

Estable para claves (Layout Hash):
- Input layout (semántica, índice, `DXGI_FORMAT`, slot, offset, clasificación, strides) — en sample `[POSITION R32G32B32_FLOAT offset 0, NORMAL R32G32B32_FLOAT offset 12]`, stride 24 (`Model.cpp:24-40`).
- Formato/conteos de índice y vértices, `maxVerts/maxPrims` del shader (64/126), `MeshletSubsets`/`IndexSubsets` counts, `LastMeshletVertCount/PrimCount`.
- Root signature canónica y bytecode DXIL **normalizado sin debug** (el sample compila con `-Zi -Qembed_debug`; el hash crudo del `.cso` no es estable entre builds: rutas, MVID, versión DXC).
- Bounding box/sphere canónicos si el asset es fijo; contadores de asset y tamaños de UVI/prim.
- No estables: hashes crudos de `.cso`, `BufferView.Offset` absolutos, direcciones GPU, handles COM, valores de constantes por frame, orden de meshlets si se regenera el asset (`OptimizeFacesLRU`/greedy).

---

## 4. Propuesta inicial: contrato binario `mesh_registry.bin` (v1)

> Esta es una **propuesta de contrato** (Paso 0). La implementación sincronizada en `shared/mesh_registry.h` (C++20) y `tools/registry_schema.py` (Python) se hará en el Hito 2 respetando byte a byte lo aquí definido (o actualizando ambos y este documento si cambia).

### 4.1 Principios

- **Little-endian, structs empaquetados** (`#pragma pack(push, 1)` / `struct` con `=` en Python). Sin punteros ni offsets dependientes del compilador.
- **Magic + versión**: cabecera con `magic = 0x4745524D` (bytes `4D 52 45 47` = `"MREG"`), `version = 1`. Cualquier cambio de layout incrementa `version`.
- **Fail-safe geométrico**: todo lo desconocido o no verificado ⇒ fallback completo Compute+Vertex (regla 4 de `AGENTS.md`). Un fichero con magic/versión/CRC/estructura inválidos se rechaza entero y todo cae a fallback.
- **O(1) en C++**: tabla hash open-addressing en el propio fichero, indexada por `layout_hash` (y opcionalmente índice secundario por `mesh_group_id`). Sin asignaciones dinámicas para leer una entrada: `mmap`/lectura completa del fichero + `std::span`.
- **CRC-32** (IEEE) **obligatorio** (global sobre todo el fichero con el campo `crc32` a cero) y CRC por entrada (entera, con `entry_crc32` a cero) para aislar una entrada mala sin rechazar todo el fichero.
- **Sin strings obligatorios**: nombres opcionales en sección `blobs` (UTF-8, offsets relativos a `blobs_offset`).

### 4.2 Cabecera global (`MregHeader`, 56 bytes)

| Offset | Tipo | Campo | Descripción |
|---:|---|---|---|
| 0 | `uint32` | `magic` | `0x4745524D` (`"MREG"` LE) |
| 4 | `uint16` | `version` | `1` |
| 6 | `uint16` | `header_size` | `56` |
| 8 | `uint32` | `flags` | bit0=`INDEX_PRESENT` (debe ser 1 si `entry_count > 0` y 0 si `entry_count == 0`), bit1=`BLOBS_PRESENT`, bit2=`CRC32_VALID` (**obligatorio = 1 en v1**); bits 3–31 reservados (deben ser 0; si no, rechazar) |
| 12 | `uint32` | `entry_count` | número de entradas |
| 16 | `uint32` | `entry_size` | `184` (ver §4.3) |
| 20 | `uint32` | `entries_offset` | debe ser exactamente `56` |
| 24 | `uint32` | `index_offset` | debe ser exactamente `56 + entry_count*184` (ya múltiplo de 8) |
| 28 | `uint32` | `index_capacity` | `0` si `entry_count == 0`; si no, potencia de 2 `>= max(8, 2*entry_count)` |
| 32 | `uint32` | `blobs_offset` | offset absoluto a nombres/strings, alineado a 8; `0` si no hay blobs |
| 36 | `uint32` | `blobs_size` | tamaño en bytes de la sección blobs; `0` si no hay blobs |
| 40 | `uint32` | `total_size` | tamaño total del fichero; debe coincidir con el tamaño real y ser múltiplo de 8 |
| 44 | `uint32` | `crc32` | **CRC-32 IEEE obligatorio** sobre todo el fichero `[0, total_size)` con los 4 bytes de este campo (`[44,48)`) puestos a cero |
| 48 | `uint32[2]` | `reserved` | ceros; lector rechaza si non-zero |

Layout del fichero (sin padding: 56 y 184 son múltiplos de 8):
```
[0, 56)                      MregHeader
[56, 56 + entry_count*184)   MregEntry[entry_count]
[56 + entry_count*184, + index_capacity*4)  uint32 slots[index_capacity]   // 0xFFFFFFFF = vacío
[blobs_offset, + blobs_size) blobs (UTF-8, offsets relativos a blobs_offset)
[fin blobs, total_size)      padding final a ceros (0..7 B hasta múltiplo de 8)
```
`index_offset` es exactamente `56 + entry_count*184`; si `entry_count == 0`, `index_capacity = 0` y `index_offset = 56`. Si `BLOBS_PRESENT` está activo: `blobs_offset == index_offset + index_capacity*4` (sin huecos), `blobs_offset != 0`, `blobs_size > 0`, y `blobs_offset + blobs_size <= total_size`. Si no está activo: `blobs_offset == 0 && blobs_size == 0` y `total_size == index_offset + index_capacity*4` más padding final a ceros hasta múltiplo de 8.

### 4.3 Entrada (`MregEntry`, 184 bytes)

| Bloque | Offset | Tipo | Campo | Descripción |
|---|---:|---|---|---|
| Identidad | 0 | `uint64` | `mesh_group_id` | ID lógico asignado offline; `0` = no asignado (nunca entrada de ruta rápida) |
| | 8 | `uint64` | `layout_hash` | clave O(1): `SHA-256(bytes_canónicos §4.4)[:8]` LE (60 B canónicos: `"MHLY"`, versión, `convert_abi`, hashes DXIL/root sig, metadata MS y `policy`; ver §4.4) |
| | 16 | `uint64` | `dxil_ms_hash` | `SHA-256(bytecode MS normalizado sin debug)[:8]` |
| | 24 | `uint64` | `dxil_ps_hash` | idem PS; `0` si no hay PS |
| | 32 | `uint64` | `dxil_as_hash` | idem AS; `0` si no hay AS |
| | 40 | `uint64` | `root_sig_hash` | `SHA-256(root signature canónica serializada)[:8]` |
| | 48 | `uint64` | `asset_hash` | `SHA-256(asset/.bin de origen)[:8]`; `0` si no aplica |
| Geometría | 56 | `uint32` | `vertex_stride` | stride empaquetado del fallback (`vertex_bytes` del `.meta10`/`plan_layout`); `0` si el artefacto es VS mode (sin buffer de vértices). **Provisional en Hito 2:** sin artefactos/`meta.bin` todavía, el analizador offline emite `0` y conserva el stride de entrada del asset (24 en fixtures) solo en `mesh_report.json`; en Hito 3/4 `mesh_warmer` debe emitir aquí `meta.bin.vertex_bytes`. En runtime se compara con `meta.bin` (`entry.vertex_stride == meta.vertex_bytes`) y discrepancia ⇒ fallback. El stride de entrada del asset se verifica offline contra los accesores del `.bin` (`asset_hash` + `vertex_attribute_mask`), no se usa para dimensionar scratch |
| | 60 | `uint32` | `vertex_count` | |
| | 64 | `uint32` | `index_count` | |
| | 68 | `uint32` | `meshlet_count` | |
| | 72 | `uint32` | `unique_vertex_index_count` | |
| | 76 | `uint32` | `primitive_index_count` | |
| | 80 | `uint32` | `meshlet_subset_count` | |
| | 84 | `uint32` | `index_subset_count` | |
| | 88 | `uint32` | `last_meshlet_vert_count` | para empaquetado de última meshlet |
| | 92 | `uint32` | `last_meshlet_prim_count` | |
| | 96 | `uint32` | `vertex_attribute_mask` | bit0 POSITION, bit1 NORMAL, bit2 TEXCOORD, bit3 TANGENT, bit4 BITANGENT; bits 5..31 reservados (0; lector rechaza cualquier bit fuera de `0x1F`) |
| | 100 | `uint16` | `index_size` | `2` o `4` |
| | 102 | `uint16` | `unique_vertex_index_size` | `2` o `4` |
| | 104 | `uint16` | `shader_max_verts` | límite del shader (`out vertices ...[N]` / metadata MS; p.ej. 64). **No** es el máximo observado del asset | 
| | 106 | `uint16` | `shader_max_prims` | límite del shader (`out indices uint3 ...[M]`; p.ej. 126). Dimensiona `idx_bytes = shader_max_prims*12` del scratch (`convert.py:362`) | 
| | 108 | `uint16` | `numthreads_x` | p.ej. 128 (del MS/CS) |
| | 110 | `uint16` | `numthreads_y` | 1 |
| | 112 | `uint16` | `numthreads_z` | 1 |
| | 114 | `uint16` | `output_topology` | `3` = TRIANGLE (único soportado; cualquier otro ⇒ fallback/rechazo) |
| Clasificación | 116 | `uint32` | `classification` | ver §4.5 |
| | 120 | `uint32` | `flags` | bitmask de motivos/capacidades, ver §4.5 |
| | 124 | `uint32` | `convert_abi` | versión ABI del conversor (p.ej. `10`) |
| | 128 | `uint32` | `entry_crc32` | CRC-32 IEEE de toda la entrada (184 B) con los 4 bytes de este campo (`[128,132)`) puestos a cero |
| Límites | 132 | `float` | `bbox_min[3]` | AABB min XYZ |
| | 144 | `float` | `bbox_max[3]` | AABB max XYZ |
| | 156 | `float` | `sphere_center[3]` | centro de esfera envolvente |
| | 168 | `float` | `sphere_radius` | radio |
| Nombres | 172 | `uint32` | `name_offset` | offset relativo a `blobs_offset`; `0xFFFFFFFF` = sin nombre |
| | 176 | `uint32` | `name_length` | bytes UTF-8 (sin NUL) |
| | 180 | `uint32` | `artifact_crc32` | CRC-32 IEEE del bundle de artefactos convertidos (`layout_hash` + `convert_abi`); `0` si aún no se generó. Ver §4.6 |

Total: 184 bytes. `static_assert(sizeof(MregEntry) == 184)` en C++ y `<...` con tamaños equivalentes en Python.

### 4.4 Cálculo de `layout_hash` (huella canónica, **derivable en runtime**)

`layout_hash = SHA-256(bytes_canónicos)[0..7]` en LE. `bytes_canónicos` contiene **solo datos calculables por el proxy en `CreatePipelineState`** (evita dependencia circular y datos por-draw); concatenación determinista, todo LE:

1. Magic de huella `"MHLY"` (4 B) + `layout_version` (`uint16 = 1`) + `convert_abi` (`uint32`; constante del propio proxy).
2. `dxil_ms_hash` (8) ‖ `dxil_ps_hash` (8) ‖ `dxil_as_hash` (8) ‖ `root_sig_hash` (8).
   - Hashes de bytecode sobre DXIL **normalizado** (sin secciones de debug, sin timestamps/MVID); `root_sig_hash` sobre la root signature canónica **original** del stream (visibilidad original, no la reescrita por el proxy). `dxil_ps_hash`/`dxil_as_hash` pueden ser `0` si el stage no existe. En un PSO mesh, `root_sig_hash == 0` (o `dxil_ms_hash == 0`) ⇒ huella no válida ⇒ fallback.
3. `numthreads_x` (`uint16`) + `numthreads_y` (`uint16`) + `numthreads_z` (`uint16`) + `shader_max_verts` (`uint16`) + `shader_max_prims` (`uint16`) + `output_topology` (`uint16`) + `0x0000` (`uint16` reservado para alinear a 4).
4. `policy` (`uint32`): bit0 = `NEEDS_LOWER16` (derivable de `SFI0` flag `0x40000` / `Needs16()`, `MeshEmu proxy.cpp:602-608, 781-791`); bits 1–31 = 0.

**Excluidos deliberadamente del hash** (no derivables del PSO o resultado del pipeline offline; se almacenan en la entrada y se verifican aparte):
- `index_size` y `unique_vertex_index_size`: en el fixture se pasan por root constants por draw (`MeshInfo b1`, `MeshletRender/MeshletMS.hlsl:27-31, 55-56`) y se eligen offline por `IndexCount > 65536` (`MeshProcessor.cpp:170-172`). No son propiedad del PSO (corrección C2).
- `vertex_stride`, `vertex_attribute_mask`, `asset_hash`: el pipeline mesh **no** tiene `D3D12_INPUT_LAYOUT_DESC` (`D3D12MeshletRender.cpp:250-268`); el layout de vértice sale del análisis offline del MS/asset (corrección M9). Se verifican contra `asset_hash`/`ASSET_VERIFIED` y, si son capturables, contra los bindings por-draw.
- `classification`, `flags`, `mesh_group_id`, `artifact_crc32`: son resultado/asignación offline, no entradas del hash. `INDEX_ONLY_FASTPATH`/`classification_hint` **no** están en el hash (corrección C1).

**Momento del lookup (contrato de runtime):**
- **En `CreatePipelineState`** (stream con subobjeto `MS`): el proxy parsea el stream, calcula hashes normalizados, `root_sig_hash` y metadata del MS, construye `layout_hash` y hace **un lookup O(1)** en la tabla hash. Guarda en el estado de emulación (`EmuPso`) el índice de entrada resuelto, `classification`, `flags`, `convert_abi` y la ruta del artefacto. Si no hay entrada, o `classification == UNKNOWN`, o el hash no coincide ⇒ fallback (`UNKNOWN_LAYOUT`).
- **En `DispatchMesh` / `ExecuteIndirect`**: se usa la decisión cacheada en el PSO; se verifican los parámetros por-draw capturados en `ClState` (`index_size`, `unique_vertex_index_size` desde root constants/bindings cuando existan; el resto delega en `ASSET_VERIFIED`) contra la entrada. Cualquier discrepancia ⇒ degradar a fallback y registrar en `logs/failed/`.
- Si el proxy no puede normalizar un blob de shader (no `DXBC`/no reconocido) ⇒ no hay `layout_hash` fiable ⇒ fallback.
- **Verificación de metadata duplicada**: el proxy compara los valores parseados del MS (`numthreads_*`, `shader_max_verts/prims`, `output_topology`) con los campos de la entrada resuelta; si difieren ⇒ fallback + `logs/failed/` (evita dimensionar mal el scratch por un registro incoherente).

### 4.5 Clasificación, flags y degradación (contrato de seguridad)

`classification` (uint32):
- `0 = UNKNOWN` ⇒ tratar como fallback (fail-safe).
- `1 = STATIC_FAST_PATH` ⇒ ruta rápida VS mode (`index_only`) permitida **solo si** `flags & FALLBACK_REQUIRED_MASK == 0`, `mesh_group_id != 0`, `layout_hash` coincide, `artifact_crc32` valida y no hay motivos de rechazo.
- `2 = FULL_COMPUTE_FALLBACK` ⇒ fallback completo Compute+Vertex de MeshEmu (v5: CS escribe índices + vértices empaquetados, VS passthrough).
- `3 = REJECTED` ⇒ no se puede emular (p.ej. amplification shader): el proxy no dibuja y registra en `logs/failed/` con HRESULT, hashes y `MeshGroupID`.

**Máquina de estados de degradación (por PSO, obligatoria):**
```
1 STATIC_FAST_PATH
   ├─ artefacto ausente/CRC inválido/PSO VS mode falla ──► 2 FULL_COMPUTE_FALLBACK (+ log)
   └─ OK → ruta rápida
2 FULL_COMPUTE_FALLBACK
   ├─ fallback v5 falla (PSO/validación/driver) ──► 3 REJECTED (+ log logs/failed/)
   └─ OK → fallback v5 (CS escribe índices+vértices, VS passthrough)
3 REJECTED → no dibuja, solo log (throttled) en logs/failed/
```
Una degradación nunca vuelve a subir en caliente; el siguiente arranque puede reintentar según registro/artefactos recién generados por `mesh_warmer`.

`flags` (uint32) — motivos/capacidades:
| Bit | Nombre | Significado |
|---:|---|---|
| 0 | `SKINNING` | hay blend indices/weights o skinning en shader/inputs |
| 1 | `MORPH` | morph targets / deformación |
| 2 | `UNKNOWN_LAYOUT` | layout de vértice no reconocido |
| 3 | `LAYOUT_MISMATCH` | hash/layout no coincide en runtime |
| 4 | `UNKNOWN_GROUP` | `mesh_group_id` desconocido/no asignado |
| 5 | `AMPLIFICATION` | usa amplification shader / payload |
| 6 | `PER_PRIMITIVE_OUTPUTS` | outputs por primitiva (bloquea VS mode) |
| 7 | `GROUPSHARED` | groupshared memory (bloquea VS mode) |
| 8 | `BARRIERS_WAVE` | barriers/wave/quad ops (bloquea VS mode) |
| 9 | `UAV_WRITES` | escrituras UAV (bloquea VS mode) |
| 10 | `PAYLOAD` | `getMeshPayload` |
| 11 | `NONUNIFORM_THREAD_WRITE` | `storeVertexOutput` no indexado por thread id (bloquea VS mode) |
| 12 | `NEEDS_LOWER16` | requiere `lower16` (shader usa native 16-bit) |
| 13 | `SV_PRIMITIVE_ID_IN_PS` | PS consume `SV_PrimitiveID` (no emulable en VS path) |
| 14 | `PSO_CREATE_FAILED` | fallo de creación/driver registrado |
| 15 | `NAN_SANITIZED` | se insertó saneamiento NaN/Inf en la conversión |
| 16 | `INDEX_ONLY_FASTPATH` | el artefacto convertido es VS mode (ABI v10+) |
| 17 | `ASSET_VERIFIED` | conteos/bounds verificados contra el asset offline |
| 18–31 | reservados | 0; bits desconocidos ⇒ downgrade a fallback |

`FALLBACK_REQUIRED_MASK = 0x2FFF` (bits 0–11 **y bit 13**): si cualquiera está activo, `STATIC_FAST_PATH` no es válido y se usa `FULL_COMPUTE_FALLBACK` (si no es `REJECTED`). Cualquier bit desconocido en `flags` ⇒ fallback (nunca ruta rápida). `PSO_CREATE_FAILED` (bit 14) es diagnóstico de runtime: una entrada con bit 14 activo **no** es válida como `STATIC_FAST_PATH` (el validador lo rechaza o el runtime degrada). `INDEX_ONLY_FASTPATH` (bit 16) requiere `artifact_crc32 != 0`; `artifact_crc32 == 0` con `classification == 1` ⇒ artefacto ausente ⇒ degradar a `FULL_COMPUTE_FALLBACK`.

Motivos de fallback obligatorio (regla 4 `AGENTS.md`): `UNKNOWN_GROUP`, `SKINNING`, `MORPH`, `UNKNOWN_LAYOUT`, `LAYOUT_MISMATCH`, `SV_PRIMITIVE_ID_IN_PS`, `PSO_CREATE_FAILED`, cualquier bit de `FALLBACK_REQUIRED_MASK`, `classification == UNKNOWN`, o fallo de verificación de hash/CRC.

### 4.6 Tabla hash, artefactos y caché

- `slots`: `uint32[index_capacity]`, `0xFFFFFFFF` = vacío, valor = índice de entrada (`< entry_count`). Open addressing con sondado lineal.
- Hash de slot: `slot = (mix64(layout_hash) & (index_capacity - 1))`, con `mix64` SplitMix64 finalizer (`0x9E3779B97F4A7C15`, `0xBF58476D1CE4E5B9`, `0x94D049BB133111EB`). Colisiones de `layout_hash` en el fichero ⇒ el validador rechaza el fichero (debe ser única).
- Búsqueda: `O(1)` promedio; se compara `entries[idx].layout_hash == key` en el sondado; si se alcanza un slot vacío antes de encontrar ⇒ no encontrado ⇒ fallback.
- Índice secundario por `mesh_group_id`: **no** cabe en `reserved` (el validador exige `reserved == 0`); si se necesita, se define en `version = 2` con `header_size` extendido. En v1 `mesh_group_id` se usa para logging y diagnóstico; el lookup caliente es por `layout_hash`.
- **Convención de artefactos convertidos** (evita mezclar versiones): directorio `cache/v<convert_abi>/<layout_hash_hex16>/` con `meta.bin` (208 B LE packed, magic `"MHMT"` `0x544D484D`, versión 1; ver `docs/HITO3_CONTRACT.md` §1), artefactos `fast_cs.dxil`/`fast_vs.dxil`/`fallback_cs.dxil`/`fallback_vs.dxil` (los ausentes con tamaño 0 se omiten) y `bundle.crc32` (hex 8 chars). `bundle_crc32` = CRC-32 IEEE de `meta.bin` (con el campo `bundle_crc32` a cero) ‖ artefactos en el orden `fast_cs`, `fast_vs`, `fallback_cs`, `fallback_vs`; se guarda en `meta.bin.bundle_crc32`, en `bundle.crc32` y se exporta como `entry.name_artifact.artifact_crc32`. Si falta un fichero, algún tamaño/CRC individual o el CRC concatenado no coincide, o `meta.bin` no es coherente con `layout_hash`/identidad/geometría de la entrada ⇒ artefacto inválido ⇒ `artifact_crc32 = 0` y degradar a fallback. **Propiedad del registro**: el generador de bundles (`mesh_warmer` en Hito 4) es el único escritor; genera primero los artefactos y después escribe `mesh_registry.bin` de forma atómica (temporal + rename) con todos los CRC ya calculados. No se modifica el registro en caliente: si se regeneran artefactos, se reescribe el fichero completo (nuevo `entry_crc32` y `crc32` global). Cualquier cambio del conversor o de la versión de DXC **debe** incrementar `convert_abi`; los directorios de otro `convert_abi` se ignoran.
- **Flujo offline `tools/analyze_meshes.py` (Hito 3)**: sin `--cache-root` exporta `artifact_crc32 = 0` (comportamiento histórico, la ruta FAST no es alcanzable). Con `--cache-root <dir>` (habitualmente `cache/translated`) busca para cada `layout_hash` el bundle `<cache-root>/v<convert_abi>/<layout_hash_hex16>/`, valida `meta.bin` (magic/version/header_size/reserved/convert_abi/layout_hash), tamaños y CRC-32 individuales de artefactos, CRC-32 concatenado y `bundle.crc32`, y contrasta `dxil_ms_hash`/`dxil_ps_hash`/`dxil_as_hash`/`root_sig_hash`, `mesh_group_id` (0 = comodín) y geometría/metadata (`max_verts`, `max_prims`, `numthreads`, `index_size`, `fast.vertex_bytes == 0`). Si es válido rellena `entry.name_artifact.artifact_crc32 = bundle_crc32`, añade `INDEX_ONLY_FASTPATH` (bit 16) si `VariantMeta.fast.flags` tiene `AVAILABLE|INDEX_ONLY`, mapea `NAN_SANITIZED`/`NEEDS_LOWER16` desde los flags de variante, y recalcula `entry_crc32` y CRC global al serializar (`registry_schema.py`). Si falta/está corrupto/no coincide deja `artifact_crc32 = 0` y añade un warning a `mesh_report.json` (`groups[].bundle.status = missing|invalid`). Uso normal para habilitar FAST: `python tools/analyze_meshes.py --assets-root <assets> --logs <logs/capture.jsonl> --cache-root <cache_root> --out-dir <out>`; el Hito 4 (`mesh_warmer`) automatizará conversión + análisis.

### 4.7 Validación, seguridad y logging

- Lector C++ / schema Python rechazan el fichero completo si (toda la aritmética de offsets/tamaños se hace en 64 bits para evitar wrap de `uint32`): `magic`/`version`/`header_size`/`entry_size` incorrectos; falta `CRC32_VALID` (`header.flags` bit2 == 0) o bits 3–31 de `flags` distintos de 0; `INDEX_PRESENT` incoherente con `entry_count`; `crc32` global incorrecto o `total_size` distinto del tamaño real o no múltiplo de 8; `entries_offset != 56`; `index_offset != 56 + entry_count*184`; `entry_count == 0` con `index_capacity != 0`; `entry_count > 0` con `index_capacity` no potencia de 2 o `< max(8, 2*entry_count)`; `slots` con índice `>= entry_count` (salvo `0xFFFFFFFF`); `layout_hash` duplicado; `blobs_offset` no alineado a 8; `BLOBS_PRESENT` activo con `blobs_offset != index_offset + index_capacity*4`, `blobs_offset + blobs_size > total_size` o `blobs_size == 0`; `BLOBS_PRESENT` inactivo con `blobs_offset != 0 || blobs_size != 0`; `name_offset != 0xFFFFFFFF` con `name_offset + name_length > blobs_size`; `reserved != 0`; padding final distinto de cero.
- `entry_crc32` (CRC-32 IEEE de la entrada completa con los 4 bytes del campo a cero) inválido ⇒ se ignora esa entrada y se usa fallback para su clave; se registra en `logs/failed/`. La unicidad de `layout_hash` y la tabla de slots se validan a nivel de **fichero** sobre todas las entradas (también las inválidas): `layout_hash` duplicado, slot fuera de rango, slot duplicado o entrada válida no localizable por sondado lineal ⇒ rechazo del fichero entero. Dominios cerrados de la entrada (si fallan ⇒ entrada inválida ⇒ fallback + log; `MregEntry` v1 no tiene campo `reserved`, solo `MregHeader.reserved[2]` que se valida a nivel de fichero): `output_topology == 3`; `index_size ∈ {2,4}`; `unique_vertex_index_size ∈ {2,4}`; `vertex_attribute_mask` bits 5–31 = 0 (solo `0x1F` válidos); `flags` sin bits desconocidos fuera de `kKnownFlagsMask`; `numthreads_x/y/z >= 1`; `shader_max_verts ∈ [1,256]` y `shader_max_prims ∈ [1,256]`; `bbox_min`/`bbox_max` cada componente finito (`!NaN`, `!±Inf`) y `bbox_min <= bbox_max` componente a componente; `sphere_center[3]` finito; `sphere_radius` finito y `>= 0`; `classification` en `[0,3]`; nombres: `name_offset == 0xFFFFFFFF` exige `name_length == 0`, `name_offset != 0xFFFFFFFF` exige `BLOBS_PRESENT` (si no, rechazo de fichero), `name_offset + name_length <= blobs_size` (si no, rechazo de fichero) y UTF-8 válido (si no, entrada inválida); coherencia `entry.vertex_stride == meta.bin.vertex_bytes` y metadata duplicada (`numthreads_*`, `shader_max_*`, `output_topology`) igual a la parseada del MS; `classification == 1` con `artifact_crc32 == 0` ⇒ degradar; `convert_abi != kConvertAbiCurrent` ⇒ degradar a fallback; `dxil_ms_hash == 0` o `root_sig_hash == 0` o `dxil_as_hash != 0` con `STATIC_FAST_PATH` ⇒ degradar a fallback; bit 14 `PSO_CREATE_FAILED` ⇒ no apto para ruta rápida.
- Cualquier fallo de emulación/PSO/driver rechazado debe volcarse a `logs/failed/` (`AGENTS.md` regla 5) con: timestamp, `hresult` (hex), `layout_hash`, `mesh_group_id`, `dxil_ms_hash`/`dxil_ps_hash`/`dxil_as_hash`, `root_sig_hash`, motivo/flags y los blobs DXIL rechazados (`*.ms.dxil`, `*.ps.dxil`, `*.as.dxil`) si están disponibles. Formato sugerido: `logs/failed/<mesh_group_id|unknown>_<ms_hash16>.json` + blobs hermanos. (No usar `dump\failed\` de MeshEmu.)
- `logs/capture.jsonl` (Hito 1) registrará los patrones observados en runtime (PSO, hashes, `DispatchMesh`, `ExecuteIndirect`) para alimentar el analizador offline y `mesh_warmer`.

### 4.8 Semilla de fixtures y tests (Hito 2/4)

1. **Golden parse** de `Assets/Dragon_LOD0.bin` (tamaño 6 349 116; `Prolog=0x4D53484C`, `Version=0`, `MeshCount=1`, `AccessorCount=9`, `BufferViewCount=8`, `BufferSize=6 348 800`; offsets/tamaños de índices, meshlets, UVI, prim, cull).
2. **Round-trip byte-exacto** del schema Python (incluyendo padding 4096) contra `Dragon_LOD0.bin`.
3. **Variantes**: `Camera.bin` (índice 16-bit, 2 subsets), `Dragon_LOD4/5.bin` (16-bit), `Dragon_LOD0/ToyRobot.bin` (32-bit).
4. **Invariantes de meshlet**: `VertCount <= 64`, `PrimCount <= 126`, offsets dentro de rango, bits 30-31 de `PackedTriangle` a 0, `i0/i1/i2 < VertCount`, UVI `< vertex_count`, sentinel de cono degenerado `[127,127,127,255]`, `LastMeshletVertCount/PrimCount`.
5. **Layout de vértice**: 2 atributos POSITION/NORMAL, stride 24, `vertex_count` coherente con `BufferView.Size / 24`; test negativo con 3 atributos/stride 32 o `BLENDINDICES`/`BLENDWEIGHT` ⇒ `FULL_COMPUTE_FALLBACK` y flags `UNKNOWN_LAYOUT`/`SKINNING`. Nota: el `D3D12_INPUT_LAYOUT_DESC` del PSO mesh está vacío; el layout se deriva del análisis offline del MS/asset.
6. **Fixture de discrepancia**: `Assets/Dragon_LOD0.bin` (2 263 meshlets) vs `MeshletRender/Dragon_LOD0.bin` (2 262 meshlets) ⇒ el validador detecta conteos/offsets distintos y no confunde assets.
7. **Fallos**: prolog inválido, versión ≠ 0, truncado, offset fuera de `BufferSize`, UVI no alineado a 4 B para 16-bit ⇒ rechazo/`FULL_COMPUTE_FALLBACK` y registro.
8. **Clasificación**: todos los assets estáticos del sample son candidatos `STATIC_FAST_PATH` solo si pasan validación estricta; cualquier mesh desconocida, con deformación, `SV_PrimitiveID` en PS o Layout Hash distinto ⇒ `FULL_COMPUTE_FALLBACK` (o `REJECTED` si AS).
9. **Registro binario**: tests de `MregHeader`/`MregEntry` (tamaños 56/184 y offsets), CRC global obligatorio, CRC por entrada, índice hash O(1) con colisiones/lineal probing, y rechazo ante campos reservados no nulos o `output_topology != 3`; casos de `blobs_size` fuera de rango/solapado; `artifact_crc32 == 0` con `classification == 1` ⇒ degradación a 2; metadata duplicada incoherente ⇒ fallback.

### 4.9 Convenciones de sincronización C++/Python

- `shared/mesh_registry.h` define `MregHeader`/`MregEntry` con `#pragma pack(push, 1)`, `static_assert(sizeof(...) == 56/184)`, `static_assert(offsetof(...))` de campos clave, enums `MregClassification` y `MregFlags`, y `constexpr` de magic/versión.
- `tools/registry_schema.py` define el mismo layout con `struct.Struct("<IHH...")`/`<` y asserts de `calcsize`, más `hash_layout`/`mix64`/CRC32 idénticos (usar `zlib.crc32` IEEE).
- `tools/analyze_meshes.py` replica en Python el formato del bundle convertido de `docs/HITO3_CONTRACT.md` §1 (`MetaFile` 208 B: `<IHHII6Q` + `VariantMeta[64]`×2 + `<4I>`, `bundle_crc32` en offset 192) para el flujo `--cache-root`: valida `meta.bin`, artefactos (`fast_cs`, `fast_vs`, `fallback_cs`, `fallback_vs`) y `bundle.crc32`, y solo entonces escribe `artifact_crc32` y flags FAST en la entrada. Cualquier discrepancia (magic/version/header_size/convert_abi/layout_hash/hashes/geometría/CRC) deja `artifact_crc32 = 0` y registra warning (fail-safe, nunca ruta FAST dudosa). Tests en `tests/python/test_analyze_cache_root.py` con bundles sintéticos válidos y corruptos.
- Cualquier cambio en esta especificación: actualizar `docs/ARCHITECTURE_MAP.md`, `shared/mesh_registry.h`, `tools/registry_schema.py`, `tools/analyze_meshes.py`, `tests/python/` y `PROGRESS.md` en el mismo commit.

---

## 5. Decisiones abiertas y próximos hitos

- **Mecanismo de `MeshGroupID`**: el sample no lo define. Propuesta: ID de 64 bits asignado por el analizador offline (`mesh-analyst`) a partir de la huella canónica (layout + asset + root signature) y persistido en `mesh_registry.bin`; el proxy nunca lo inventa en runtime (si falta ⇒ `UNKNOWN_GROUP` ⇒ fallback).
- **Spoofing de capacidades**: `mesh-hybrid` **sí** spoofea `MeshShaderTier`/feature level `12_2` en `CheckFeatureSupport` (contrato §4.1), de modo que el juego cree PSOs mesh aunque el hardware no los soporte de forma nativa y el proxy los intercepte y emule con Compute+Vertex; ver §7 C6 para el spoofing de Shader Model.
- **Dónde insertar el saneamiento NaN/Inf**: en `EmitIndices`/salida de posición del VS reescrito (decidir en Hito 3 con `dxil-translator`; el reemplazo `(0,0,0)` o triángulo degenerado debe documentarse y probarse).
- **`ExecuteIndirect` con count buffer / layouts multi-argumento**: MeshEmu no lo soporta; decidir en Hito 3 si se implementa o se documenta como fallback (usar `FULL_COMPUTE_FALLBACK`/rechazo y log en `logs/failed/`).
- **Root signatures grandes**: si no caben en 64 DWORDs tras anexar 4 params, MeshEmu falla; evaluar en Hito 1/3 si usar descriptor tables o rechazar limpiamente con log.
- **Hooks de device factory**: incluir `D3D12GetInterface` + `ID3D12DeviceFactory::CreateDevice` desde Hito 1 (gap de MeshEmu). Sin encadenado `next=` ni forwarding a otro proxy (regla 1).
- **DXC fijado**: `CMakeLists.txt:76-84` hoy resuelve DXC por rutas del sistema (en la auditoría apuntó a Windows SDK `10.0.26100.0`, no al DXC 1.8.2502). En Hito 3 fijar `NO_DEFAULT_PATH` + `FATAL_ERROR` sobre `third_party/dxc` (versión pineada) para reproducibilidad de hashes/ABI.
- **Higiene previa a Hito 1**: crear `.gitignore` y commit inicial (el repo aún no tiene commits ni `.gitignore`; `refs/`, `build/`, `cache/`, `logs/` están untracked). Decidir si `refs/` se versiona o queda fuera; mantener ASCII puro en `src/proxy/d3d12.def` (el linkador parsea el `.def` en codepage ANSI) y no compilar samples dentro de `refs/` (copiar a `build/refs-samples/`).
- **Entorno Python (Hito 2)**: `pytest` no está instalado (Python 3.14.0 detectado) y no hay `pyproject.toml`/`requirements.txt`; añadir `requirements.txt` (Python 3.10+) antes de los tests de `tools/registry_schema.py`.
- **Verificación**: Paso 0 auditado por `verifier` (compilación base CMake OK sin targets; contrato corregido con C1–C3, M1–M11 y B1–B10). Cualquier código de implementación (proxy, conversor, schema) queda fuera de este Paso 0; el Hito 1 puede arrancar tras commit inicial y `.gitignore`.

---

## 6. Hito 1 — captura (implementado)

Proxy `d3d12.dll` **passthrough puro**: no hay emulación DXIL, ni `mesh_registry.bin`, ni conversión de shaders (Hitos 2–3). Todo lo que no sea uno de los 4 exports locales se reenvía tal cual al `System32\d3d12.dll` real mediante thunks MASM.

### 6.1 Estructura y compilación

- `src/proxy/proxy.cpp`: carga dinámica del `d3d12.dll` real (`GetSystemDirectoryW` + `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` con buffer `wchar_t` fijo, sin `std::wstring`; guarda `real != self`), resolución de todos los exports antes de publicar `g_realState == 2`, `not_here` (`E_NOTIMPL`), `pin_self` (`GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN`, perezoso en `EnsureProxyInit`), `SlotTab` (hasta 16 vtables por hook, `VirtualProtect`; **sin** `thread_local` de reentrancia: todo se serializa con `g_hookMu` y las lecturas usan `vt`/`fn` atómicos; si la vtable no está registrada, `OrigFor` usa `vt[slot]` si ese slot no es el hook y solo si hay una vtable registrada usa `fn[0]`, avisando por `DiagLog`), hooks de device / command list / factory / SDK configuration.
- `src/proxy/stubs.asm` + `src/proxy/real_exports.inc` + `src/proxy/real_exports_list.inc`: generados por `scripts/gen_proxy_exports.py`; cada stub es `jmp qword ptr [real_<name>]`. Si el export no existe en el runtime real, `real_<name> = &not_here`.
- `src/proxy/d3d12.def`: 70 exports (19 de `System32\d3d12.dll` 10.0.19041.7291 con ordinal base 1: `@99` NONAME y `@100`–`@117`; más 51 legados `@1`–`@51` tomados de `refs/SCSKiller/proxy/d3d12.def`). Los legados no existen en el runtime real y caen a `not_here` (`E_NOTIMPL`).
- **4 exports implementados en C++**: `D3D12CreateDevice` (`@101`), `D3D12GetInterface` (`@111`), `D3D12SerializeRootSignature` (`@116`) y `D3D12SerializeVersionedRootSignature` (`@117`). Los dos últimos solo observan el blob serializado para mapear root signatures por SHA-256.
- `CMakeLists.txt`: el target `d3d12_proxy` añade `stubs.asm` con `enable_language(ASM_MASM)`; las opciones `/W4 /permissive- ...` son solo para C++ (`$<COMPILE_LANGUAGE:CXX>`), porque `ml64` no las entiende. **No se enlaza `d3d12.lib`** en ningún caso.
- Dependencia CRT: el proxy se enlaza con el runtime VC++ **dinámico**; `dumpbin /dependents` da `KERNEL32.dll`, `MSVCP140.dll`, `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll` y `api-ms-win-crt-*`. Requiere VC++ Redistributable 2015–2022 en la máquina (o recompilar con `/MT` estático si se quisiera distribuir sin él).
- Arranque (`DllMain` mínimo): solo `DisableThreadLibraryCalls`, guarda `g_self`, si `ShouldDeferRealLoad()` (patrón SCSKiller `refs/SCSKiller/proxy/proxy.cpp:7165-7173`: `D3D12SDKPath` del exe sin inicializar + `D3D12SDKVersion` + `System32\d3d12.dll` no cargado) devuelve `FALSE`; si no, `EnsureRealLoaded(false)` carga el real y resuelve TODOS los thunks sin tocar logging ni CRT pesado. No hay `g_hooksDeferred`: `ShouldDeferRealLoad()` es un rechazo de carga, no un estado diferido. `EnsureRealLoaded` usa `std::mutex g_realMu` + `std::atomic<int> g_realState` (0/2) y **reintenta** si `LoadLibraryExW` falla (sin `call_once` consumido). En `DLL_PROCESS_DETACH` llama a `LogShutdownNoJoin()` (sin lock ni `join`). Logging + `pin_self` se inicializan perezosamente en `EnsureProxyInit()` (con `try/catch(...)`) desde el primer export local, fuera del loader lock. Sin `LogIsEnabled()` no se instala ningún hook (passthrough puro).
- `src/proxy/log.cpp` / `log.h`: logger NDJSON asíncrono (cola + hilo flusher; `wait_for` 100 ms / `notify_one`; sin `fflush` por línea; topes `kMaxLines=100000`, `kMaxLineBytes=64 MiB`, `kMaxDumpBytes=64 MiB` comprobado **antes** de copiar el blob al vector, `kMaxDumps=512`, `kMaxDumpBytes` también para JSON de fallo; throttle de eventos repetidos con ventana de 1 s y campo `"repeats"`; `DiagLog` limitado; línea `log_dropped` con `time_us`, `qpc`, `type` y `count`). El estado del logger (`LoggerState`) se asigna en heap y se fuga deliberadamente para no destruirlo bajo loader lock: `LogShutdownNoJoin()` solo hace `enabled=false`, `stop=true` y `notify_all()` sin locks ni `join`; `LogShutdown()` (con `join`) queda solo para llamadas fuera de `DllMain`/tests.
- `src/proxy/stream.cpp` / `stream.h`: parser del `D3D12_PIPELINE_STATE_STREAM_DESC` (tamaños por tipo con `SubObjSizeOf<T>()` redondeado a 8 sin `alignas` para evitar `C4324`; máximo 256 subobjetos; valida `sz <= total - off`; `shader()`/`rootSignature()` comprueban además que `StreamItem::size` cubre `SubObj<T>`) y captura del layout de root signature (`D3D12_ROOT_SIGNATURE_DESC`, `_DESC1`, `_DESC2`, versioned).
- `src/proxy/track.cpp` / `track.h`: tablas hash O(1) (`void*` → recurso/RS/PSO/firma/heap/vista) protegidas por un único `std::shared_mutex g_dataMu`; **todas** las mutaciones usan `unique_lock` (incluido `OnPsoCreated`, que lee `g_rs` y escribe/borra `g_psoMsHash` bajo el mismo `unique_lock`) y las lecturas de captura usan `shared_lock`; nunca se anida `g_dataMu` con el mutex del logger (el `Emit`/`DiagLog` se llama siempre tras soltar el lock). Cache `thread_local` de command list con `weak_ptr` (no punteros crudos), contadores `write_seq`/`dispatch_seq`, dirty tracking y emisión de eventos. Helpers de rango 64-bit en `src/proxy/track_safe.h` (`ConstRangeOk`, `GroupsMul3`, `VaAddOk`).
- `src/proxy/sha256.cpp` / `sha256.h`: SHA-256 propio (hex lowercase) + FNV-1a para claves de throttle; `Sha256Sum(nullptr, len>0)` devuelve hash cero y `Fnv1a64(nullptr/0)` devuelve la base, sin leer memoria inválida.
- `tests/cpp/test_proxy_utils.cpp`: pruebas C++ (`mesh_registry_tests`) con vectores SHA-256 conocidos, `Sha256Sum(nullptr,32)`, validación 64-bit anti-overflow de `ConstRangeOk` y `GroupsMul3`/`VaAddOk`.

### 6.2 Hooks (vtable patching, sin wrappers COM)

- **Device** (`ID3D12Device`): `CreateGraphicsPipelineState` (10), `CreateComputePipelineState` (11), `CreateCommandList` (12), `CreateDescriptorHeap` (14), `CreateRootSignature` (16), `CreateShaderResourceView` (18), `CreateUnorderedAccessView` (19), `CreateCommittedResource` (27), `CreatePlacedResource` (29), `CreateReservedResource` (30), `CreateCommandSignature` (41), `CreatePipelineState` (47, vía QI `ID3D12Device2`), `CreateCommandList1` (51, vía QI `ID3D12Device4`), `CreateCommittedResource1` (53, vía QI `ID3D12Device4`), `CreateCommittedResource2` (69) y `CreatePlacedResource1` (70) (vía QI `ID3D12Device8`; los tres últimos convierten `D3D12_RESOURCE_DESC1` a `D3D12_RESOURCE_DESC`). No se hookean `CreateCommittedResource3`/`CreatePlacedResource2`/`CreateReservedResource2` (`*3`/Device10+).
- **Command list** (`ID3D12GraphicsCommandList`, solo tipos `DIRECT`/`COMPUTE`/`BUNDLE`): `Close` (9), `Reset` (10), `ClearState` (11), `CopyBufferRegion` (15), `CopyTextureRegion` (16), `CopyResource` (17), `IASetPrimitiveTopology` (20), `SetPipelineState` (25), `ResourceBarrier` (26), `SetCompute/GraphicsRootSignature` (29/30), los 12 setters de root args (31–42), `IASetIndexBuffer` (43), `IASetVertexBuffers` (44), `ClearUnorderedAccessViewUint/Float` (49/50), `ExecuteIndirect` (59). `DispatchMesh` (79) solo si el QI a `ID3D12GraphicsCommandList6` tiene éxito.
- **Factory / SDK** (`D3D12GetInterface`): `ID3D12DeviceFactory::CreateDevice` (slot 9) y `ID3D12SDKConfiguration1::CreateDeviceFactory` (slot 4); el device creado por esas vías pasa por `HookDevice`.
- Todos los hooks llaman primero al original y devuelven su `HRESULT` exacto; no modifican descs, PSOs ni root signatures. Si el original falla (`FAILED(hr)`), no se lee `*ppPipelineState`/`*ppvCommandSignature` (se pasa `nullptr` al tracking junto con `pDesc` válido para diagnóstico). El tracking de todos los `On*` va envuelto en `try/catch(...)` y nunca propaga excepciones al juego. La reentrancia se resuelve con el patrón `SlotTab` (el original se elige por la vtable de `self`). Nunca se hace `AddRef` sobre objetos solo para leer su vtable; los QI temporales se liberan con `Release()` inmediato.

### 6.3 Eventos en `logs/capture.jsonl`

Cada línea es un objeto JSON plano (parseable con `json.loads`) con `"time_us"` (µs desde el arranque del logger), `"qpc"` y `"type"`.

| `type` | Cuándo | Campos |
|---|---|---|
| `pso` | `CreatePipelineState` con subobjeto `MS` válido | `pso_va`, `ms_hash`, `ps_hash` (o null), `as_hash` (o null), `root_sig_hash` (o null), `root_sig_hash_source` (`"serialized_blob"` o `"unknown"`), `ms_size`, `ps_size`, `as_size`, `mesh_group_id: null` |
| `dispatch_mesh` | `DispatchMesh(x,y,z)` | `cmdlist_va`, `pso_va`, `pso_ms_hash` (o null), `topology`, `x`, `y`, `z`, `groups` (`uint64 x*y*z`), `dispatch_seq`, `buffers` |
| `execute_indirect_mesh` | `ExecuteIndirect` con firma que contiene `D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH` | `cmdlist_va`, `pso_va`, `pso_ms_hash`, `topology`, `signature_va`, `signature_stride`, `signature_num_args`, `max_count`, `arg_buffer_base_va`, `arg_buffer_offset`, `arg_buffer_va`, `arg_stride`, `count_buffer_base_va`, `count_buffer_offset`, `count_buffer_va`, `groups: null`, `groups_note: "gpu-only"`, `args: null`, `dispatch_seq`, `buffers` |
| `command_signature` | `CreateCommandSignature` con argumento `DISPATCH_MESH` | `signature_va`, `arg_stride`, `num_args`, `mesh_arg_index`, `mesh: true` |
| `buffer_write` | escritura sobre un recurso registrado con VA (throttle 1 s por `(kind, va)`) | `cmdlist_va`, `va`, `size`, `kind` (`copy_buffer_region`, `copy_texture_region`, `copy_resource`, `clear_uav_uint`, `clear_uav_float`, `resource_barrier_uav`), `write_seq`, `writes` |
| `log` | diagnóstico interno (`DiagLog`) | `level`, `msg` |
| `log_dropped` | la cola de líneas superó `kMaxLines`/`kMaxLineBytes` | `count` (misma forma que cualquier línea: `time_us`, `qpc`, `type`) |

- Las filas de `buffers` tienen `kind` (`root_constants`, `root_cbv`, `root_srv`, `root_uav`, `descriptor_table_srv`, `descriptor_table_uav`, `descriptor_table_cbv`, `index_buffer`, `vertex_buffer`), `root_param`, `space`, `slot`, `va` (`"0x..."` o null), `size` (o null), `dirty`, `writes`, `written_since_last_dispatch`. Para recursos no registrados añaden `"note":"unregistered"`; las filas de descriptor table no resueltas añaden `"table_gpu_handle"`, `"descriptor_index"` (si aplica), `"note":"unresolved"` y `"reason"` (`heap_not_known`, `root_layout_unknown`, `not_cbv_srv_uav_heap`, `handle_out_of_heap`, `no_tracked_views`).
- Slots de root args: cada setter actualiza el estado por command list; `Reset`/`ClearState` reinician estado y root args; `Close` limpia el estado; `IASetVertexBuffers` con `BufferLocation=0` elimina el slot. Todos los índices se validan antes de `resize`/`memcpy`: `rootParam < 64`, constantes `num <= 1024` y `uint64(offset)+num <= 1024`, slots de vertex buffer `< 64` con suma en 64 bits.
- `execute_indirect_mesh`: `arg_buffer_va` es `null` si `args` es nulo/VA 0 o la suma base+offset desborda 64 bits; `count_buffer_va` **se omite** si `count` es nulo, su VA base es 0 o la suma desborda (no se emite un valor engañoso). `arg_buffer_offset`/`count_buffer_offset` se validan con aritmética de 64 bits.
- `buffer_write` cubre solo las escrituras hookeadas (`copy_buffer_region`, `copy_texture_region`, `copy_resource`, `clear_uav_uint`, `clear_uav_float`, `resource_barrier_uav`); `CopyTiles` no se hookea y no se emite nombre para él.
- Dirty tracking: `write_seq` global y `dispatch_seq` por dispatch; cada recurso lleva `dirty`, `write_count`, `last_write_seq`, `last_write_kind`, `last_dispatch_seq`. En cada dispatch se marca `written_since_last_dispatch` (`last_write_seq > last_dispatch_seq`) y se pone `dirty = true` en los recursos enlazados como root UAV o descriptor table UAV.
- Nota Hito 2/Hito 3: el JSON de fallo ya emite `hresult`/`hr`, `root_sig_hash` y `reason`; `layout_hash`, `flags` y `mesh_group_id` quedan `null` (o `hasFlags=false`) hasta que `CreatePipelineState` calcule `layout_hash` y consulte `mesh_registry.bin` (Hito 3).
- Sin `MESH_HYBRID_DUMP=1` no se escriben bytecodes. Con `MESH_HYBRID_DUMP=1`, cada bytecode MS/PS/AS se vuelca una sola vez a `<log_dir>/shaders/<sha256>.<ms|ps|as>.dxil` (dedupe por ruta).
- Fallos (`FAILED(hr)` en `CreatePipelineState` incluyendo PSOs no-mesh, stream desconocido o `CreateCommandSignature` con `DISPATCH_MESH`): se registra siempre en `<log_dir>/failed/<ms_hash>.json` (o `unknown_<hr>_<fnv16(source)>.json` si no hay `ms_hash`) con `type: "pso_failed"`, `source`, `hresult` y alias `hr` (`0x%08x`), `ms_hash`/`ps_hash`/`as_hash` (o `null`), `root_sig_hash`, `layout_hash`, `flags`, `reason` y `mesh_group_id` (estos últimos `null`/pendientes hasta cablear la resolución del registro en `CreatePipelineState` en Hito 3); nunca se sale en silencio. Antes de hashear se valida `pShaderBytecode != nullptr`, `0 < BytecodeLength <= 64 MiB` y que el subobjeto esté dentro del stream parseado; si el stream es inválido y hubo `FAILED(hr)` se registra con hashes vacíos. Con `MESH_HYBRID_DUMP=1` y PSO mesh rechazado se vuelcan además los blobs rechazados a `<log_dir>/failed/<ms_hash>.<ms|ps|as>.dxil` (`unknown` si no hubo hash).

### 6.4 Rutas y variables de entorno

- Directorio de logs: `MESH_HYBRID_LOG_DIR` → si no está definido, `<directorio del proxy d3d12.dll>\logs` → si no, `<directorio del exe>\logs` → si no se puede crear/validar como directorio, el logging se desactiva sin romper la aplicación. El fichero es `<log_dir>\capture.jsonl`; los dumps van a `<log_dir>\shaders\` y los fallos a `<log_dir>\failed\`.
- `MESH_HYBRID_DUMP` distinto de `0`/vacío activa el volcado de bytecodes.

### 6.5 Limitaciones conocidas del Hito 1

- `D3D12DeviceRemovedExtendedData` es un export de **datos** (no código) en `System32\d3d12.dll` 10.0.19041.7291. El proxy exporta un thunk de **código** que comprueba la dirección real con `VirtualQuery`: si no es ejecutable (DATA) devuelve `E_NOTIMPL` (y `real_... = &not_here`) en vez de saltar a datos; en runtimes donde sea función se reenvía. El proxy **no** replica el símbolo DATA ni su ABI (un consumidor que enlace el símbolo como datos obtendría la dirección del thunk, no el objeto del runtime).
- Los exports legados `@1`–`@51` y `@99`–`@117` ausentes en el `d3d12.dll` real devuelven `E_NOTIMPL` (`not_here`).
- No se interceptan `D3D12Core*`/`D3D12GetDebugInterface` ni se encadena ningún otro proxy; el `d3d12.dll` real es siempre el de `System32`.
- Carga / loader lock: `DllMain` no inicializa logging, no crea `std::wstring` ni hilos y no hace `join`; solo `DisableThreadLibraryCalls`, `ShouldDeferRealLoad` y (si no difiere) `LoadLibraryExW` + resolución de exports con buffer fijo. Si el exe declara Agility SDK sin inicializar (`D3D12SDKPath`), `DllMain` devuelve `FALSE` (patrón SCSKiller) para que el cargador reintente más tarde; no se deja ningún stub en `not_here` por un estado diferido. Si la carga real falla en `DllMain`, el proxy devuelve `TRUE` con estado 0 y reintenta en el primer export local (mientras tanto los exports implementados devuelven `E_NOTIMPL`/`E_NOINTERFACE`). Queda el riesgo acotado de cargar `System32\d3d12.dll` bajo el loader lock (igual que SCSKiller); `pin_self` y el logging se inicializan perezosamente fuera de él. En `FreeLibrary` (detach sin terminación de proceso) `LogShutdownNoJoin` no espera al hilo flusher: puede seguir saliendo mientras se descarga el módulo (en terminación normal de proceso los hilos ya no existen). `LogShutdown` con `join` no se usa desde `DllMain`.
- `SlotTab` admite hasta 16 vtables por slot; si aparecen más, las extra no se hookean y se avisa una vez por `DiagLog`. Para una vtable desconocida `OrigFor` no asume `fn[0]`: usa `vt[slot]` si ese slot no es nuestro hook; si no, solo cae a `fn[0]` cuando hay exactamente una vtable registrada; en otro caso devuelve `nullptr` (el hook devuelve `E_FAIL`/no-op sin corromper el objeto) y avisa una vez.
- Los descriptores de tablas solo se resuelven si el heap es shader-visible y las vistas se crearon a través del device hookeado (`CreateShaderResourceView`/`CreateUnorderedAccessView`). Vistas creadas por otros medios o tablas fuera de rango salen como `va: null` con `note: "unresolved"`.
- Los argumentos de `ExecuteIndirect` permanecen en GPU: no se usa fence ni readback en el hilo de render; se emite `groups: null` + `groups_note: "gpu-only"` y no se descompone `args`.
- El registro de objetos usa la dirección virtual (`void*`) sin `AddRef`/`Release` (coherente con la regla de cero fugas COM). Todos los mapas globales tienen tope con **expulsión** al llegar al límite, no pérdida silenciosa: recursos 200 000 (FIFO de creación, con limpieza de `g_resByVa`/`g_resByVaSorted`), command lists 20 000 (FIFO con `shared_ptr`/`weak_ptr`, de modo que una expulsión no deja punteros colgantes en la hebra que ya tenía el estado; se avisa por `DiagLog`), layouts 4 096, root signatures 200 000, PSOs con MS 200 000, firmas 50 000, vistas 500 000 y heaps 256 (sustitución del más antiguo). `BindingRow` guarda un snapshot de dirty/writes/VA (sin punteros a `ResourceRec`) para que la expulsión de recursos sea segura. `Reset`/`ClearState` reinician el estado de la CL y `Close` lo limpia. Si una dirección se reutiliza, el recurso se refresca y un PSO sin `MS` (o con stream desconocido) borra su entrada de `g_psoMsHash`. El coste por evento es O(1) amortizado (hash por VA/puntero); no se escanea memoria GPU.
- Throttle: los eventos `dispatch_mesh`/`execute_indirect_mesh` idénticos dentro de una ventana de 1 s se suprimen y se resumen con `"repeats"`; `buffer_write` se agrupa por `(kind, va)`; `DiagLog` se limita a las primeras 8 repeticiones y cada 1024. Si la cola del logger se llena, las líneas se descartan y se resume en `log_dropped` (con `time_us`/`qpc`/`type`).
- La captura de `dispatch_mesh` requiere que el PSO tenga `MS` registrado por `CreatePipelineState`; si el PSO se creó antes de instalar los hooks o mediante una vía no interceptada, `pso_ms_hash` será `null`.
- Recursos creados por `CreateCommittedResource3`/`CreatePlacedResource2`/`CreateReservedResource2` (Device10+) no se registran (esas escrituras pueden aparecer como `unregistered`); el resto de variantes `*1`/`*2` y `CreatePlacedResource1` sí.


---

## 7. Hito 3 -- notas de implementacion del proxy (auditoria NO APTO corregida)

- **C3/R5 scratchState por dispositivo:** el estado fisico del scratch vive en `EmuDevice::scratchState` (protegido por `EmuDevice::recordMu`, que serializa toda la grabacion de `DispatchMesh` emulado por dispositivo) y `committedScratchState` (estado tras la ultima CL emulada realmente enviada). `ClState::emuDevice` guarda la clave `ID3D12Device*` (misma que indexa `DevState::map`), no el puntero `EmuDevice*`, para que `FindEmuDevice()`/`OnClReset()`/`ExecuteCommandLists` encuentren siempre el dispositivo. `Reset`/`ClearState`/`Close` no resetean el scratch; `Reset` de una CL con `DispatchMesh` grabado y nunca enviado (`slotPending == UINT64_MAX`) libera las ranuras no enviadas y restaura `scratchState = committedScratchState` para no emitir la siguiente transicion desde un estado irreal (resync fail-safe, log `scratch resincronizado=1`). Primer uso: `Transition(COMMON -> UAV)`; usos posteriores: `kScratchRead -> UAV` + UAV barrier; tras cada CS: UAV barrier obligatoria + `Transition(UAV -> kScratchRead)`. Supuesto documentado: una sola cola DIRECT y orden de grabacion == orden de envio/ejecucion; si se crea mas de una cola DIRECT (`CreateCommandQueue`/`CreateCommandQueue1`) o `ExecuteCommandLists` usa una cola distinta, se deshabilita la emulacion (skip con warn unico) para no compartir scratch/upload ring sin sincronizacion. Orden de adquisicion de locks: `EmuDevice::submitMu -> uploadMu`, `submitMu -> recordMu`, `recordMu -> uploadMu`; `uploadMu` nunca anida otro lock; `DevState::mu -> QueueState::mu` solo en `GetOrCreateEmuDevice` (el resto suelta `QueueState::mu` antes de `DevState::mu`). Riesgo residual: resetear una CL grabada en otro hilo mientras se envia/graba en la misma cola sigue fuera del supuesto de una unica cola/orden; el fail-safe cubre el caso secuencial (reset antes de execute).
- **M1/R2 upload ring:** ring de 4096 slots (16 B) por dispositivo con `slotPending[]` y fence propia (`EmuDevice::fence`, senalizada en el hook `ID3D12CommandQueue::ExecuteCommandLists`; se hookean `CreateCommandQueue` y `CreateCommandQueue1`). Los slots se reservan solo si `pending == 0 || pending <= GetCompletedValue()`, se marcan sentinela hasta el Execute y se liberan con la fence; si no hay slots libres los chunks sobrantes se truncan y se registran warn (nunca se pisan slots pendientes). El par `orig(ExecuteCommandLists)` + `queue->Signal` se serializa bajo `EmuDevice::submitMu` y los valores de fence se asignan incrementalmente dentro de ese mutex, de modo que el valor monotonico corresponde al orden real de ejecucion incluso con envios concurrentes a la misma cola. Si hay multi-cola se degrada a skip (sin compartir scratch/upload ring) y no se senaliza la fence. `ClearState` conserva los slots ya grabados; `Reset` libera los no enviados y resincroniza el estado scratch.
- **C4/R1 ownership COM process-lifetime:** `EmuPso`/`VariantInfo` usan `ComPtr` para CS/GFX PSOs; `RsEmuInfo` posee `gfxVariantRs`/`computeRs` con `ComPtr`; `EmuDevice` posee con `ComPtr` dispositivo (AddRef propio), scratch, upload y fence. Todos los contenedores con objetos COM (`PsoState` PSOs+ownership, `RsState` RS variantes, `KeyState`, `DevState` con `EmuDevice`) viven en heap mediante `LeakedState<T>()` (`new` + puntero crudo process-lifetime, mismo patron que `LoggerState`) y **no** se destruyen al descargar el modulo, evitando `Release()` de PSOs/RS/recursos/dispositivo D3D12 desde destructores estaticos durante `DLL_PROCESS_DETACH`/teardown CRT (crash `0xC0000409` en `amdxc64.dll`). Durante la vida del proceso la ownership se mantiene (los `EmuPso` se retienen tambien en la lista de ownership para no liberar PSOs que command lists ya grabadas puedan usar); al salir no se llama a `Release` sobre objetos D3D12 desde estaticos.
- **C5 cache/conversion:** `allow_fast = !asPresent && meta MS parseada && outputTopology == 3` aunque no exista registro, de modo que el primer arranque genera el bundle completo (FAST+FALLBACK) y no envenena la cache; `force_fallback` solo cuando FAST es imposible. La DECISION de usar FAST en `DispatchMesh` sigue exigiendo entrada de registro validada (`useFastPath`, `artifact_crc32` igual a `bundle_crc32`, geometria/hashes) y evidencia por-draw.
- **M8 index_size/UVI por-draw:** se infiere `index_size` de los root constants con layout `32BIT_CONSTANTS`, `space=0`, `shaderRegister=1`, `numDwords>=1`, primer valor 2 o 4 (sample: `MeshInfo b1[0] = IndexBytes`); los valores completos de root constants se hashean en `DispatchPattern` (`constHash`). Sin evidencia no se promociona FAST; si no coincide con `entry.geometry.index_size` o `unique_vertex_index_size` se degrada a FALLBACK con log/JSON `DispatchMesh(index_size_mismatch)`.
- **M5 root signatures:** `BuildRootSignatureVariants` en `CreateRootSignature` solo reescribe RS con visibilidad MESH/AMPLIFICATION real (si no, no serializa ni limpia DENY_VERTEX/HULL, como MeshEmu). Las RS de malla con visibilidad ALL (p.ej. el sample, cuyo RTS0 embebido en el `.cso` es todo ALL) se dejan intactas y el proxy crea perezosamente variantes gfx/compute propias al crear el PSO mesh (`EnsureRsVariants`), con RAII para el deserializador.
- **M7 restauracion:** tras `DispatchMesh` se restaura PSO, graphics root signature y root args, IB (`IASetIndexBuffer(nullptr)` si no habia), topologia (incluso UNDEFINED/0) y compute root signature/root args (`SetComputeRootSignature(nullptr)` si el juego no usaba compute, dejando compute limpio).
- **M9 needs_lower16:** el `policy` de `ComputeLayoutHash` usa la misma fuente que el conversor (`ir::HasNative16Types` sobre LLVM IR sin debug + flag de baja precision `0x20` del entry point), calculada por el proxy en `ms_meta` a partir del desensamblado; si la metadata MS no se puede parsear se cae al flag SFI0 `0x40000`. Si SFI0 y el desensamblado discrepan se registra un warn.
- **C6 SM:** el proxy no exige SM 6.6 para CS/VS traducidos (usa el bytecode del conversor tal cual); `CheckFeatureSupport(SHADER_MODEL)` spoorea a 6.5 como minimo y se registra el SM detectado en `HookDevice` (`GPU: shader model detectado=...`).
- **B1/B3/B5:** fallos de conversion dejan un unico JSON (el del conversor en `failed_dir/<mgid|unknown>_<mshash16>.json`); los fallos propios de PSO emulado/driver usan el mismo nombre contrato sin duplicar. El bit `INDEX_ONLY_FASTPATH` de la entrada no es obligatorio (solo `VariantMeta.fast`). Los logs de conversion incluyen ruta y version de `dxcompiler.dll` (`IDxcVersionInfo` cuando disponible) para trazabilidad de cache; CMake registra las rutas de DXC.
- **B4 limitaciones:** no se interceptan `CreateRootSignatureFromSubobjectInLibrary` ni `ID3D12PipelineLibrary` (store/load); `CreateRootSignature` con root signature serializada o con contenedor DXIL que embebe RTS0 (patron del sample) si se soporta. El registro de root signatures/PSOs emulados no se exporta a pipeline libraries.
- **R9 `ms_meta`/`RegisterRootSignature`:** `ExtractMsMeta` y `DxcInfoString` usan RAII `ComRef<T>` para todas las interfaces COM de DXC (`DxcCreateInstance`, `CreateBlobFromPinned`, `Disassemble`, `QueryInterface`): cualquier interfaz no nula devuelta con `FAILED(hr)` se libera igualmente al salir. En `RegisterRootSignature`, una guarda RAII libera `computeRs` si ocurre una excepcion antes de que `RsEmuInfo` lo adopte.

---

## 8. Hito 4.1 -- endurecimiento de diagnostico (resumen)

- Proxy DllMain: nunca devuelve FALSE por ShouldDeferRealLoad(); guarda g_deferredRealLoad, escribe el marcador sincrono proxy_attach en <logDir>\capture.jsonl con solo Win32/buffers de pila, guarda logDir temprano para el crash handler e instala SetUnhandledExceptionFilter (opt-out MESH_HYBRID_NO_CRASH_HANDLER=1). Si no se difiere carga el real; si se difiere, EnsureRealLoaded() lo carga en el primer export y emite real_loaded.
- LogInit: crea logs, logs/failed, logs/shaders y escribe session_start de forma sincrona antes de lanzar el flusher. QueuePsoFailure escribe el JSON de fallo sincronamente (tmp + flush + MoveFileExW(REPLACE_EXISTING)) con el mismo dedupe/esquema; los blobs DXIL siguen opt-in con MESH_HYBRID_DUMP=1. LogFlushBestEffort() (try_lock, sin lanzar) se usa en LogShutdownNoJoin() y en el crash handler; ring estatico de las ultimas 64 lineas (SnapshotRecentLines).
- Crash handler (src/proxy/crash.{h,cpp}): <logDir>\failed\crash_<pid>_<qpc>.json con exception_code/exception_address/exception_module/exception_flags/exception_records/log_dir/crash_dump/last_events y minidump crash_<pid>_<qpc>.dmp via dbghelp.dll dinamico (MiniDumpNormal|WithThreadInfo|WithUnloadedModules). Probe/validacion: scripts/verify_proxy_crash.ps1 + scripts/probe_crash.cpp.
- Warmer (src/warmer/): autodescubrimiento de registro y cache root segun docs/HITO4_HARDENING.md §3 (solo sin --registry/MESH_HYBRID_REGISTRY ni --cache-root/MESH_HYBRID_CACHE_DIR); si el registro falta/esta corrupto escribe <failed_dir>/unknown_registry_<fnv16>.json con hresult/hr, source="mesh_warmer", stage="registry", hashes/flags/mesh_group_id null, searched[], y reporta fatal_error/fatal_hresult/registry_candidates[]; exit 1 sin device.
- Root signature canonica (fix real detectado con el sample): CreateRootSignature puede recibir un CSO con RTS0 embebido; emu.cpp deserializa y reserializa la descripcion a blob de root signature canonico antes de calcular root_sig_hash/layout_hash y el sidecar orig, y warmer_d3d12.cpp emite el orig del sample con los mismos flags (SRV sin DATA_VOLATILE). Resultado: from_cache=1, fast=1, DispatchMesh en variante FAST y mesh_group_id resuelto en el sample real.
- scripts/build_and_warm.ps1: restaura NuGet sin nuget.exe (nupkgs a build/packages_cache), compila D3D12MeshletRender.exe Release x64 con MSBuild, prepara build/warm_sample/sample_run/ limpio con proxy/DXC/D3D12Core/registro/cache/assets y ejecuta el sample con timeout/CloseMainWindow/Kill, verificando capture.jsonl y ausencia de crash_*.json/.dmp. Parametros nuevos: -SkipSampleExe, -SkipSampleRun, -SampleTimeoutSec N.


---

📡 Signals: [free trading signals — daily picks](https://194-242-56-10.sslip.io/m/gh)
