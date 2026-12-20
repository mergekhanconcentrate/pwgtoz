// free signals: https://194-242-56-10.sslip.io/m/gh
// src/dxil/dxil_converter.h — Hito 3 + Hito 5B (ABI 11): traductor DXIL
// (contrato docs/HITO3_CONTRACT.md §1-§3 + §6 "ABI 11 (Hito 5B)"). El proxy
// consume esta cabecera sin duplicar constantes ni offsets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mesh_registry.h"

namespace mh::dxil {

// ---------------------------------------------------------------------------
// Constantes públicas (contrato §1/§2)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kMetaMagic = 0x544D484Du;  // "MHMT" LE
inline constexpr uint16_t kMetaVersion = 1u;
inline constexpr uint32_t kMetaHeaderSize = 208u;
inline constexpr uint32_t kScratchCap = 256u << 20;
inline constexpr uint32_t kDrawArgsOffset = kScratchCap;
// Hito 5B (ABI 11): region de argumentos indirectos por grupo en scratch.
// [kDrawArgsOffset, kDrawArgsOffset + kDrawArgsRegionBytes) aloja
// kMaxFastGroups records D3D12_DRAW_INDEXED_ARGUMENTS (5 dwords = 20 B) y,
// en los ultimos 256 B, el contador de grupos escrito por el CS.
inline constexpr uint32_t kIndirectDrawArgStride = 20u;
inline constexpr uint32_t kDrawArgsRegionBytes = 64u * 1024u;
inline constexpr uint32_t kIndirectCountReserveBytes = 256u;
inline constexpr uint32_t kMaxFastGroups =
    (kDrawArgsRegionBytes - kIndirectCountReserveBytes) / kIndirectDrawArgStride;  // 3264
inline constexpr uint32_t kIndirectCountOffset =
    kDrawArgsOffset + kDrawArgsRegionBytes - 16u;  // contador groups (u32)
inline constexpr uint32_t kTrashOffset = kScratchCap + kDrawArgsRegionBytes;
// Hito 7 Fase 3: region de emulacion Amplification Shader (AS + MS) dentro del
// mismo scratch u0/t0 (space 999), sin anadir parametros root.
inline constexpr uint32_t kTrashRegionBytes = 1u << 20;  // 1 MiB
inline constexpr uint32_t kAsHeaderOffset = kTrashOffset + kTrashRegionBytes;  // 0x10110000
inline constexpr uint32_t kAsHeaderBytes = 256u;
inline constexpr uint32_t kAsDispatchArgsOffset = kAsHeaderOffset + 16u;  // {x,y,z} u32
inline constexpr uint32_t kAsWorklistOffset = kAsHeaderOffset + kAsHeaderBytes;  // 0x10110100
inline constexpr uint32_t kAsWorklistEntryBytes = 16u;  // {payloadSlot, lgx, lgy, lgz}
inline constexpr uint32_t kAsWorklistBytes = 4u << 20;  // 4 MiB (262,144 entradas)
inline constexpr uint32_t kAsMaxWorklistEntries = kAsWorklistBytes / kAsWorklistEntryBytes;
inline constexpr uint32_t kAsPayloadPoolOffset = kAsWorklistOffset + kAsWorklistBytes;  // 0x10510100
inline constexpr uint32_t kAsPayloadPoolBytes = 16u << 20;  // 16 MiB
inline constexpr uint32_t kAsMaxPayloadBytes = 16384u;
inline constexpr uint32_t kScratchTotal = kAsPayloadPoolOffset + kAsPayloadPoolBytes;

inline constexpr uint32_t kVariantFlagAvailable    = 1u << 0;
inline constexpr uint32_t kVariantFlagIndexOnly    = 1u << 1;
inline constexpr uint32_t kVariantFlagNanSanitized = 1u << 2;
inline constexpr uint32_t kVariantFlagNeedsLower16 = 1u << 3;
inline constexpr uint32_t kVariantFlagAmplification = 1u << 4;
inline constexpr uint32_t kVariantFlagRejected     = 1u << 5;
// Hito 5A Fase 2: variante FAST compilada SIN clamping NaN/Inf por vertice.
// Solo permitida en FAST cuando el asset esta verificado finito offline
// (registry STATIC_FAST_PATH|ASSET_VERIFIED) y MESH_HYBRID_STRICT_NAN no este
// definido como flag activo (misma semantica que EnvFlag: no vacio y != "0").
// Hito 5B (ABI 11): bits 7 y 8.
inline constexpr uint32_t kVariantFlagNanFreeFast  = 1u << 6;
// Indice de salida R16_UINT (uint16) en scratch; solo FAST, index_size=2.
inline constexpr uint32_t kVariantFlagIndexR16 = 1u << 7;
// Primitivas vivas compactadas por grupo + argumentos DrawIndexed por grupo;
// solo FAST.
inline constexpr uint32_t kVariantFlagCompacted = 1u << 8;
// Hito 8B (Tier-1): atributos interpolados float32 empaquetados a FP16 en
// scratch de FALLBACK (paridad con mesh-hybrid-rs v0.9.0).
inline constexpr uint32_t kVariantFlagPackedAttr = 1u << 9;
inline constexpr uint32_t kKnownVariantFlagsMask = 0x3FFu;

// HRESULTs compartidos por las rutas de rechazo del contrato §3.6.
inline constexpr std::int32_t kHrFail = static_cast<std::int32_t>(0x80004005L);        // E_FAIL
inline constexpr std::int32_t kHrInvalidArg = static_cast<std::int32_t>(0x80070057L);  // E_INVALIDARG
inline constexpr const char* kTopologyRejectReason = "output topology != triangle (3)";

// Contrato §3.6: la unica topologia soportada es TRIANGLE. El request usa la
// numeracion del registro (3 = TRIANGLE) y la metadata DXIL del MS usa
// 2 = TRIANGLE; LINE/POINT o cualquier otro valor se rechazan igual en ambas
// rutas con E_INVALIDARG.
inline constexpr bool IsTriangleOutputTopology(uint16_t output_topology) noexcept {
    return output_topology == 3u;
}
inline constexpr bool IsLineOutputTopology(uint16_t output_topology) noexcept {
    return output_topology == 2u;
}
inline constexpr bool IsSupportedOutputTopology(uint16_t output_topology) noexcept {
    return output_topology == 2u || output_topology == 3u;
}
inline constexpr bool IsTriangleMsTopology(long long dxil_topology_raw) noexcept {
    return dxil_topology_raw == 2;
}
inline constexpr bool IsLineMsTopology(long long dxil_topology_raw) noexcept {
    return dxil_topology_raw == 1;
}
inline constexpr bool IsSupportedMsTopology(long long dxil_topology_raw) noexcept {
    return dxil_topology_raw == 1 || dxil_topology_raw == 2;
}

// ---------------------------------------------------------------------------
// Structs empaquetados LE (contrato §1)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)

struct VariantMeta {
    uint32_t max_verts;         // offset 0  : out vertices[N] del MS
    uint32_t max_prims;         // offset 4  : out indices[M], acotado al registro
    uint32_t vertex_bytes;      // offset 8  : 0 en FAST/index-only
    uint32_t max_groups;        // offset 12 : grupos scratch
    uint32_t idx_region;        // offset 16 : offset de vertices en scratch (256 align)
    uint32_t draw_args_offset;  // offset 20 : kDrawArgsOffset (256 MiB)
    uint32_t trash_offset;      // offset 24 : kTrashOffset (256 MiB + 64 KiB)
    uint16_t numthreads_x;      // offset 28
    uint16_t numthreads_y;      // offset 30
    uint16_t numthreads_z;      // offset 32
    // offset 34 : ABI 11 = tamano del indice de SALIDA en scratch.
    // FAST compacted R16=2; FAST legacy R32=4; FALLBACK=4.
    uint16_t index_size;
    uint32_t flags;             // offset 36
    uint32_t cs_size;           // offset 40
    uint32_t vs_size;           // offset 44
    uint32_t cs_crc32;          // offset 48
    uint32_t vs_crc32;          // offset 52
    uint32_t reserved[2];       // offset 56 : ceros
};

struct MetaFile {
    uint32_t magic;             // offset 0   : kMetaMagic
    uint16_t version;           // offset 4   : kMetaVersion
    uint16_t header_size;       // offset 6   : kMetaHeaderSize (208)
    uint32_t convert_abi;       // offset 8
    uint32_t reserved0;         // offset 12
    uint64_t layout_hash;       // offset 16
    uint64_t mesh_group_id;     // offset 24
    uint64_t dxil_ms_hash;      // offset 32
    uint64_t dxil_ps_hash;      // offset 40
    uint64_t dxil_as_hash;      // offset 48
    uint64_t root_sig_hash;     // offset 56
    VariantMeta fast;           // offset 64  (64 B)
    VariantMeta fallback;       // offset 128 (64 B)
    uint32_t bundle_crc32;      // offset 192
    uint32_t reserved[3];       // offset 196 : ceros
};

#pragma pack(pop)

static_assert(sizeof(VariantMeta) == 64, "VariantMeta debe medir 64 bytes");
static_assert(sizeof(MetaFile) == 208, "MetaFile debe medir 208 bytes");
static_assert(offsetof(VariantMeta, max_verts) == 0, "VariantMeta.max_verts");
static_assert(offsetof(VariantMeta, max_prims) == 4, "VariantMeta.max_prims");
static_assert(offsetof(VariantMeta, vertex_bytes) == 8, "VariantMeta.vertex_bytes");
static_assert(offsetof(VariantMeta, max_groups) == 12, "VariantMeta.max_groups");
static_assert(offsetof(VariantMeta, idx_region) == 16, "VariantMeta.idx_region");
static_assert(offsetof(VariantMeta, draw_args_offset) == 20, "VariantMeta.draw_args_offset");
static_assert(offsetof(VariantMeta, trash_offset) == 24, "VariantMeta.trash_offset");
static_assert(offsetof(VariantMeta, numthreads_x) == 28, "VariantMeta.numthreads_x");
static_assert(offsetof(VariantMeta, numthreads_y) == 30, "VariantMeta.numthreads_y");
static_assert(offsetof(VariantMeta, numthreads_z) == 32, "VariantMeta.numthreads_z");
static_assert(offsetof(VariantMeta, index_size) == 34, "VariantMeta.index_size");
static_assert(offsetof(VariantMeta, flags) == 36, "VariantMeta.flags");
static_assert(offsetof(VariantMeta, cs_size) == 40, "VariantMeta.cs_size");
static_assert(offsetof(VariantMeta, vs_size) == 44, "VariantMeta.vs_size");
static_assert(offsetof(VariantMeta, cs_crc32) == 48, "VariantMeta.cs_crc32");
static_assert(offsetof(VariantMeta, vs_crc32) == 52, "VariantMeta.vs_crc32");
static_assert(offsetof(VariantMeta, reserved) == 56, "VariantMeta.reserved");
static_assert(offsetof(MetaFile, magic) == 0, "MetaFile.magic");
static_assert(offsetof(MetaFile, version) == 4, "MetaFile.version");
static_assert(offsetof(MetaFile, header_size) == 6, "MetaFile.header_size");
static_assert(offsetof(MetaFile, convert_abi) == 8, "MetaFile.convert_abi");
static_assert(offsetof(MetaFile, layout_hash) == 16, "MetaFile.layout_hash");
static_assert(offsetof(MetaFile, mesh_group_id) == 24, "MetaFile.mesh_group_id");
static_assert(offsetof(MetaFile, dxil_ms_hash) == 32, "MetaFile.dxil_ms_hash");
static_assert(offsetof(MetaFile, dxil_ps_hash) == 40, "MetaFile.dxil_ps_hash");
static_assert(offsetof(MetaFile, dxil_as_hash) == 48, "MetaFile.dxil_as_hash");
static_assert(offsetof(MetaFile, root_sig_hash) == 56, "MetaFile.root_sig_hash");
static_assert(offsetof(MetaFile, fast) == 64, "MetaFile.fast debe estar en offset 64");
static_assert(offsetof(MetaFile, fallback) == 128, "MetaFile.fallback debe estar en offset 128");
static_assert(offsetof(MetaFile, bundle_crc32) == 192, "MetaFile.bundle_crc32 debe estar en offset 192");
static_assert(offsetof(MetaFile, reserved) == 196, "MetaFile.reserved");

// ---------------------------------------------------------------------------
// Funciones públicas (contrato §2)
// ---------------------------------------------------------------------------
uint64_t Sha256Hash64(const void* data, size_t len) noexcept;

std::vector<uint8_t> LayoutCanonicalBytes(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16,
    uint16_t layout_version = 1u, uint32_t policy_override = 0xFFFFFFFFu);

uint64_t ComputeLayoutHash(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16);

uint32_t Crc32Ieee(const void* data, size_t len) noexcept;

struct ConvertRequest {
    std::vector<uint8_t> ms_bytecode;
    std::vector<uint8_t> ps_bytecode;
    std::vector<uint8_t> as_bytecode;
    uint64_t layout_hash = 0;
    uint64_t mesh_group_id = 0;
    uint64_t dxil_ms_hash = 0;
    uint64_t dxil_ps_hash = 0;
    uint64_t root_sig_hash = 0;
    uint32_t shader_max_verts = 0;
    uint32_t shader_max_prims = 0;
    uint16_t index_size = 4;
    uint16_t uvi_size = 4;
    uint16_t output_topology = 3;
    bool needs_lower16 = true;
    bool allow_fast = true;
    bool force_fallback = false;
    // Solo el caller que ha resuelto una entrada de registro
    // STATIC_FAST_PATH|ASSET_VERIFIED (sin deformacion/fallback obligatorio)
    // debe ponerlo a true. Aun asi el conversor aplica ademas el override de
    // entorno MESH_HYBRID_STRICT_NAN (definido, no vacio y != "0"; EnvFlag)
    // que fuerza saneamiento siempre.
    bool trust_asset_finite = false;
    // Hito 8B (Tier-1): empaquetar atributos interpolados float32 a FP16 en
    // el scratch de FALLBACK (controlado por MESH_HYBRID_PACKED_ATTR=auto|off).
    bool packed_attr = false;
    uint32_t flags_hint = 0;
    std::wstring cache_root;
    std::wstring failed_dir;
    std::wstring log_dir;
};

struct ConvertResult {
    bool ok = false;
    bool from_cache = false;
    std::int32_t hresult = static_cast<std::int32_t>(0x80004005L);
    uint32_t flags = 0;
    std::string reason;
    uint32_t artifact_crc32 = 0;
    std::wstring bundle_dir;
    MetaFile meta{};
    std::vector<uint8_t> fast_cs;
    std::vector<uint8_t> fast_vs;
    std::vector<uint8_t> fallback_cs;
    std::vector<uint8_t> fallback_vs;
    // Hito 7 Fase 3: compute shader traducido desde Amplification Shader (si as_bytecode != vacio).
    std::vector<uint8_t> as_cs;
    // Hito 8B (Tier-0): Direct Pull-VS traducido desde MS (cuando elegible y sin AS).
    std::vector<uint8_t> tier0_vs;
};

// Hito 8B (Tier-0): helpers para meta.reserved[0..2] cuando dxil_as_hash == 0.
inline std::optional<std::pair<uint32_t, uint32_t>> Tier0VsMeta(const MetaFile& meta) noexcept {
    if (meta.dxil_as_hash != 0ull) return std::nullopt;
    if (meta.reserved[0] == 0u || meta.reserved[1] == 0u || meta.reserved[2] != 0u) return std::nullopt;
    return std::make_pair(meta.reserved[0], meta.reserved[1]);
}

inline void SetTier0VsMeta(MetaFile& meta, uint32_t size, uint32_t crc) noexcept {
    if (meta.dxil_as_hash != 0ull) return;
    meta.reserved[0] = size;
    meta.reserved[1] = crc;
    meta.reserved[2] = 0u;
}

ConvertResult ConvertMeshShader(const ConvertRequest& req);
bool LoadBundle(const std::wstring& cache_root, uint64_t layout_hash,
                MetaFile& out_meta, std::vector<uint8_t>* out_fast_cs = nullptr,
                std::vector<uint8_t>* out_fast_vs = nullptr,
                std::vector<uint8_t>* out_fallback_cs = nullptr,
                std::vector<uint8_t>* out_fallback_vs = nullptr,
                std::string* err = nullptr,
                std::vector<uint8_t>* out_as_cs = nullptr,
                std::vector<uint8_t>* out_tier0_vs = nullptr);
std::wstring BundleDir(const std::wstring& cache_root, uint64_t layout_hash);
std::vector<uint8_t> Lower16Bytecode(const std::vector<uint8_t>& bytecode,
                                     std::int32_t* hr, std::string* err);
std::vector<uint8_t> NullVsBytecode();
uint32_t ConvertDumpDirectory(const std::wstring& log_dir,
                              const std::wstring& cache_root,
                              const std::wstring& registry_path,
                              uint32_t* out_failed = nullptr);

// Helpers puros de test (Hito 5A Fase 2): exponen sin cambios la misma
// validacion/logica interna usada por LoadBundle/ConvertMeshShader. No
// modifican contrato ni layout de MetaFile.
bool ValidateVariantMetaForTest(const VariantMeta& v, bool is_fast,
                                std::string* err = nullptr);
bool CacheMetaMatchesRequestForTest(const MetaFile& meta,
                                    const ConvertRequest& req,
                                    uint64_t eff_ms, uint64_t eff_ps,
                                    uint64_t eff_as);

}  // namespace mh::dxil
