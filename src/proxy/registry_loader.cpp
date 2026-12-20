// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
#include "registry_loader.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <new>
#include <unordered_set>

namespace mh::registry {
namespace {

// ---------------------------------------------------------------------------
// CRC-32 IEEE
// ---------------------------------------------------------------------------
constexpr std::array<uint32_t, 256> MakeCrcTable() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}

constexpr auto kCrcTable = MakeCrcTable();

constexpr uint64_t kHeaderCrcOffset = 44;   // MregHeader.crc32
constexpr uint64_t kEntryCrcOffset = 128;   // MregEntry.classify.entry_crc32
constexpr uint32_t kHeaderCrcValidBit = static_cast<uint32_t>(MregHeaderFlags::CRC32_VALID);
constexpr uint32_t kHeaderIndexPresentBit = static_cast<uint32_t>(MregHeaderFlags::INDEX_PRESENT);
constexpr uint32_t kHeaderBlobsPresentBit = static_cast<uint32_t>(MregHeaderFlags::BLOBS_PRESENT);

// CRC-32 IEEE sobre [0,total) con los 4 bytes de MregHeader.crc32 a cero.
uint32_t ComputeFileCrc(const uint8_t* data, uint64_t total) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint64_t i = 0; i < total; ++i) {
        const uint8_t b = (i >= kHeaderCrcOffset && i < kHeaderCrcOffset + 4) ? 0u : data[i];
        crc = kCrcTable[(crc ^ b) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// CRC-32 IEEE de toda la entrada (184 B) con entry_crc32 a cero.
uint32_t ComputeEntryCrc(const MregEntry& e) noexcept {
    uint8_t buf[sizeof(MregEntry)];
    std::memcpy(buf, &e, sizeof buf);
    static_assert(offsetof(MregEntry, classify) + offsetof(MregClassify, entry_crc32) == kEntryCrcOffset,
                  "entry_crc32 debe estar en offset 128");
    std::memset(buf + kEntryCrcOffset, 0, 4);
    return Crc32Ieee(buf, sizeof buf);
}

// ---------------------------------------------------------------------------
// UTF-8
// ---------------------------------------------------------------------------
bool IsValidUtf8(std::string_view s) noexcept {
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            ++i;
            continue;
        }
        int extra = 0;
        uint32_t cp = 0;
        uint32_t minCp = 0;
        if ((c & 0xE0u) == 0xC0u) {
            extra = 1;
            cp = c & 0x1Fu;
            minCp = 0x80u;
        } else if ((c & 0xF0u) == 0xE0u) {
            extra = 2;
            cp = c & 0x0Fu;
            minCp = 0x800u;
        } else if ((c & 0xF8u) == 0xF0u) {
            extra = 3;
            cp = c & 0x07u;
            minCp = 0x10000u;
        } else {
            return false;
        }
        if (n - i < static_cast<size_t>(extra) + 1) return false;
        for (int k = 1; k <= extra; ++k) {
            const unsigned char b = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
            if ((b & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (b & 0x3Fu);
        }
        if (cp < minCp) return false;               // overlong
        if (cp > 0x10FFFFu) return false;           // fuera de rango Unicode
        if (cp >= 0xD800u && cp <= 0xDFFFu) return false;  // surrogate
        i += static_cast<size_t>(extra) + 1;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Validacion de dominios cerrados de una entrada (§4.7)
// ---------------------------------------------------------------------------
uint32_t EntryDomainInvalidMask(const MregEntry& e) noexcept {
    uint32_t m = 0;
    const MregGeometry& g = e.geometry;
    const MregClassify& c = e.classify;
    const MregLimits& l = e.limits;

    if (g.output_topology != static_cast<uint16_t>(MregOutputTopology::TRIANGLE))
        m |= kEntryInvalidOutputTopology;
    if (g.index_size != 2u && g.index_size != 4u) m |= kEntryInvalidIndexSize;
    if (g.unique_vertex_index_size != 2u && g.unique_vertex_index_size != 4u) m |= kEntryInvalidUviSize;
    // Bits 5..31 reservados; solo 0x1F (POSITION..BITANGENT) son validos.
    if ((g.vertex_attribute_mask & ~0x1Fu) != 0u) m |= kEntryInvalidVertexAttrMask;
    if (g.numthreads_x == 0u || g.numthreads_y == 0u || g.numthreads_z == 0u) m |= kEntryInvalidNumThreads;
    if (g.shader_max_verts < 1u || g.shader_max_verts > 256u || g.shader_max_prims < 1u ||
        g.shader_max_prims > 256u)
        m |= kEntryInvalidShaderMax;

    // Limites finitos (!NaN, !+-Inf) y bbox_min <= bbox_max por componente.
    bool bboxOk = true;
    for (int i = 0; i < 3; ++i) {
        const float mn = l.bbox_min[i];
        const float mx = l.bbox_max[i];
        if (!std::isfinite(mn) || !std::isfinite(mx) || !(mn <= mx)) bboxOk = false;
    }
    if (!bboxOk) m |= kEntryInvalidBbox;
    bool sphereCenterOk = true;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(l.sphere_center[i])) sphereCenterOk = false;
    }
    if (!sphereCenterOk) m |= kEntryInvalidSphereCenter;
    if (!std::isfinite(l.sphere_radius) || !(l.sphere_radius >= 0.0f))
        m |= kEntryInvalidSphereRadius;

    if (c.classification > static_cast<uint32_t>(MregClassification::REJECTED))
        m |= kEntryInvalidClassification;
    if ((c.flags & ~kKnownFlagsMask) != 0u) m |= kEntryInvalidFlags;
    // Nombres: NO_NAME exige name_length == 0 (el UTF-8 se valida al cargar
    // porque requiere leer los bytes de blobs).
    if (e.name_artifact.name_offset == kMregNoName && e.name_artifact.name_length != 0u)
        m |= kEntryInvalidName;

    return m;
}

const char* ReasonForMask(uint32_t mask) noexcept {
    if (mask & kReasonUnknownFlags) return "unknown_flags";
    if (mask & kReasonFallbackFlags) return "fallback_flags";
    if (mask & kReasonPsoCreateFailed) return "pso_create_failed";
    if (mask & kReasonMeshGroupIdZero) return "mesh_group_id_zero";
    if (mask & kReasonOutputTopology) return "output_topology";
    if (mask & kReasonInvalidHashes) return "invalid_hashes";
    if (mask & kReasonArtifactMissing) return "artifact_missing";
    if (mask & kReasonConvertAbiMismatch) return "convert_abi_mismatch";
    if (mask & kReasonAsPresent) return "as_present";
    if (mask & kReasonEntryInvalidCrc) return "entry_invalid_crc";
    if (mask & kReasonEntryInvalidDomain) return "entry_invalid_domain";
    if (mask & kReasonClassificationUnknown) return "classification_unknown";
    if (mask & kReasonClassificationInvalid) return "classification_invalid";
    if (mask & kReasonRejected) return "rejected";
    if (mask & kReasonNotFound) return "not_found";
    return "ok";
}

// Combina flags/classification/topology/hashes/artefacto/grupo (§4.5).
Resolution DecideValidEntry(Resolution r, const MregEntry& e) noexcept {
    const uint32_t cls = e.classify.classification;
    r.inputClassification = static_cast<MregClassification>(cls);
    r.flags = e.classify.flags;

    if (cls == static_cast<uint32_t>(MregClassification::REJECTED)) {
        r.effectiveClassification = MregClassification::REJECTED;
        r.rejected = true;
        r.fallbackRequired = true;
        r.useFastPath = false;
        r.reasonMask = kReasonRejected;
        r.reason = "rejected";
        return r;
    }
    if (cls == static_cast<uint32_t>(MregClassification::UNKNOWN)) {
        r.effectiveClassification = MregClassification::FULL_COMPUTE_FALLBACK;
        r.fallbackRequired = true;
        r.useFastPath = false;
        r.reasonMask = kReasonClassificationUnknown;
        r.reason = "classification_unknown";
        return r;
    }
    if (cls == static_cast<uint32_t>(MregClassification::FULL_COMPUTE_FALLBACK)) {
        r.effectiveClassification = MregClassification::FULL_COMPUTE_FALLBACK;
        r.fallbackRequired = true;
        r.useFastPath = false;
        r.reasonMask = kReasonNone;
        r.reason = "full_compute_fallback";
        return r;
    }

    // STATIC_FAST_PATH: solo seguro si pasan todas las comprobaciones.
    uint32_t reasons = 0;
    const uint32_t flags = e.classify.flags;
    if ((flags & ~kKnownFlagsMask) != 0u) reasons |= kReasonUnknownFlags;
    if ((flags & kFallbackRequiredMask) != 0u) reasons |= kReasonFallbackFlags;
    if ((flags & static_cast<uint32_t>(MregFlags::PSO_CREATE_FAILED)) != 0u) reasons |= kReasonPsoCreateFailed;
    // IsFallbackRequired(flags) ya queda cubierto por los bits desconocidos,
    // la mascara kFallbackRequiredMask y PSO_CREATE_FAILED.
    if (e.identity.mesh_group_id == 0) reasons |= kReasonMeshGroupIdZero;
    if (e.geometry.output_topology != static_cast<uint16_t>(MregOutputTopology::TRIANGLE))
        reasons |= kReasonOutputTopology;
    // §4.4: huella valida exige dxil_ms_hash y root_sig_hash distintos de 0.
    if (e.identity.dxil_ms_hash == 0 || e.identity.root_sig_hash == 0) reasons |= kReasonInvalidHashes;
    // §4.5/§4.7: STATIC_FAST_PATH sin artefacto (artifact_crc32==0), o
    // INDEX_ONLY_FASTPATH con artefacto ausente, degrada a FULL_COMPUTE_FALLBACK.
    if (e.name_artifact.artifact_crc32 == 0u) reasons |= kReasonArtifactMissing;
    // Un artefacto de otro convert_abi no es compatible con el proxy actual.
    if (e.classify.convert_abi != kConvertAbiCurrent) reasons |= kReasonConvertAbiMismatch;
    // STATIC_FAST_PATH no emula amplification shaders: AS presente => fallback.
    if (e.identity.dxil_as_hash != 0u) reasons |= kReasonAsPresent;

    if (reasons != 0u) {
        r.effectiveClassification = MregClassification::FULL_COMPUTE_FALLBACK;
        r.fallbackRequired = true;
        r.useFastPath = false;
        r.reasonMask = reasons;
        r.reason = ReasonForMask(reasons);
        return r;
    }
    r.effectiveClassification = MregClassification::STATIC_FAST_PATH;
    r.fallbackRequired = false;
    r.useFastPath = true;
    r.reasonMask = kReasonNone;
    r.reason = "fast_path";
    return r;
}

// ---------------------------------------------------------------------------
// Estado global de arranque (sin dependencias del logger/D3D12)
// ---------------------------------------------------------------------------
std::once_flag g_registryOnce;
std::atomic<const RegistryTable*> g_globalRegistry{nullptr};
std::wstring g_globalPath;
std::string g_globalError;

RegistryTable* EmptyGlobalTable() noexcept {
    static RegistryTable* const p = new (std::nothrow) RegistryTable();
    return p;
}

}  // namespace

uint32_t Crc32Ieee(const void* data, size_t len) noexcept {
    if (!data || len == 0) return 0u;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) crc = kCrcTable[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void RegistryTable::ClearInternal() noexcept {
    raw_.clear();
    entries_.clear();
    slots_.clear();
    invalidMask_.clear();
    header_ = MregHeader{};
    invalidEntryCount_ = 0;
    badCrcEntryCount_ = 0;
    loaded_ = false;
}

void RegistryTable::Clear() noexcept {
    ClearInternal();
    lastError_.clear();
}

bool RegistryTable::LoadFromMemory(std::span<const uint8_t> data) noexcept {
    Clear();
    auto fail = [this](const char* msg) -> bool {
        ClearInternal();
        lastError_ = msg;
        return false;
    };

    try {
        const uint64_t realSize = static_cast<uint64_t>(data.size());
        if (realSize < sizeof(MregHeader)) return fail("truncated header");

        MregHeader h{};
        std::memcpy(&h, data.data(), sizeof h);

        if (h.magic != kMregMagic) return fail("invalid magic");
        if (h.version != kMregVersion) return fail("unsupported version");
        if (h.header_size != kMregHeaderSize) return fail("invalid header_size");
        if (h.entry_size != kMregEntrySize) return fail("invalid entry_size");
        if ((h.flags & ~kHeaderFlagsKnownMask) != 0u) return fail("unknown header flags");
        if ((h.flags & kHeaderCrcValidBit) == 0u) return fail("CRC32_VALID not set");
        if (h.reserved[0] != 0u || h.reserved[1] != 0u) return fail("reserved header field non-zero");
        if (h.total_size != realSize) return fail("total_size does not match real size");
        if ((h.total_size % 8u) != 0u) return fail("total_size not multiple of 8");

        const bool indexPresent = (h.flags & kHeaderIndexPresentBit) != 0u;
        if (indexPresent != (h.entry_count > 0u)) return fail("INDEX_PRESENT incoherent with entry_count");
        if (h.entries_offset != kMregEntriesOffset) return fail("entries_offset must be 56");

        const uint64_t expectedIndexOffset =
            static_cast<uint64_t>(kMregEntriesOffset) + static_cast<uint64_t>(h.entry_count) * kMregEntrySize;
        if (static_cast<uint64_t>(h.index_offset) != expectedIndexOffset) return fail("index_offset mismatch");

        if (h.entry_count == 0u) {
            if (h.index_capacity != 0u) return fail("index_capacity must be 0 when entry_count==0");
        } else {
            if (!IsPowerOfTwo(h.index_capacity)) return fail("index_capacity must be power of two");
            const uint64_t minCap =
                (2ull * static_cast<uint64_t>(h.entry_count) < 8ull) ? 8ull : 2ull * static_cast<uint64_t>(h.entry_count);
            if (static_cast<uint64_t>(h.index_capacity) < minCap) return fail("index_capacity too small");
        }

        const uint64_t indexEnd =
            expectedIndexOffset + static_cast<uint64_t>(h.index_capacity) * sizeof(uint32_t);
        if (indexEnd > realSize) return fail("index table out of bounds");

        const bool blobsPresent = (h.flags & kHeaderBlobsPresentBit) != 0u;
        uint64_t dataEnd = 0;
        if (blobsPresent) {
            if (h.blobs_offset == 0u || h.blobs_size == 0u) return fail("BLOBS_PRESENT with empty blobs");
            if ((h.blobs_offset % 8u) != 0u) return fail("blobs_offset not aligned to 8");
            if (static_cast<uint64_t>(h.blobs_offset) != indexEnd) return fail("blobs_offset mismatch");
            dataEnd = static_cast<uint64_t>(h.blobs_offset) + static_cast<uint64_t>(h.blobs_size);
            if (dataEnd > realSize) return fail("blobs section out of bounds");
        } else {
            if (h.blobs_offset != 0u || h.blobs_size != 0u) return fail("blobs fields non-zero without BLOBS_PRESENT");
            dataEnd = indexEnd;
        }

        const uint64_t alignedEnd = (dataEnd + 7ull) & ~7ull;
        if (alignedEnd != realSize) return fail("trailing padding size mismatch");
        for (uint64_t i = dataEnd; i < realSize; ++i) {
            if (data[static_cast<size_t>(i)] != 0u) return fail("non-zero trailing padding");
        }

        const uint32_t computedCrc = ComputeFileCrc(data.data(), realSize);
        if (computedCrc != h.crc32) return fail("global crc32 mismatch");

        // Slots: indices < entry_count (salvo 0xFFFFFFFF) y sin referencias
        // duplicadas a la misma entrada (rechazo de fichero).
        std::vector<uint32_t> slots(h.index_capacity);
        std::vector<uint8_t> slotSeen(h.entry_count, 0);
        for (uint32_t i = 0; i < h.index_capacity; ++i) {
            uint32_t s = 0;
            std::memcpy(&s, data.data() + h.index_offset + static_cast<size_t>(i) * sizeof(uint32_t), sizeof s);
            if (s != kMregIndexEmpty) {
                if (s >= h.entry_count) return fail("index slot out of range");
                if (slotSeen[s] != 0u) return fail("duplicate slot reference");
                slotSeen[s] = 1;
            }
            slots[i] = s;
        }

        const uint64_t blobsOffset = static_cast<uint64_t>(h.blobs_offset);

        // Entradas: layout_hash unico, rangos de nombre y CRC/dominios por entrada.
        std::vector<MregEntry> entries;
        std::vector<uint32_t> masks;
        entries.resize(h.entry_count);
        masks.resize(h.entry_count);
        std::unordered_set<uint64_t> seenHashes;
        seenHashes.reserve(h.entry_count <= 1024u ? static_cast<size_t>(h.entry_count) + 1u
                                                  : static_cast<size_t>(h.entry_count));
        uint32_t invalidCount = 0;
        uint32_t badCrcCount = 0;

        for (uint32_t i = 0; i < h.entry_count; ++i) {
            MregEntry e{};
            const size_t off = static_cast<size_t>(h.entries_offset) +
                               static_cast<size_t>(i) * static_cast<size_t>(kMregEntrySize);
            std::memcpy(&e, data.data() + off, sizeof e);

            if (!seenHashes.insert(e.identity.layout_hash).second) return fail("duplicate layout_hash");
            const MregNameArtifact& na = e.name_artifact;
            bool nameBad = false;
            if (na.name_offset != kMregNoName) {
                if (!blobsPresent) return fail("name present without BLOBS_PRESENT");
                const uint64_t nameEnd =
                    static_cast<uint64_t>(na.name_offset) + static_cast<uint64_t>(na.name_length);
                if (nameEnd > static_cast<uint64_t>(h.blobs_size)) return fail("name range out of blobs");
                const uint64_t nameAbs = blobsOffset + static_cast<uint64_t>(na.name_offset);
                if (nameAbs > realSize || static_cast<uint64_t>(na.name_length) > realSize - nameAbs)
                    return fail("name range out of file");
                if (na.name_length != 0u) {
                    const std::string_view sv(reinterpret_cast<const char*>(data.data() + nameAbs),
                                              static_cast<size_t>(na.name_length));
                    if (!IsValidUtf8(sv)) nameBad = true;
                }
            }

            uint32_t mask = 0;
            if (ComputeEntryCrc(e) != e.classify.entry_crc32) {
                mask |= kEntryInvalidCrc;
                ++badCrcCount;
            }
            if (nameBad) mask |= kEntryInvalidName;
            mask |= EntryDomainInvalidMask(e);
            masks[i] = mask;
            if (mask != 0u) ++invalidCount;
            entries[i] = e;
        }

        // Toda entrada VALIDA debe ser localizable por sondado lineal desde
        // SlotForLayoutHash(layout_hash, capacity) antes de un slot vacio.
        // Las entradas invalidas no se exigen (comportamiento alineado con Python).
        if (h.entry_count > 0u && h.index_capacity > 0u) {
            const uint32_t cap = h.index_capacity;
            const uint32_t capMask = cap - 1u;
            for (uint32_t i = 0; i < h.entry_count; ++i) {
                if (masks[i] != 0u) continue;
                const uint64_t lh = entries[i].identity.layout_hash;
                uint32_t pos = SlotForLayoutHash(lh, cap);
                bool found = false;
                for (uint32_t probes = 0; probes < cap; ++probes) {
                    const uint32_t idx = slots[pos];
                    if (idx == kMregIndexEmpty) break;
                    if (idx == i && entries[idx].identity.layout_hash == lh) {
                        found = true;
                        break;
                    }
                    pos = (pos + 1u) & capMask;
                }
                if (!found) return fail("valid entry not locatable in index");
            }
        }

        raw_.assign(data.begin(), data.end());
        entries_ = std::move(entries);
        slots_ = std::move(slots);
        invalidMask_ = std::move(masks);
        header_ = h;
        invalidEntryCount_ = invalidCount;
        badCrcEntryCount_ = badCrcCount;
        loaded_ = true;
        return true;
    } catch (...) {
        return fail("exception/out of memory while loading registry");
    }
}

bool RegistryTable::LoadFromFile(const wchar_t* path) noexcept {
    Clear();
    if (!path || !*path) {
        lastError_ = "empty registry path";
        return false;
    }
    try {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            lastError_ = "cannot open registry file";
            return false;
        }
        const std::streamoff sz = in.tellg();
        if (sz < 0) {
            lastError_ = "cannot determine registry file size";
            return false;
        }
        if (static_cast<uint64_t>(sz) > static_cast<uint64_t>(UINT32_MAX)) {
            lastError_ = "registry file too large";
            return false;
        }
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        in.seekg(0, std::ios::beg);
        if (sz > 0 && !in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) {
            lastError_ = "cannot read registry file";
            return false;
        }
        return LoadFromMemory(std::span<const uint8_t>(buf.data(), buf.size()));
    } catch (...) {
        ClearInternal();
        lastError_ = "exception/out of memory reading registry file";
        return false;
    }
}

const MregEntry* RegistryTable::EntryAt(uint32_t index) const noexcept {
    if (!loaded_ || index >= entries_.size()) return nullptr;
    return &entries_[index];
}

bool RegistryTable::EntryValid(uint32_t index) const noexcept {
    return loaded_ && index < invalidMask_.size() && invalidMask_[index] == 0u;
}

uint32_t RegistryTable::EntryInvalidMask(uint32_t index) const noexcept {
    if (!loaded_ || index >= invalidMask_.size()) return 0u;
    return invalidMask_[index];
}

const MregEntry* RegistryTable::FindByLayoutHash(uint64_t layout_hash) const noexcept {
    if (!loaded_ || slots_.empty() || header_.index_capacity == 0u) return nullptr;
    const uint32_t cap = header_.index_capacity;
    const uint32_t mask = cap - 1u;
    uint32_t pos = SlotForLayoutHash(layout_hash, cap);
    for (uint32_t probes = 0; probes < cap; ++probes) {
        const uint32_t idx = slots_[pos];
        if (idx == kMregIndexEmpty) return nullptr;
        if (idx < entries_.size() && entries_[idx].identity.layout_hash == layout_hash) {
            return invalidMask_[idx] == 0u ? &entries_[idx] : nullptr;
        }
        pos = (pos + 1u) & mask;
    }
    return nullptr;
}

std::string_view RegistryTable::NameOf(const MregEntry& entry) const noexcept {
    if (!loaded_) return {};
    const MregNameArtifact& na = entry.name_artifact;
    if (na.name_offset == kMregNoName) return {};
    if (static_cast<uint64_t>(na.name_offset) > static_cast<uint64_t>(header_.blobs_size)) return {};
    if (static_cast<uint64_t>(na.name_offset) + static_cast<uint64_t>(na.name_length) >
        static_cast<uint64_t>(header_.blobs_size))
        return {};
    const uint64_t off = static_cast<uint64_t>(header_.blobs_offset) + static_cast<uint64_t>(na.name_offset);
    if (off > raw_.size() || static_cast<uint64_t>(na.name_length) > raw_.size() - off) return {};
    const std::string_view sv(reinterpret_cast<const char*>(raw_.data() + off), na.name_length);
    if (!IsValidUtf8(sv)) return {};
    return sv;
}

Resolution RegistryTable::Resolve(uint64_t layout_hash) const noexcept {
    Resolution r;
    if (!loaded_ || slots_.empty() || header_.index_capacity == 0u) {
        r.reasonMask = kReasonNotFound;
        r.reason = "not_found";
        return r;
    }
    const uint32_t cap = header_.index_capacity;
    const uint32_t mask = cap - 1u;
    uint32_t pos = SlotForLayoutHash(layout_hash, cap);
    for (uint32_t probes = 0; probes < cap; ++probes) {
        const uint32_t idx = slots_[pos];
        if (idx == kMregIndexEmpty) break;
        if (idx < entries_.size() && entries_[idx].identity.layout_hash == layout_hash) {
            const MregEntry& e = entries_[idx];
            const uint32_t inv = invalidMask_[idx];
            r.entryIndex = idx;
            r.flags = e.classify.flags;
            if (e.classify.classification <= static_cast<uint32_t>(MregClassification::REJECTED))
                r.inputClassification = static_cast<MregClassification>(e.classify.classification);
            if (inv != 0u) {
                r.found = false;
                r.entry = nullptr;
                r.entryInvalidMask = inv;
                r.effectiveClassification = MregClassification::FULL_COMPUTE_FALLBACK;
                r.fallbackRequired = true;
                r.useFastPath = false;
                r.rejected = false;
                if ((inv & kEntryInvalidCrc) != 0u) {
                    r.reasonMask |= kReasonEntryInvalidCrc;
                    r.reason = "entry_invalid_crc";
                }
                if ((inv & ~kEntryInvalidCrc) != 0u) {
                    r.reasonMask |= kReasonEntryInvalidDomain;
                    if (r.reasonMask == kReasonEntryInvalidDomain) r.reason = "entry_invalid_domain";
                }
                return r;
            }
            r.found = true;
            r.entry = &e;
            return DecideValidEntry(r, e);
        }
        pos = (pos + 1u) & mask;
    }
    r.reasonMask = kReasonNotFound;
    r.reason = "not_found";
    return r;
}

std::wstring ResolveRegistryPath(const std::wstring& logDir, const std::wstring& proxyDir) {
    try {
        const DWORD need = GetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", nullptr, 0);
        if (need > 1) {
            std::wstring v(static_cast<size_t>(need), L'\0');
            const DWORD got = GetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", v.data(), need);
            if (got > 0 && got < need) {
                v.resize(static_cast<size_t>(got));
                if (!v.empty()) return v;
            }
        }
        if (!logDir.empty()) return logDir + L"\\mesh_registry.bin";
        if (!proxyDir.empty()) return proxyDir + L"\\mesh_registry.bin";
    } catch (...) {
    }
    return L"";
}

const RegistryTable* LoadRegistryAtStartup(const std::wstring& logDir, const std::wstring& proxyDir) noexcept {
    try {
        std::call_once(g_registryOnce, [&logDir, &proxyDir]() noexcept {
            try {
                const std::wstring path = ResolveRegistryPath(logDir, proxyDir);
                RegistryTable* table = new (std::nothrow) RegistryTable();
                bool ok = false;
                if (table) {
                    ok = table->LoadFromFile(path.empty() ? L"" : path.c_str());
                    if (!ok) {
                        // tabla vacia (todo fallback); se conserva el error
                        g_globalError = table->LastError();
                    }
                } else {
                    g_globalError = "out of memory allocating registry table";
                }
                g_globalPath = path;
                if (table) g_globalRegistry.store(table, std::memory_order_release);
            } catch (...) {
                g_globalError = "exception loading global registry";
            }
        });
    } catch (...) {
    }
    return GlobalRegistry();
}

const RegistryTable* GlobalRegistry() noexcept {
    const RegistryTable* p = g_globalRegistry.load(std::memory_order_acquire);
    if (p) return p;
    return EmptyGlobalTable();
}

const std::wstring& GlobalRegistryPath() noexcept { return g_globalPath; }
const std::string& GlobalRegistryError() noexcept { return g_globalError; }

}  // namespace mh::registry
