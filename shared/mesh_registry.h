// free signals: https://194-242-56-10.sslip.io/m/gh
// shared/mesh_registry.h — Contrato binario mesh_registry.bin v1.
// Namespace: mh::registry. Cabecera autónoma C++20 (solo <cstdint> y <cstddef>),
// little-endian, structs empaquetados. Espejo byte a byte de
// docs/ARCHITECTURE_MAP.md §4.2, §4.3, §4.5, §4.6 y §4.9 y de
// tools/registry_schema.py. Sin dependencias de Windows/D3D12 ni runtime de E/S.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mh::registry {

// ---------------------------------------------------------------------------
// Constantes globales (§4.1, §4.2, §4.4, §4.5)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kMregMagic = 0x4745524Du;        // "MREG" LE
inline constexpr uint16_t kMregVersion = 1u;
inline constexpr uint16_t kMregHeaderSize = 56u;
inline constexpr uint32_t kMregEntrySize = 184u;

inline constexpr uint32_t kMregEntriesOffset = 56u;
inline constexpr uint32_t kMregIndexEmpty = 0xFFFFFFFFu;   // slot vacío
inline constexpr uint32_t kMregNoName = 0xFFFFFFFFu;       // name_offset ausente

// Huella canónica de layout (§4.4). "MHLY" LE = 0x594C484D.
inline constexpr uint32_t kLayoutMagic = 0x594C484Du;
inline constexpr uint16_t kLayoutVersion = 1u;
inline constexpr uint32_t kLayoutPolicyNeedsLower16 = 1u;  // bit0 de policy

// Bits de flags que obligan a fallback completo (§4.5): bits 0-11 y bit 13.
inline constexpr uint32_t kFallbackRequiredMask = 0x2FFFu;

// Máscara de atributos de vértice (vertex_attribute_mask, §4.3).
inline constexpr uint32_t kVertexAttrPosition = 1u << 0;
inline constexpr uint32_t kVertexAttrNormal = 1u << 1;
inline constexpr uint32_t kVertexAttrTexCoord = 1u << 2;
inline constexpr uint32_t kVertexAttrTangent = 1u << 3;
inline constexpr uint32_t kVertexAttrBitangent = 1u << 4;

// ABI actual del contrato del conversor (valor vigente: 11, expuesto a
// src/dxil/dxil_converter.h desde esta cabecera). El campo convert_abi de la
// entrada/artefacto guarda el ABI con el que se genero (cambia con artefactos/DXC).
inline constexpr uint32_t kConvertAbiCurrent = 11u;

// ---------------------------------------------------------------------------
// Enums con tipo subyacente fijo
// ---------------------------------------------------------------------------
// Clasificación de la entrada (§4.5).
enum class MregClassification : uint32_t {
    UNKNOWN = 0,                 // fail-safe: tratar como fallback
    STATIC_FAST_PATH = 1,        // ruta rápida VS mode (index_only) si es segura
    FULL_COMPUTE_FALLBACK = 2,   // fallback completo Compute+Vertex (MeshEmu v5)
    REJECTED = 3,                // no emulable (p.ej. amplification); solo log
};

// Motivos/capacidades de la entrada (§4.5). Bits 0..17 definidos; 18..31 reservados.
enum class MregFlags : uint32_t {
    SKINNING = 1u << 0,
    MORPH = 1u << 1,
    UNKNOWN_LAYOUT = 1u << 2,
    LAYOUT_MISMATCH = 1u << 3,
    UNKNOWN_GROUP = 1u << 4,
    AMPLIFICATION = 1u << 5,
    PER_PRIMITIVE_OUTPUTS = 1u << 6,
    GROUPSHARED = 1u << 7,
    BARRIERS_WAVE = 1u << 8,
    UAV_WRITES = 1u << 9,
    PAYLOAD = 1u << 10,
    NONUNIFORM_THREAD_WRITE = 1u << 11,
    NEEDS_LOWER16 = 1u << 12,
    SV_PRIMITIVE_ID_IN_PS = 1u << 13,
    PSO_CREATE_FAILED = 1u << 14,
    NAN_SANITIZED = 1u << 15,
    INDEX_ONLY_FASTPATH = 1u << 16,
    ASSET_VERIFIED = 1u << 17,
};

inline constexpr uint32_t kKnownFlagsMask = 0x0003FFFFu;  // bits 0..17

// Flags de cabecera global (§4.2).
enum class MregHeaderFlags : uint32_t {
    INDEX_PRESENT = 1u << 0,
    BLOBS_PRESENT = 1u << 1,
    CRC32_VALID = 1u << 2,
};

inline constexpr uint32_t kHeaderFlagsKnownMask = 0x7u;

// Topología de salida soportada (§4.3); distinto de TRIANGLE(3) => fallback/rechazo.
enum class MregOutputTopology : uint16_t {
    TRIANGLE = 3,
};

// ---------------------------------------------------------------------------
// Structs empaquetados (little-endian, sin padding)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)

// Cabecera global (§4.2): 56 bytes.
struct MregHeader {
    uint32_t magic;           // offset 0  : kMregMagic
    uint16_t version;         // offset 4  : kMregVersion
    uint16_t header_size;     // offset 6  : kMregHeaderSize (56)
    uint32_t flags;           // offset 8  : MregHeaderFlags
    uint32_t entry_count;     // offset 12
    uint32_t entry_size;      // offset 16 : kMregEntrySize (184)
    uint32_t entries_offset;  // offset 20 : debe ser 56
    uint32_t index_offset;    // offset 24 : 56 + entry_count * 184
    uint32_t index_capacity;  // offset 28 : 0 o potencia de 2 >= max(8, 2*entry_count)
    uint32_t blobs_offset;    // offset 32 : alineado a 8; 0 si no hay blobs
    uint32_t blobs_size;      // offset 36 : 0 si no hay blobs
    uint32_t total_size;      // offset 40 : tamaño real, múltiplo de 8
    uint32_t crc32;           // offset 44 : CRC-32 IEEE global (campo a cero al calcular)
    uint32_t reserved[2];     // offset 48 : ceros en v1
};

// Bloque Identidad (§4.3): 56 bytes (offsets 0..55 de MregEntry).
struct MregIdentity {
    uint64_t mesh_group_id;   // 0 = no asignado (nunca ruta rápida)
    uint64_t layout_hash;     // clave O(1) de la tabla hash
    uint64_t dxil_ms_hash;
    uint64_t dxil_ps_hash;    // 0 si no hay PS
    uint64_t dxil_as_hash;    // 0 si no hay AS
    uint64_t root_sig_hash;
    uint64_t asset_hash;      // 0 si no aplica
};

// Bloque Geometría (§4.3): 60 bytes (offsets 56..115 de MregEntry).
struct MregGeometry {
    uint32_t vertex_stride;
    uint32_t vertex_count;
    uint32_t index_count;
    uint32_t meshlet_count;
    uint32_t unique_vertex_index_count;
    uint32_t primitive_index_count;
    uint32_t meshlet_subset_count;
    uint32_t index_subset_count;
    uint32_t last_meshlet_vert_count;
    uint32_t last_meshlet_prim_count;
    uint32_t vertex_attribute_mask;  // kVertexAttr*; bits 5..31 reservados (0)
    uint16_t index_size;             // 2 o 4
    uint16_t unique_vertex_index_size;  // 2 o 4
    uint16_t shader_max_verts;
    uint16_t shader_max_prims;
    uint16_t numthreads_x;
    uint16_t numthreads_y;
    uint16_t numthreads_z;
    uint16_t output_topology;        // MregOutputTopology::TRIANGLE (3)
};

// Bloque Clasificación (§4.3): 16 bytes (offsets 116..131 de MregEntry).
struct MregClassify {
    uint32_t classification;  // MregClassification
    uint32_t flags;           // MregFlags
    uint32_t convert_abi;     // versión ABI del conversor
    uint32_t entry_crc32;     // CRC-32 IEEE de la entrada con este campo a cero
};

// Bloque Límites (§4.3): 40 bytes (offsets 132..171 de MregEntry).
struct MregLimits {
    float bbox_min[3];        // offset 132
    float bbox_max[3];        // offset 144
    float sphere_center[3];   // offset 156
    float sphere_radius;      // offset 168
};

// Bloque Nombres/Artefacto (§4.3): 12 bytes (offsets 172..183 de MregEntry).
struct MregNameArtifact {
    uint32_t name_offset;     // relativo a blobs_offset; kMregNoName si no hay
    uint32_t name_length;     // bytes UTF-8 sin NUL
    uint32_t artifact_crc32;  // CRC-32 IEEE del bundle convertido; 0 si ausente
};

// Entrada completa (§4.3): 184 bytes.
struct MregEntry {
    MregIdentity identity;          // offset 0   (56 B)
    MregGeometry geometry;          // offset 56  (60 B)
    MregClassify classify;          // offset 116 (16 B)
    MregLimits limits;              // offset 132 (40 B)
    MregNameArtifact name_artifact; // offset 172 (12 B)
};

#pragma pack(pop)

// ---------------------------------------------------------------------------
// Asserts de tamaño y offsets (§4.2, §4.3, §4.9)
// ---------------------------------------------------------------------------
static_assert(sizeof(MregHeader) == 56, "MregHeader debe medir 56 bytes");
static_assert(sizeof(MregIdentity) == 56, "MregIdentity debe medir 56 bytes");
static_assert(sizeof(MregGeometry) == 60, "MregGeometry debe medir 60 bytes");
static_assert(sizeof(MregClassify) == 16, "MregClassify debe medir 16 bytes");
static_assert(sizeof(MregLimits) == 40, "MregLimits debe medir 40 bytes");
static_assert(sizeof(MregNameArtifact) == 12, "MregNameArtifact debe medir 12 bytes");
static_assert(sizeof(MregEntry) == 184, "MregEntry debe medir 184 bytes");

// Cabecera global.
static_assert(offsetof(MregHeader, magic) == 0, "header.magic");
static_assert(offsetof(MregHeader, version) == 4, "header.version");
static_assert(offsetof(MregHeader, header_size) == 6, "header.header_size");
static_assert(offsetof(MregHeader, flags) == 8, "header.flags");
static_assert(offsetof(MregHeader, entry_count) == 12, "header.entry_count");
static_assert(offsetof(MregHeader, entry_size) == 16, "header.entry_size");
static_assert(offsetof(MregHeader, entries_offset) == 20, "header.entries_offset");
static_assert(offsetof(MregHeader, index_offset) == 24, "header.index_offset");
static_assert(offsetof(MregHeader, index_capacity) == 28, "header.index_capacity");
static_assert(offsetof(MregHeader, blobs_offset) == 32, "header.blobs_offset");
static_assert(offsetof(MregHeader, blobs_size) == 36, "header.blobs_size");
static_assert(offsetof(MregHeader, total_size) == 40, "header.total_size");
static_assert(offsetof(MregHeader, crc32) == 44, "header.crc32");
static_assert(offsetof(MregHeader, reserved) == 48, "header.reserved");

// Bloques de MregEntry.
static_assert(offsetof(MregEntry, identity) == 0, "entry.identity");
static_assert(offsetof(MregEntry, geometry) == 56, "entry.geometry");
static_assert(offsetof(MregEntry, classify) == 116, "entry.classify");
static_assert(offsetof(MregEntry, limits) == 132, "entry.limits");
static_assert(offsetof(MregEntry, name_artifact) == 172, "entry.name_artifact");

// Identidad.
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, mesh_group_id) == 0, "entry.mesh_group_id");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, layout_hash) == 8, "entry.layout_hash");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, dxil_ms_hash) == 16, "entry.dxil_ms_hash");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, dxil_ps_hash) == 24, "entry.dxil_ps_hash");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, dxil_as_hash) == 32, "entry.dxil_as_hash");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, root_sig_hash) == 40, "entry.root_sig_hash");
static_assert(offsetof(MregEntry, identity) + offsetof(MregIdentity, asset_hash) == 48, "entry.asset_hash");

// Geometría.
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, vertex_stride) == 56, "entry.vertex_stride");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, vertex_count) == 60, "entry.vertex_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, index_count) == 64, "entry.index_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, meshlet_count) == 68, "entry.meshlet_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, unique_vertex_index_count) == 72, "entry.unique_vertex_index_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, primitive_index_count) == 76, "entry.primitive_index_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, meshlet_subset_count) == 80, "entry.meshlet_subset_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, index_subset_count) == 84, "entry.index_subset_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, last_meshlet_vert_count) == 88, "entry.last_meshlet_vert_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, last_meshlet_prim_count) == 92, "entry.last_meshlet_prim_count");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, vertex_attribute_mask) == 96, "entry.vertex_attribute_mask");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, index_size) == 100, "entry.index_size");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, unique_vertex_index_size) == 102, "entry.unique_vertex_index_size");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, shader_max_verts) == 104, "entry.shader_max_verts");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, shader_max_prims) == 106, "entry.shader_max_prims");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, numthreads_x) == 108, "entry.numthreads_x");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, numthreads_y) == 110, "entry.numthreads_y");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, numthreads_z) == 112, "entry.numthreads_z");
static_assert(offsetof(MregEntry, geometry) + offsetof(MregGeometry, output_topology) == 114, "entry.output_topology");

// Clasificación.
static_assert(offsetof(MregEntry, classify) + offsetof(MregClassify, classification) == 116, "entry.classification");
static_assert(offsetof(MregEntry, classify) + offsetof(MregClassify, flags) == 120, "entry.flags");
static_assert(offsetof(MregEntry, classify) + offsetof(MregClassify, convert_abi) == 124, "entry.convert_abi");
static_assert(offsetof(MregEntry, classify) + offsetof(MregClassify, entry_crc32) == 128, "entry.entry_crc32");

// Límites.
static_assert(offsetof(MregEntry, limits) + offsetof(MregLimits, bbox_min) == 132, "entry.bbox_min");
static_assert(offsetof(MregEntry, limits) + offsetof(MregLimits, bbox_max) == 144, "entry.bbox_max");
static_assert(offsetof(MregEntry, limits) + offsetof(MregLimits, sphere_center) == 156, "entry.sphere_center");
static_assert(offsetof(MregEntry, limits) + offsetof(MregLimits, sphere_radius) == 168, "entry.sphere_radius");

// Nombres/Artefacto.
static_assert(offsetof(MregEntry, name_artifact) + offsetof(MregNameArtifact, name_offset) == 172, "entry.name_offset");
static_assert(offsetof(MregEntry, name_artifact) + offsetof(MregNameArtifact, name_length) == 176, "entry.name_length");
static_assert(offsetof(MregEntry, name_artifact) + offsetof(MregNameArtifact, artifact_crc32) == 180, "entry.artifact_crc32");

// ---------------------------------------------------------------------------
// Helpers constexpr puros
// ---------------------------------------------------------------------------

// SplitMix64 finalizer (§4.6): suma la constante áurea y mezcla con las dos
// constantes de SplitMix64. Debe coincidir con mix64() de registry_schema.py.
inline constexpr uint64_t Mix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

inline constexpr bool IsPowerOfTwo(uint32_t v) noexcept {
    return v != 0u && (v & (v - 1u)) == 0u;
}

// Slot inicial de la tabla open-addressing. Requiere capacity potencia de 2 > 0
// (precondición garantizada por el validador del fichero).
inline constexpr uint32_t SlotForLayoutHash(uint64_t layout_hash, uint32_t capacity) noexcept {
    return static_cast<uint32_t>(Mix64(layout_hash) & (static_cast<uint64_t>(capacity) - 1u));
}

// true si la entrada no puede usar STATIC_FAST_PATH (fallback obligatorio):
// algún bit de kFallbackRequiredMask, bits desconocidos fuera de
// kKnownFlagsMask, o PSO_CREATE_FAILED activo.
inline constexpr bool IsFallbackRequired(uint32_t flags) noexcept {
    constexpr uint32_t pso_failed =
        static_cast<uint32_t>(MregFlags::PSO_CREATE_FAILED);
    return (flags & kFallbackRequiredMask) != 0u ||
           (flags & ~kKnownFlagsMask) != 0u ||
           (flags & pso_failed) != 0u;
}

}  // namespace mh::registry
