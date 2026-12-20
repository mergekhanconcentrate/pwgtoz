// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Logica pura (sin D3D12/DXC/Windows) de la emulacion Hito 3:
//  - clave O(1) de dispatch (root_sig_hash / pso_ms_hash / patron de bindings)
//  - validacion exacta de la variante FAST (docs/HITO3_CONTRACT.md 4.3)
//  - seleccion FAST vs FALLBACK y chunking estilo MeshEmu v10
// Testeable de forma aislada por tests/cpp (test_hito3_logic.cpp).
#pragma once

#include <cstdint>
#include <vector>

namespace mh::emu {

// ---------------------------------------------------------------------------
// Clave de dispatch O(1) (sin leer memoria GPU)
// ---------------------------------------------------------------------------
struct DispatchArgPattern {
    enum Kind : uint32_t { kCbv = 1, kSrv = 2, kUav = 3, kTable = 4, kConsts = 5 };
    uint32_t index = 0;
    uint32_t kind = 0;
    uint64_t value = 0;     // VA (Cbv/Srv/Uav) o GPU descriptor handle (Table)
    uint32_t size = 0;      // dwords de root constants (Consts); 0 en el resto
    uint64_t constHash = 0; // hash FNV-1a de los valores de root constants (M8)
};

struct DispatchVbPattern {
    uint32_t slot = 0;
    uint64_t location = 0;
    uint32_t size = 0;
    uint32_t stride = 0;
};

struct DispatchPattern {
    std::vector<DispatchArgPattern> args;
    bool hasIb = false;
    uint64_t ibLocation = 0;
    uint32_t ibSize = 0;
    uint32_t ibFormat = 0;
    std::vector<DispatchVbPattern> vbs;
};

// hash64 estable del patron (orden canonico: args por indice, VBs por slot).
uint64_t HashDispatchPattern(const DispatchPattern& p) noexcept;

// mix64(root_sig_hash ^ pso_ms_hash ^ hash64(patron)) (contrato Hito 3).
uint64_t MakeDispatchKey(uint64_t root_sig_hash, uint64_t pso_ms_hash, const DispatchPattern& p) noexcept;

// ---------------------------------------------------------------------------
// Validacion de la variante FAST (STATIC_FAST_PATH)
// Nota B3: el contrato §4.3 NO exige que la entrada lleve el bit
// INDEX_ONLY_FASTPATH (analyze_meshes puede no emitirlo); el bit obligatorio
// es el de VariantMeta.fast (AVAILABLE|INDEX_ONLY). La entrada solo debe pasar
// flags conocidos y sin kFallbackRequiredMask/PSO_CREATE_FAILED.
// ---------------------------------------------------------------------------
enum class FastReject : uint32_t {
    kNone = 0,
    kResolveNotFound,
    kResolveNotFastPath,
    kResolveRejected,
    kClassificationNotFast,
    kMeshGroupIdZero,
    kAsPresent,
    kConvertAbiMismatch,
    kEntryConvertAbiMismatch,
    kOutputTopologyNotTriangle,
    kArtifactMissing,
    kArtifactCrcMismatch,
    kConvertNotOk,
    kMetaAbiMismatch,
    kMetaLayoutHashMismatch,
    kFastNotAvailable,
    kFastNotIndexOnly,
    kMetaVertsMismatch,
    kMetaPrimsMismatch,
    kMetaVertexBytesMismatch,
    kMetaNumThreadsMismatch,
    kMetaOutputTopologyMismatch,
    kEntryVertsMismatch,
    kEntryPrimsMismatch,
    kEntryNumThreadsMismatch,
    kEntryOutputTopologyMismatch,
    kEntryVertexStrideNotZero,
    kHashesMismatch,
    kParsedMetaMismatch,
    kVariantSizeMismatch,
    kFlagsFallbackRequired,
    // Hito 5B (ABI 11): layout FAST compacted / indices R16.
    kFastIndexSizeInvalid,
    kFastIndexR16Mismatch,
    kFastCompactedInvalid,
    kFastLayoutMismatch,
    kMetaOffsetsMismatch,
    kFallbackIndexSizeInvalid,
    kFallbackFlagsInvalid,
    // Hito 6 (Objetivo 2): auto-FAST y defensa NanFreeFast.
    kNanFreeFastNotTrusted,
    kAutoFastNanSanitizedMissing,
};

const char* FastRejectName(FastReject r) noexcept;

// Campos independientes de dxil_converter.h / D3D12 para poder testear con
// fixtures sinteticos. emu.cpp los rellena desde Resolution/MetaFile/MsMeta.
struct FastCheckInput {
    // Resolucion del registro
    bool resolveFound = false;
    bool resolveUseFastPath = false;
    bool resolveRejected = false;
    uint32_t resolveEffectiveClassification = 0;
    bool entryPresent = false;

    // Entrada del registro
    uint32_t entryClassification = 0;
    uint32_t entryFlags = 0;
    uint32_t entryConvertAbi = 0;
    uint64_t entryMeshGroupId = 0;
    uint64_t entryLayoutHash = 0;
    uint64_t entryMsHash = 0;
    uint64_t entryPsHash = 0;
    uint64_t entryAsHash = 0;
    uint64_t entryRootSigHash = 0;
    uint32_t entryVertexStride = 0;
    uint32_t entryArtifactCrc32 = 0;
    uint16_t entryMaxVerts = 0;
    uint16_t entryMaxPrims = 0;
    uint16_t entryNumThreadsX = 0;
    uint16_t entryNumThreadsY = 0;
    uint16_t entryNumThreadsZ = 0;
    uint16_t entryOutputTopology = 0;

    // Datos calculados en runtime
    bool convertOk = false;
    bool streamHasAs = false;
    uint32_t convertAbiCurrent = 0;
    uint32_t convertAbi = 0;
    uint64_t computedLayoutHash = 0;
    uint64_t computedMsHash = 0;
    uint64_t computedPsHash = 0;
    uint64_t computedAsHash = 0;
    uint64_t computedRootSigHash = 0;
    bool metaParsed = false;
    uint32_t parsedNumThreadsX = 0;
    uint32_t parsedNumThreadsY = 0;
    uint32_t parsedNumThreadsZ = 0;
    uint32_t parsedMaxVerts = 0;
    uint32_t parsedMaxPrims = 0;
    uint32_t parsedOutputTopology = 0;

    // MetaFile / VariantMeta fast del ConvertResult
    uint32_t metaMagic = 0;
    uint16_t metaVersion = 0;
    uint16_t metaHeaderSize = 0;
    uint32_t metaConvertAbi = 0;
    uint64_t metaLayoutHash = 0;
    uint32_t metaBundleCrc32 = 0;
    uint32_t artifactCrc32 = 0;
    bool fastAvailable = false;
    bool fastIndexOnly = false;
    uint32_t fastMaxVerts = 0;
    uint32_t fastMaxPrims = 0;
    uint32_t fastVertexBytes = 0;
    uint32_t fastMaxGroups = 0;
    uint32_t fastIdxRegion = 0;
    uint16_t fastNumThreadsX = 0;
    uint16_t fastNumThreadsY = 0;
    uint16_t fastNumThreadsZ = 0;
    uint32_t fastCsSize = 0;
    uint32_t fastVsSize = 0;
    uint32_t actualCsSize = 0;
    uint32_t actualVsSize = 0;
    // Hito 5B (ABI 11): VariantMeta.fast.index_size (tamano del indice de SALIDA
    // en scratch: 2=R16, 4=R32), flags INDEX_R16/COMPACTED y offsets de meta.
    uint16_t fastIndexSize = 4;
    bool fastIndexR16 = false;
    bool fastCompacted = false;
    uint32_t fastDrawArgsOffset = 256u << 20;
    uint32_t fastTrashOffset = (256u << 20) + (64u * 1024u);
    // Hito 6 (Objetivo 2): flags crudos de VariantMeta.fast y politica NaN.
    // fastFlags == 0 en fixtures legacy significa "no informado" (se usan los
    // booleanos fastCompacted/fastIndexR16/fastAvailable/fastIndexOnly).
    uint32_t fastFlags = 0;
    bool fastNanFreeFast = false;
    bool fastNanSanitized = false;
    // Solo true para entradas de registro validas STATIC_FAST_PATH|ASSET_VERIFIED
    // (Hito 5A). El auto-FAST de grupos no verificados nunca lo activa.
    bool trustAssetFinite = false;
};

FastReject ValidateFastVariant(const FastCheckInput& in) noexcept;

// Hito 6 (Objetivo 2): validacion pura de la variante FAST promocionada sin
// entrada de registro (grupo ausente => inspeccion estatica DXIL/PSO). No usa
// ningun campo entry*/resolve* de FastCheckInput. Exige ademas saneamiento NaN
// obligatorio y rechaza kVariantFlagNanFreeFast como defensa en profundidad.
FastReject ValidateAutoFastVariant(const FastCheckInput& in) noexcept;

// Hito 6 (Objetivo 2): politica de MESH_HYBRID_AUTO_FAST (default ON; "0" OFF,
// "1"/vacio/ausente ON). Funcion pura testeable.
bool AutoFastPolicyFromEnv(const char* value, bool present) noexcept;

// Validacion de la variante FALLBACK (ruta segura obligatoria).
struct FallbackCheckInput {
    bool convertOk = false;
    uint32_t metaMagic = 0;
    uint16_t metaVersion = 0;
    uint16_t metaHeaderSize = 0;
    uint32_t metaConvertAbi = 0;
    uint32_t convertAbiCurrent = 0;
    uint64_t metaLayoutHash = 0;
    uint64_t computedLayoutHash = 0;
    bool fallbackAvailable = false;
    uint32_t fallbackMaxVerts = 0;
    uint32_t fallbackMaxPrims = 0;
    uint32_t fallbackVertexBytes = 0;
    uint32_t fallbackMaxGroups = 0;
    uint32_t fallbackIdxRegion = 0;
    uint16_t fallbackNumThreadsX = 0;
    uint16_t fallbackNumThreadsY = 0;
    uint16_t fallbackNumThreadsZ = 0;
    uint32_t fallbackCsSize = 0;
    uint32_t fallbackVsSize = 0;
    uint32_t actualCsSize = 0;
    uint32_t actualVsSize = 0;
    bool metaParsed = false;
    uint32_t parsedMaxVerts = 0;
    uint32_t parsedMaxPrims = 0;
    uint32_t parsedNumThreadsX = 0;
    uint32_t parsedNumThreadsY = 0;
    uint32_t parsedNumThreadsZ = 0;
    uint32_t parsedOutputTopology = 0;
    bool entryPresent = false;
    // entry.geometry.vertex_stride (mesh_registry.bin): stride empaquetado del
    // fallback. 0 es legitimo (registro provisional / VS mode); si es no nulo
    // debe coincidir con fallbackVertexBytes (meta.bin).
    uint32_t entryVertexStride = 0;
    uint16_t entryMaxVerts = 0;
    uint16_t entryMaxPrims = 0;
    uint16_t entryNumThreadsX = 0;
    uint16_t entryNumThreadsY = 0;
    uint16_t entryNumThreadsZ = 0;
    uint16_t entryOutputTopology = 0;
    uint32_t scratchCap = 0;
    // Hito 5B (ABI 11): el FALLBACK siempre es R32 sin compactar.
    uint16_t fallbackIndexSize = 4;
    bool fallbackIndexR16 = false;
    bool fallbackCompacted = false;
    // Hito 6 (B4): flags crudos de VariantMeta.fallback (ABI 11).
    // Contrato ABI 11: AVAILABLE=0x1, NAN_SANITIZED=0x4, NAN_FREE_FAST=0x40
    // (ademas INDEX_ONLY=0x2, INDEX_R16=0x80, COMPACTED=0x100, solo FAST).
    // Default 0x5 (AVAILABLE|NAN_SANITIZED) para no romper fixtures legacy.
    uint32_t fallbackFlags = 0x5u;
    uint32_t fallbackDrawArgsOffset = 256u << 20;
    uint32_t fallbackTrashOffset = (256u << 20) + (64u * 1024u);
};

FastReject ValidateFallbackVariant(const FallbackCheckInput& in) noexcept;

// ---------------------------------------------------------------------------
// Seleccion en DispatchMesh: FAST validado vs FALLBACK
// ---------------------------------------------------------------------------
enum class VariantChoice : uint32_t { kNone = 0, kFast = 1, kFallback = 2 };

// validGroupMatch: la clave de dispatch resolvio a un MeshGroupID valido del
// PSO (o se resolvio desde la entrada del PSO y se inserto en la tabla O(1)).
VariantChoice ChooseVariant(bool validGroupMatch, bool fastValidatedAndReady, bool fallbackReady) noexcept;

// Hito 6 (Objetivo 2): seleccion con politica auto-FAST. Para PSOs auto-FAST
// basta validGroupMatch y ausencia de discrepancia de evidencia index_size (la
// evidencia b1[0] no es obligatoria: el conversor no la usa para elegir
// variante y compacted/R16 ya acota). Para entradas de registro se mantiene la
// exigencia actual de evidencia b1[0]. Cualquier fastValidatedAndReady==false
// (auto-FAST desactivado, entrada explicita FULL_COMPUTE_FALLBACK/REJECTED/
// UNKNOWN o validacion rechazada) degrada a FALLBACK.
VariantChoice ChooseVariantForPso(bool validGroupMatch, bool indexEvidence, bool indexMismatch,
                                  bool autoFast, bool fastValidatedAndReady, bool fallbackReady) noexcept;

// ---------------------------------------------------------------------------
// Chunking MeshEmu v10 (slices Z -> filas Y -> runs X)
// ---------------------------------------------------------------------------
void ComputeChunkDims(uint32_t x, uint32_t y, uint32_t z, uint32_t maxGroups, uint32_t& cx, uint32_t& cy,
                      uint32_t& cz) noexcept;

// M1: presupuesto de chunks segun slots libres del upload ring. Nunca se
// procesan/allocan mas chunks que slots libres hay (si se excede se trunca y
// se registra warning en el proxy, sin pisar slots pendientes de la GPU).
struct UploadChunkBudget {
    uint32_t accepted = 0;
    bool truncated = false;
};

UploadChunkBudget LimitChunksToUploadSlots(uint64_t requestedChunks, uint32_t freeSlots) noexcept;

// M2: limite duro de bytecode de shader (0 < len <= 64 MiB).
bool ValidBytecodeLength(uint64_t len) noexcept;

// ---------------------------------------------------------------------------
// Hito 4 (residual Medio Hito 3): token de reserva/ownerGen por slot del
// upload ring. Cada reserva incrementa un contador monotono y guarda su id
// junto al slot; OnClReset solo libera el slot si sigue reservado (UINT64_MAX)
// y el id coincide (evita liberar un slot re-reservado por otra CL tras wrap).
// ---------------------------------------------------------------------------
inline constexpr uint64_t kUploadSlotReserved = UINT64_MAX;

struct UploadSlotRef {
    uint32_t slot = 0;
    uint64_t reservaId = 0;
};

// Siguiente id de reserva (nunca 0; 0 = sin propietario).
uint64_t NextUploadReservationId(uint64_t& counter) noexcept;

// Un slot esta libre si no tiene fence pendiente (0) o si su fence ya
// completo (!= UINT64_MAX && <= completed).
bool UploadSlotFreeForReserve(uint64_t pending, uint64_t completed) noexcept;

// Marca el slot como reservado por reservaId (pending=UINT64_MAX).
void ReserveUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                       std::vector<uint64_t>& ownerReservaId) noexcept;

// Asocia el fence de una ejecucion al slot SOLO si sigue reservado por la
// misma reserva (pending==UINT64_MAX && owner==reservaId). Devuelve true si
// actualizo el slot.
bool AssignUploadSlotExecution(uint32_t slot, uint64_t reservaId, uint64_t signalValue,
                               std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept;

// Libera el slot SOLO si pending==UINT64_MAX y ownerReservaId==reservaId.
// Devuelve true si lo libero (slot nunca enviado a ExecuteCommandLists).
bool ReleaseReservedUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept;

// ---------------------------------------------------------------------------
// Hito 6 (Objetivo 1): parseo puro de D3D12_COMMAND_SIGNATURE_DESC con
// DISPATCH_MESH, offsets de argumentos, validacion contra la root signature,
// rangos del argument/count buffer y chunking del pre-pass GPU de count.
// No depende de D3D12 ni de Windows (testeable en tests/cpp).
// ---------------------------------------------------------------------------
// Espejo de D3D12_INDIRECT_ARGUMENT_TYPE (mismos valores numericos).
enum class IndirectArgType : uint32_t {
    kDraw = 0,
    kDrawIndexed = 1,
    kDispatch = 2,
    kVertexBufferView = 3,
    kIndexBufferView = 4,
    kRootConstant = 5,  // D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT
    kConstantBufferView = 6,
    kShaderResourceView = 7,
    kUnorderedAccessView = 8,
    kDispatchRays = 9,
    kDispatchMesh = 10,
    kIncrementingConstant = 11,
};

// Espejo de D3D12_ROOT_PARAMETER_TYPE (mismos valores numericos).
enum class RootParamType : uint32_t {
    kDescriptorTable = 0,
    k32BitConstants = 1,
    kConstantBufferView = 2,
    kShaderResourceView = 3,
    kUnorderedAccessView = 4,
};

const char* IndirectArgTypeName(uint32_t type) noexcept;

struct IndirectArgDescInput {
    uint32_t type = 0;
    uint32_t rootParamIndex = 0;
    uint32_t destOffsetDwords = 0;
    uint32_t numDwords = 0;
};

struct IndirectPrefixArg {
    uint32_t type = 0;              // IndirectArgType
    uint32_t offset = 0;            // offset en bytes dentro del record
    uint32_t size = 0;              // bytes que ocupa en el record
    uint32_t rootParamIndex = 0;
    uint32_t destOffsetDwords = 0;  // solo ROOT_CONSTANT
    uint32_t numDwords = 0;         // solo ROOT_CONSTANT
};

// Resultado del analisis de una command signature con DISPATCH_MESH.
// Soporta: prefijos ROOT_CONSTANT/CBV/SRV/UAV (antes de DISPATCH_MESH) y
// DISPATCH_MESH como ultimo argumento. Rechaza de forma explicita: ausencia o
// multiplicidad de DISPATCH_MESH, argumentos posteriores al mesh, tipos no
// soportados (VBV/IBV/DRAW/DISPATCH_RAYS/desconocidos) y stride invalido.
struct CommandSignatureLayout {
    bool supported = false;
    const char* reason = "ok";
    uint32_t byteStride = 0;
    uint32_t numArgs = 0;
    uint32_t meshArgIndex = 0;
    uint32_t meshOffset = 0;
    uint32_t prefixBytes = 0;
    uint32_t totalArgBytes = 0;
    bool simple = false;       // 1 arg DISPATCH_MESH, offset 0, stride 12
    bool hasPrefixArgs = false;
    std::vector<IndirectPrefixArg> prefixArgs;
};

CommandSignatureLayout AnalyzeCommandSignature(const IndirectArgDescInput* args, uint32_t numArgs,
                                               uint32_t byteStride) noexcept;

struct RootParamSigInfo {
    uint32_t type = 0;       // RootParamType
    uint32_t numDwords = 0;  // solo k32BitConstants
};

// Valida que cada argumento prefijo referencia un root parameter existente y
// del tipo compatible (root constants dentro de rango, CBV/SRV/UAV exactos).
// Devuelve "ok" o un motivo estatico.
const char* ValidatePrefixArgsAgainstRootParams(const CommandSignatureLayout& layout,
                                                 const RootParamSigInfo* params,
                                                 uint32_t numParams) noexcept;

// Rango total [argsOffset, argsOffset + maxCount*byteStride) con validacion de
// overflow uint64 y limites del buffer (bufferBytes).
struct IndirectBatchRange {
    bool ok = false;
    const char* reason = "ok";
    uint64_t totalBytes = 0;
};

IndirectBatchRange ComputeIndirectBatchRange(uint64_t argsOffset, uint32_t maxCommandCount, uint32_t byteStride,
                                             uint64_t bufferBytes) noexcept;

// Numero de grupos de compute para el pre-pass de normalizacion por count
// (ceil(remaining/threads), acotado a maxGroupsPerDispatch para chunking).
uint32_t CountPrepChunkGroups(uint32_t remainingCommands, uint32_t threadsPerGroup,
                              uint32_t maxGroupsPerDispatch) noexcept;

// Bytes necesarios en el buffer normalizado de registros (maxCount * stride).
// Devuelve false si hay overflow o si excede capacity.
bool IndirectNormRange(uint32_t maxCommandCount, uint32_t byteStride, uint64_t capacity,
                       uint64_t* outBytes) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.5 (paridad Rust v0.10.6): validacion pura previa al driver de
// ExecuteIndirect(DISPATCH_MESH), PSO emulado e firmas internas con prefijos.
// ---------------------------------------------------------------------------
// Valida layout soportado, stride 4..=512 multiplo de 4, maxCount <= 4096 y
// mesh_offset + 12 dentro del record. Devuelve nullptr si es valido o el
// motivo estatico de rechazo.
const char* ValidateIndirectLayout(const CommandSignatureLayout& layout, uint32_t maxCount) noexcept;

// Valida que el PSO emulado no este rechazado/degradado, que su root signature
// coincida con la activa de la CL y que exista al menos una variante emulada.
bool IndirectPsoReady(bool rejected, const void* clGfxRs, const void* psoGameRs, const void* computeRs,
                      const void* gfxRs, const int32_t emuIndices[6], bool hasFast, bool hasFallback) noexcept;

// Valida la forma de una command signature interna con prefijos + tail
// (DISPATCH=12, DRAW_INDEXED=20), stride prefixBytes + tailBytes en 1..=512
// multiplo de 4. Si es valida escribe el stride en outStride (si no es nulo).
bool ValidateInternalSignatureLayout(const CommandSignatureLayout& layout, uint32_t tailType,
                                     uint32_t tailBytes, uint32_t* outStride) noexcept;

// Fingerprint FNV-1a 64 del layout (stride/prefix/tail y cada prefix arg) usado
// en la clave del mapa de firmas internas cacheadas.
uint64_t InternalSigLayoutFingerprint(const CommandSignatureLayout& layout, uint32_t tailType,
                                      uint32_t tailBytes) noexcept;

// ---------------------------------------------------------------------------
// Hito 8A: Barrier Fusion y anillo scratch multi-slot
// (paridad exacta con refs/mesh-hybrid-rs/crates/mh-emu/src/logic.rs).
// ---------------------------------------------------------------------------
bool BarrierFusionEnabledFromEnv(const char* value, bool present) noexcept;

struct ScratchSlotAlloc {
    uint32_t slot = 0;
    uint64_t baseOffset = 0;
    uint64_t idxLo = 0;
    uint64_t idxHi = 0;
    uint64_t vtxLo = 0;
    uint64_t vtxHi = 0;
};

bool TryAllocScratchSlot(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t maxSlots,
                         uint64_t slotStride, uint64_t totalScratchBytes, uint64_t scratchLayoutTotal,
                         uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                         bool indexOnly, ScratchSlotAlloc& out) noexcept;

std::vector<size_t> PlanCsEmissionOrder(const std::vector<std::pair<uint64_t, uintptr_t>>& keys,
                                        bool hasGameUav);

// Hito 9 (Hito 6 Rust): magia exacta de division unsigned 32 bits para el
// `VS FAST` sobre dims en el upload ring: devuelve `(s << 20) | m` con
// `sh = floor(log2(d))`, `s = 16 + sh`, `m = ceil(2^s / d)`, exacta para
// `0 <= g <= 32767` y `1 <= d <= 65535`. Devuelve 0 si `d == 0 || d > 65535`.
uint32_t PackFastUdivMagic(uint32_t d) noexcept;

// ---------------------------------------------------------------------------
// Hito 8B: politicas Tier-0 (MESH_HYBRID_TIER0) y Tier-1 (MESH_HYBRID_PACKED_ATTR).
// Paridad exacta con refs/mesh-hybrid-rs/crates/mh-emu/src/logic.rs.
// ---------------------------------------------------------------------------
enum class Tier0Mode : uint32_t {
    kAuto = 0,
    kOff = 1,
    kForce = 2,
};

Tier0Mode Tier0ModeFromEnv(const char* value) noexcept;
bool PackedAttrEnabledFromEnv(const char* value) noexcept;

// ---------------------------------------------------------------------------
// Hito 10 (v0.10.2, paridad Rust `v0.10.2`): compatibilidad real-world.
// ---------------------------------------------------------------------------
// Parser estricto de `MESH_HYBRID_SYNTHETIC_STANDIN` (opt-in; default OFF).
// Acepta solo "1"/"true"/"yes"/"on" (case-insensitive, con trim).
bool ParseSyntheticStandin(const char* value) noexcept;

// Politica de tipos de command list en CreateCommandList/CreateCommandList1:
// todos los tipos se ofrecen a HookCommandList (que decide capacidades
// graficas por QueryInterface).
bool ShouldHookCommandListType(uint32_t type) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.3 (paridad Rust c3687d4): filtros de QueryInterface por GUID.
// Estructura pura de 16 bytes con el layout exacto de COM `GUID`.
// ---------------------------------------------------------------------------
struct GuidValue {
    uint32_t data1 = 0;
    uint16_t data2 = 0;
    uint16_t data3 = 0;
    uint8_t data4[8] = {};
};
static_assert(sizeof(GuidValue) == 16, "GuidValue debe tener el layout ABI de GUID");

// Acepta SOLO ID3D12Device (Device0) y ID3D12Device1..17.
bool RiidIsDeviceQi(const GuidValue& iid) noexcept;
// Rechaza IUnknown, ID3D12Object, ID3D12DeviceChild e ID3D12CommandList;
// cualquier otro QI exitoso se considera GraphicsCommandListN.
bool RiidIsHookableClQi(const GuidValue& iid) noexcept;

// Proteccion contra pasar PSOs emulados/stand-in al driver D3D12 real.
void* SanitizeInitialPsoForDriver(void* pso, bool isEmuPso) noexcept;
bool ShouldForwardExecuteBundle(void* bundle, bool isEmuPso) noexcept;
bool ShouldForwardSetPipelineState(bool isEmuPso) noexcept;

// Orden de preferencia para el PSO visible del juego:
// fast.gfx -> fast.cs -> fallback.gfx -> fallback.cs -> as_cs -> tier0.gfx.
enum class StandInCandidate : uint32_t {
    kFastGfx = 0,
    kFastCs,
    kFallbackGfx,
    kFallbackCs,
    kAsCs,
    kTier0Gfx,
};

enum class StandinPolicyChoice : uint32_t {
    kReal = 0,
    kDummy,
    kFallbackStream,
};

struct StandinCandidateEntry {
    StandInCandidate kind = StandInCandidate::kFastGfx;
    uintptr_t addr = 0;
};

struct StandinPolicyResult {
    StandinPolicyChoice choice = StandinPolicyChoice::kDummy;
    StandInCandidate kind = StandInCandidate::kFastGfx;
    uintptr_t addr = 0;
};

using StandinCollisionFn = bool (*)(uintptr_t addr, void* ctx);

StandinPolicyResult ChooseStandinPolicy(const StandinCandidateEntry* candidates, size_t count,
                                        StandinCollisionFn collides, void* ctx) noexcept;
StandinPolicyResult ChooseStandinPolicyExt(const StandinCandidateEntry* candidates, size_t count,
                                           StandinCollisionFn collides, void* ctx, bool riidSupported,
                                           bool dummyAvailable) noexcept;

// Hito 10 (v0.10.2): politica de fallos y validacion de variantes (paridad
// Rust v0.10.2: las validaciones internas y fallos de creacion de variantes
// degradan a FALLBACK/stream fallback sin escribir `pso_failed`).
// Compone flags de contexto de fallo anadiendo MregFlags::PSO_CREATE_FAILED
// (1<<14 = 0x4000) solo cuando el PSO realmente no pudo crearse.
uint32_t BuildPsoFailureFlags(uint32_t entryFlags, bool markCreateFailed) noexcept;

// Auto-FAST solo tiene sentido con PS real (no depth-only), variante FAST
// disponible y saneamiento NaN activo. Si falta cualquiera, no se intenta la
// validacion auto-FAST y se degrada a FALLBACK.
bool ShouldAttemptAutoFast(bool hasPs, bool fastAvailable, bool fastNanSanitized) noexcept;

// Plan puro de validacion FAST/FALLBACK para HandleCreateMeshPipelineState.
// - PS nulo/vacio (depth-only): no valida FAST (fastValid=false, FALLBACK).
// - res.found: valida FAST de registro (resuelve rechazos -> FALLBACK).
// - res.found=false y autoFastEligible: valida auto-FAST solo si FAST esta
//   disponible y NAN_SANITIZED; si no, degrada a FALLBACK sin validacion.
struct VariantValidationPlan {
    bool validateFast = false;
    bool validateAutoFast = false;
};
VariantValidationPlan PlanVariantValidation(bool hasPs, bool resolveFound, bool autoFastEligible,
                                            bool fastAvailable, bool fastNanSanitized) noexcept;

// Hito 10 (v0.10.2): con variantes emuladas se intenta primero el handle real
// de variante/dummy; si no quedo ninguna (fallo de creacion gfx fast/fallback,
// PS rechazado, etc.) se prefiere el fallback real null_vs del stream.
enum class StandinSelectionMode : uint32_t {
    kEmuCandidatesFirst = 0,
    kStreamFallbackFirst,
};
StandinSelectionMode ChooseStandinSelectionMode(bool hasEmuVariant) noexcept;

}  // namespace mh::emu
