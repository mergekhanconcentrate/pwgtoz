// shared/pso_cache.h — Contrato binario cache/pso_cache.bin (Hito 5B / Hito 6.1 v2).
// Cabecera autónoma C++20 (salvo MoveFileExW en Windows), little-endian,
// structs empaquetados, CRC-32 IEEE. Namespace: mh::pso_cache.
//
// Formato v2 (Hito 6.1):
//   Mismo layout binario empaquetado que v1 (FileHeader 64 B + Entry 48 B x N
//   + blobs alineados a 8 B), subiendo version=2 para invalidar limpiamente
//   caches v1 sin blobs graficos y adoptar aux_hash = ComputeGfxAuxHash(gfx_state, ps)
//   en stages GfxFast(2)/GfxFallback(3).
//   FileHeader (64 B):
//     u32 magic @0 = 0x4350484D ("MHPC" LE)
//     u16 version @4 = 2
//     u16 header_size @6 = 64
//     u32 entry_count @8
//     u32 entry_size @12 = 48
//     u64 adapter_luid @16
//     u64 driver_version @24 (identidad de runtime: UMD version mezclada con
//                             huella de D3D12Core.dll cargado; ver
//                             src/proxy/pso_cache_identity.h)
//     u32 flags @32 = 0
//     u32 reserved0 @36 = 0
//     u64 total_size @40
//     u32 crc32 @48 (CRC-32 IEEE de todo el fichero con este campo a 0)
//     u32 reserved[3] @52
//   Entry (48 B) x entry_count:
//     u64 layout_hash @0
//     u32 bundle_crc32 @8
//     u32 stage @12 (0 CsFast, 1 CsFallback, 2 GfxFast, 3 GfxFallback)
//     u32 blob_offset @16 (relativo al inicio del fichero, alineado a 8)
//     u32 blob_size @20 (1..16 MiB)
//     u32 blob_crc32 @24
//     u32 reserved0 @28 = 0
//     u64 aux_hash @32 (gfx = ComputeGfxAuxHash(pod_gfx_state, ps); cs = 0)
//     u32 reserved[2] @40 = 0
//   Blobs contiguos tras la tabla, cada uno alineado a 8 bytes y padding a cero.
//   total_size = fin alineado a 8 (incluyendo padding final).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

namespace mh::pso_cache {

// ---------------------------------------------------------------------------
// Constantes
// ---------------------------------------------------------------------------
inline constexpr uint32_t kMagic = 0x4350484Du;  // "MHPC" LE
inline constexpr uint16_t kVersion = 2u;
inline constexpr uint32_t kHeaderSize = 64u;
inline constexpr uint32_t kEntrySize = 48u;
inline constexpr uint32_t kMaxEntries = 4096u;
inline constexpr uint32_t kMaxBlobBytes = 16u << 20;  // 16 MiB
// Cota practica del fichero completo (L-2): suficiente para entradas reales
// (4096 * blobs pequenos) y evita cargar ficheros de hasta 4 GiB en memoria.
inline constexpr uint32_t kMaxFileBytes = 256u << 20;  // 256 MiB

enum class PsoStage : uint32_t {
    CsFast = 0,
    CsFallback = 1,
    GfxFast = 2,
    GfxFallback = 3,
    AsCs = 4,
    GfxTier0 = 5,
};

inline constexpr bool IsValidStage(uint32_t stage) noexcept {
    return stage <= static_cast<uint32_t>(PsoStage::GfxTier0);
}

// Hito 6.1: subobjetos POD sin punteros del stream grafico que se pueden
// serializar tal cual en gfx_state.bin y reproducir en mesh_warmer.exe para
// generar blobs CachedPSO de GfxFast/GfxFallback sin rechazos del driver.
// Valores numericos tomados de D3D12_PIPELINE_STATE_SUBOBJECT_TYPE (sin exigir
// incluir d3d12.h en esta cabecera autonoma).
inline constexpr bool IsSafePodGfxSubobject(uint32_t subobjType) noexcept {
    switch (subobjType) {
        case 8u:   // BLEND
        case 9u:   // SAMPLE_MASK
        case 10u:  // RASTERIZER
        case 11u:  // DEPTH_STENCIL
        case 13u:  // IB_STRIP_CUT_VALUE
        case 15u:  // RENDER_TARGET_FORMATS
        case 16u:  // DEPTH_STENCIL_FORMAT
        case 17u:  // SAMPLE_DESC
        case 18u:  // NODE_MASK
        case 20u:  // FLAGS
        case 21u:  // DEPTH_STENCIL1
        case 26u:  // DEPTH_STENCIL2
        case 27u:  // RASTERIZER1
        case 28u:  // RASTERIZER2
            return true;
        default:
            return false;
    }
}

// Hito 6.1: aux_hash determinista de 64 bits para entradas GfxFast/GfxFallback.
// Combina el estado POD grafico (gfx_state.bin) y el bytecode PS usado (si hay)
// con FNV-1a 64 + separador de longitud + finalizador SplitMix64.
inline uint64_t ComputeGfxAuxHash(const void* podState, size_t podStateLen,
                                  const void* psBytes, size_t psLen) noexcept {
    constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
    constexpr uint64_t kFnvPrime = 0x00000100000001B3ull;
    auto feed = [&](uint64_t& h, const void* data, size_t len) noexcept {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= kFnvPrime;
        }
    };
    auto feedU64 = [&](uint64_t& h, uint64_t v) noexcept {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (8 * i)) & 0xFFull;
            h *= kFnvPrime;
        }
    };
    uint64_t h = kFnvOffset;
    feedU64(h, static_cast<uint64_t>(podStateLen));
    if (podState && podStateLen > 0) feed(h, podState, podStateLen);
    feedU64(h, static_cast<uint64_t>(psLen));
    if (psBytes && psLen > 0) feed(h, psBytes, psLen);
    // Finalizador SplitMix64
    h += 0x9E3779B97F4A7C15ull;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

// ---------------------------------------------------------------------------
// Structs empaquetados (little-endian, sin padding)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)

struct FileHeader {
    uint32_t magic;           // @0
    uint16_t version;         // @4
    uint16_t header_size;     // @6 (=64)
    uint32_t entry_count;     // @8
    uint32_t entry_size;      // @12 (=48)
    uint64_t adapter_luid;    // @16
    uint64_t driver_version;  // @24
    uint32_t flags;           // @32 (0)
    uint32_t reserved0;       // @36
    uint64_t total_size;      // @40
    uint32_t crc32;           // @48
    uint32_t reserved[3];     // @52
};

struct Entry {
    uint64_t layout_hash;   // @0
    uint32_t bundle_crc32;  // @8
    uint32_t stage;         // @12
    uint32_t blob_offset;   // @16
    uint32_t blob_size;     // @20
    uint32_t blob_crc32;    // @24
    uint32_t reserved0;     // @28
    uint64_t aux_hash;      // @32
    uint32_t reserved[2];   // @40
};

#pragma pack(pop)

static_assert(sizeof(FileHeader) == 64, "FileHeader debe medir 64 bytes");
static_assert(sizeof(Entry) == 48, "Entry debe medir 48 bytes");
static_assert(offsetof(FileHeader, magic) == 0, "header.magic");
static_assert(offsetof(FileHeader, version) == 4, "header.version");
static_assert(offsetof(FileHeader, header_size) == 6, "header.header_size");
static_assert(offsetof(FileHeader, entry_count) == 8, "header.entry_count");
static_assert(offsetof(FileHeader, entry_size) == 12, "header.entry_size");
static_assert(offsetof(FileHeader, adapter_luid) == 16, "header.adapter_luid");
static_assert(offsetof(FileHeader, driver_version) == 24, "header.driver_version");
static_assert(offsetof(FileHeader, flags) == 32, "header.flags");
static_assert(offsetof(FileHeader, reserved0) == 36, "header.reserved0");
static_assert(offsetof(FileHeader, total_size) == 40, "header.total_size");
static_assert(offsetof(FileHeader, crc32) == 48, "header.crc32");
static_assert(offsetof(FileHeader, reserved) == 52, "header.reserved");
static_assert(offsetof(Entry, layout_hash) == 0, "entry.layout_hash");
static_assert(offsetof(Entry, bundle_crc32) == 8, "entry.bundle_crc32");
static_assert(offsetof(Entry, stage) == 12, "entry.stage");
static_assert(offsetof(Entry, blob_offset) == 16, "entry.blob_offset");
static_assert(offsetof(Entry, blob_size) == 20, "entry.blob_size");
static_assert(offsetof(Entry, blob_crc32) == 24, "entry.blob_crc32");
static_assert(offsetof(Entry, reserved0) == 28, "entry.reserved0");
static_assert(offsetof(Entry, aux_hash) == 32, "entry.aux_hash");
static_assert(offsetof(Entry, reserved) == 40, "entry.reserved");

// ---------------------------------------------------------------------------
// CRC-32 IEEE (polinomio reflejado 0xEDB88320, mismo que zlib.crc32)
// ---------------------------------------------------------------------------
namespace detail {

inline constexpr std::array<uint32_t, 256> MakeCrcTable() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}

inline uint32_t Crc32Update(uint32_t state, const void* data, size_t len) noexcept {
    static constexpr std::array<uint32_t, 256> table = MakeCrcTable();
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = state;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c;
}

inline bool SetErr(std::string* err, const char* msg) {
    if (err) *err = msg ? msg : "";
    return false;
}

inline std::wstring MakeTempPathW(const std::wstring& path) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t c = counter.fetch_add(1, std::memory_order_relaxed);
    const uint64_t token =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#if defined(_WIN32) || defined(_WIN64)
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = 0ul;
#endif
    std::wstring out = path;
    out += L".tmp.";
    out += std::to_wstring(pid);
    out += L".";
    out += std::to_wstring(token);
    out += L".";
    out += std::to_wstring(c);
    return out;
}

}  // namespace detail

inline uint32_t Crc32Ieee(const void* data, size_t len) noexcept {
    const uint32_t state = detail::Crc32Update(0xFFFFFFFFu, data, len);
    return state ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// Estructura C++ de conveniencia
// ---------------------------------------------------------------------------
struct PsoCacheEntry {
    uint64_t layout_hash = 0;
    uint32_t bundle_crc32 = 0;
    uint32_t stage = 0;
    uint64_t aux_hash = 0;
    std::vector<uint8_t> blob;
};

// ---------------------------------------------------------------------------
// LoadPsoCache — valida todo el fichero. Nunca lanza.
// No existe -> false con err="open failed" (el caller decide).
// ---------------------------------------------------------------------------
inline bool LoadPsoCache(const std::wstring& path, uint64_t& adapter_luid, uint64_t& driver_version,
                         std::vector<PsoCacheEntry>& entries, std::string* err = nullptr) {
    adapter_luid = 0;
    driver_version = 0;
    entries.clear();
    if (err) {
        try {
            err->clear();
        } catch (...) {
        }
    }
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) return detail::SetErr(err, "open failed");

        in.seekg(0, std::ios::end);
        const std::streamoff endPos = in.tellg();
        if (endPos < 0 || !in) return detail::SetErr(err, "size query failed");
        const uint64_t len = static_cast<uint64_t>(endPos);
        if (len < kHeaderSize) return detail::SetErr(err, "file too small");
        if (len > kMaxFileBytes) return detail::SetErr(err, "file too large");

        in.seekg(0, std::ios::beg);
        std::vector<uint8_t> fileBuf(static_cast<size_t>(len));
        if (!in.read(reinterpret_cast<char*>(fileBuf.data()), static_cast<std::streamsize>(len)))
            return detail::SetErr(err, "body read failed");

        FileHeader h{};
        std::memcpy(&h, fileBuf.data(), sizeof(h));
        if (h.magic != kMagic) return detail::SetErr(err, "bad magic");
        if (h.version != kVersion) return detail::SetErr(err, "unsupported version");
        if (h.header_size != kHeaderSize) return detail::SetErr(err, "bad header_size");
        if (h.entry_size != kEntrySize) return detail::SetErr(err, "bad entry_size");
        if (h.flags != 0u || h.reserved0 != 0u || h.reserved[0] != 0u || h.reserved[1] != 0u ||
            h.reserved[2] != 0u)
            return detail::SetErr(err, "bad header reserved fields");
        if (h.entry_count > kMaxEntries) return detail::SetErr(err, "too many entries");
        if (h.total_size > kMaxFileBytes) return detail::SetErr(err, "file too large");
        if (h.total_size != len) return detail::SetErr(err, "total_size mismatch");
        if ((h.total_size & 7ull) != 0ull) return detail::SetErr(err, "total_size unaligned");

        const uint64_t tableEnd = static_cast<uint64_t>(kHeaderSize) +
                                  static_cast<uint64_t>(h.entry_count) * static_cast<uint64_t>(kEntrySize);
        if (tableEnd > len) return detail::SetErr(err, "entry table out of range");

        // CRC global con el campo crc32 a cero (una sola lectura en RAM).
        uint32_t crcState = 0xFFFFFFFFu;
        {
            uint8_t hdrZero[kHeaderSize];
            std::memcpy(hdrZero, fileBuf.data(), kHeaderSize);
            const size_t crcOff = offsetof(FileHeader, crc32);
            std::memset(hdrZero + crcOff, 0, sizeof(uint32_t));
            crcState = detail::Crc32Update(crcState, hdrZero, kHeaderSize);
            if (len > kHeaderSize) {
                crcState = detail::Crc32Update(crcState, fileBuf.data() + kHeaderSize,
                                               static_cast<size_t>(len - kHeaderSize));
            }
        }
        const uint32_t globalCrc = crcState ^ 0xFFFFFFFFu;
        if (globalCrc != h.crc32) return detail::SetErr(err, "global crc mismatch");

        // Tabla de entradas.
        std::vector<Entry> rawEntries(static_cast<size_t>(h.entry_count));
        if (!rawEntries.empty()) {
            const size_t tableBytes = rawEntries.size() * sizeof(Entry);
            std::memcpy(rawEntries.data(), fileBuf.data() + kHeaderSize, tableBytes);
        }

        for (const Entry& e : rawEntries) {
            if (e.reserved0 != 0u || e.reserved[0] != 0u || e.reserved[1] != 0u)
                return detail::SetErr(err, "bad entry reserved fields");
            if (!IsValidStage(e.stage)) return detail::SetErr(err, "bad stage");
            if (e.blob_size == 0u || e.blob_size > kMaxBlobBytes) return detail::SetErr(err, "bad blob size");
            if ((e.blob_offset & 7u) != 0u) return detail::SetErr(err, "blob offset unaligned");
            if (static_cast<uint64_t>(e.blob_offset) < tableEnd)
                return detail::SetErr(err, "blob overlaps entry table");
            if (static_cast<uint64_t>(e.blob_offset) + static_cast<uint64_t>(e.blob_size) > len)
                return detail::SetErr(err, "blob out of range");
        }

        // Blobs contiguos tras la tabla, alineados a 8 y padding a cero.
        std::vector<size_t> order(rawEntries.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return rawEntries[a].blob_offset < rawEntries[b].blob_offset;
        });
        uint64_t expected = tableEnd;
        for (const size_t idx : order) {
            const Entry& e = rawEntries[idx];
            if (static_cast<uint64_t>(e.blob_offset) != expected)
                return detail::SetErr(err, "blobs not contiguous");
            const uint64_t blobEnd = static_cast<uint64_t>(e.blob_offset) + static_cast<uint64_t>(e.blob_size);
            const uint64_t alignedEnd = (blobEnd + 7ull) & ~7ull;
            if (alignedEnd > len) return detail::SetErr(err, "blob padding out of range");
            for (uint64_t j = blobEnd; j < alignedEnd; ++j) {
                if (fileBuf[static_cast<size_t>(j)] != 0u) return detail::SetErr(err, "padding not zero");
            }
            expected = alignedEnd;
        }
        if (expected != len) return detail::SetErr(err, "trailing bytes after blobs");

        // Extraer y verificar cada blob (se conserva el orden de la tabla).
        std::vector<PsoCacheEntry> out;
        out.reserve(rawEntries.size());
        for (const Entry& e : rawEntries) {
            PsoCacheEntry pe;
            pe.layout_hash = e.layout_hash;
            pe.bundle_crc32 = e.bundle_crc32;
            pe.stage = e.stage;
            pe.aux_hash = e.aux_hash;
            const uint8_t* src = fileBuf.data() + e.blob_offset;
            if (Crc32Ieee(src, static_cast<size_t>(e.blob_size)) != e.blob_crc32)
                return detail::SetErr(err, "blob crc mismatch");
            pe.blob.assign(src, src + static_cast<size_t>(e.blob_size));
            out.push_back(std::move(pe));
        }

        entries = std::move(out);
        adapter_luid = h.adapter_luid;
        driver_version = h.driver_version;
        return true;
    } catch (...) {
        adapter_luid = 0;
        driver_version = 0;
        entries.clear();
        if (err) {
            try {
                *err = "exception";
            } catch (...) {
            }
        }
        return false;
    }
}

// ---------------------------------------------------------------------------
// SavePsoCache — valida, deduplica (ultimo gana), ordena y escribe atomico.
// ---------------------------------------------------------------------------
inline bool SavePsoCache(const std::wstring& path, uint64_t adapter_luid, uint64_t driver_version,
                         std::vector<PsoCacheEntry> entries, std::string* err = nullptr) {
    if (err) {
        try {
            err->clear();
        } catch (...) {
        }
    }
    std::wstring tmpPath;
    try {
        if (entries.size() > kMaxEntries) return detail::SetErr(err, "too many entries");
        for (const PsoCacheEntry& e : entries) {
            if (!IsValidStage(e.stage)) return detail::SetErr(err, "invalid stage");
            if (e.blob.empty()) return detail::SetErr(err, "empty blob");
            if (e.blob.size() > kMaxBlobBytes) return detail::SetErr(err, "blob too large");
        }

        // Clave de deduplicacion y orden determinista:
        // (layout_hash, stage, bundle_crc32, aux_hash). Ultimo gana.
        struct Key {
            uint64_t layout_hash;
            uint32_t stage;
            uint32_t bundle_crc32;
            uint64_t aux_hash;
            bool operator<(const Key& o) const noexcept {
                if (layout_hash != o.layout_hash) return layout_hash < o.layout_hash;
                if (stage != o.stage) return stage < o.stage;
                if (bundle_crc32 != o.bundle_crc32) return bundle_crc32 < o.bundle_crc32;
                return aux_hash < o.aux_hash;
            }
        };
        std::map<Key, PsoCacheEntry> dedup;
        for (PsoCacheEntry& e : entries) {
            Key k{e.layout_hash, e.stage, e.bundle_crc32, e.aux_hash};
            dedup.insert_or_assign(k, std::move(e));
        }
        std::vector<PsoCacheEntry> sorted;
        sorted.reserve(dedup.size());
        for (auto& kv : dedup) sorted.push_back(std::move(kv.second));

        const uint32_t count = static_cast<uint32_t>(sorted.size());
        const uint64_t tableEnd = static_cast<uint64_t>(kHeaderSize) +
                                  static_cast<uint64_t>(count) * static_cast<uint64_t>(kEntrySize);
        uint64_t offset = tableEnd;
        struct BlobMeta {
            uint32_t offset = 0;
            uint32_t size = 0;
            uint32_t crc = 0;
        };
        std::vector<BlobMeta> metas(sorted.size());
        for (size_t i = 0; i < sorted.size(); ++i) {
            const PsoCacheEntry& e = sorted[i];
            const uint64_t sz = e.blob.size();
            if (offset > kMaxFileBytes || offset + sz > kMaxFileBytes)
                return detail::SetErr(err, "file too large");
            metas[i].offset = static_cast<uint32_t>(offset);
            metas[i].size = static_cast<uint32_t>(sz);
            metas[i].crc = Crc32Ieee(e.blob.data(), e.blob.size());
            offset += sz;
            const uint64_t pad = (8ull - (offset & 7ull)) & 7ull;
            offset += pad;
        }
        if (offset > kMaxFileBytes) return detail::SetErr(err, "file too large");
        const uint32_t totalSize = static_cast<uint32_t>(offset);

        FileHeader h{};
        h.magic = kMagic;
        h.version = kVersion;
        h.header_size = static_cast<uint16_t>(kHeaderSize);
        h.entry_count = count;
        h.entry_size = kEntrySize;
        h.adapter_luid = adapter_luid;
        h.driver_version = driver_version;
        h.flags = 0u;
        h.reserved0 = 0u;
        h.total_size = totalSize;
        h.crc32 = 0u;
        h.reserved[0] = h.reserved[1] = h.reserved[2] = 0u;

        std::vector<Entry> raw(count);
        for (size_t i = 0; i < sorted.size(); ++i) {
            Entry& e = raw[i];
            e.layout_hash = sorted[i].layout_hash;
            e.bundle_crc32 = sorted[i].bundle_crc32;
            e.stage = sorted[i].stage;
            e.blob_offset = metas[i].offset;
            e.blob_size = metas[i].size;
            e.blob_crc32 = metas[i].crc;
            e.reserved0 = 0u;
            e.aux_hash = sorted[i].aux_hash;
            e.reserved[0] = e.reserved[1] = 0u;
        }

        const std::filesystem::path target(path);
        if (target.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(target.parent_path(), ec);
            if (ec) return detail::SetErr(err, "create parent directory failed");
        }

        tmpPath = detail::MakeTempPathW(path);
        bool writeOk = true;
        std::string writeErr;
        {
            std::ofstream out(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
            if (!out) {
                writeOk = false;
                writeErr = "open temp failed";
            } else {
                uint32_t crcState = 0xFFFFFFFFu;
                auto writeBytes = [&](const void* data, size_t len) -> bool {
                    if (len == 0) return true;
                    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
                    if (!out.good()) return false;
                    crcState = detail::Crc32Update(crcState, data, len);
                    return true;
                };
                if (!writeBytes(&h, sizeof(h))) {
                    writeOk = false;
                    writeErr = "write header failed";
                }
                if (writeOk && !raw.empty()) {
                    if (!writeBytes(raw.data(), raw.size() * sizeof(Entry))) {
                        writeOk = false;
                        writeErr = "write entries failed";
                    }
                }
                static const uint8_t kZeros[8] = {};
                for (size_t i = 0; writeOk && i < sorted.size(); ++i) {
                    const PsoCacheEntry& e = sorted[i];
                    if (!writeBytes(e.blob.data(), e.blob.size())) {
                        writeOk = false;
                        writeErr = "write blob failed";
                        break;
                    }
                    const uint64_t blobEnd = static_cast<uint64_t>(metas[i].offset) + metas[i].size;
                    const uint64_t pad = (8ull - (blobEnd & 7ull)) & 7ull;
                    if (pad != 0 && !writeBytes(kZeros, static_cast<size_t>(pad))) {
                        writeOk = false;
                        writeErr = "write padding failed";
                        break;
                    }
                }
                if (writeOk) {
                    const uint32_t crc = crcState ^ 0xFFFFFFFFu;
                    out.seekp(static_cast<std::streamoff>(offsetof(FileHeader, crc32)), std::ios::beg);
                    if (!out.good()) {
                        writeOk = false;
                        writeErr = "seek crc failed";
                    } else {
                        out.write(reinterpret_cast<const char*>(&crc), sizeof(crc));
                        if (!out.good()) {
                            writeOk = false;
                            writeErr = "write crc failed";
                        }
                    }
                }
                out.close();
                if (writeOk && !out) {
                    writeOk = false;
                    writeErr = "close temp failed";
                }
            }
        }
        if (!writeOk) {
            std::error_code rmec;
            std::filesystem::remove(std::filesystem::path(tmpPath), rmec);
            tmpPath.clear();
            return detail::SetErr(err, writeErr.empty() ? "write failed" : writeErr.c_str());
        }

        bool moved = false;
#if defined(_WIN32) || defined(_WIN64)
        if (MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) moved = true;
#endif
        if (!moved) {
            std::error_code ec;
            std::filesystem::rename(std::filesystem::path(tmpPath), target, ec);
            if (!ec) moved = true;
        }
        if (!moved) {
            std::error_code rmec;
            std::filesystem::remove(std::filesystem::path(tmpPath), rmec);
            tmpPath.clear();
            return detail::SetErr(err, "atomic replace failed");
        }
        tmpPath.clear();
        return true;
    } catch (...) {
        if (!tmpPath.empty()) {
            std::error_code rmec;
            try {
                std::filesystem::remove(std::filesystem::path(tmpPath), rmec);
            } catch (...) {
            }
        }
        if (err) {
            try {
                *err = "exception";
            } catch (...) {
            }
        }
        return false;
    }
}

// ---------------------------------------------------------------------------
// Busqueda lineal por clave (listas pequenas; O(1) por direccion en el proxy
// se implementa en su tabla hash aparte).
// ---------------------------------------------------------------------------
inline const PsoCacheEntry* FindPsoCacheEntry(const std::vector<PsoCacheEntry>& entries,
                                              uint64_t layout_hash, uint32_t bundle_crc32, uint32_t stage,
                                              uint64_t aux_hash) noexcept {
    for (const PsoCacheEntry& e : entries) {
        if (e.layout_hash == layout_hash && e.bundle_crc32 == bundle_crc32 && e.stage == stage &&
            e.aux_hash == aux_hash) {
            return &e;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Ruta por defecto: si el ultimo componente de cache_root es "translated"
// (case-insensitive) => <padre>\pso_cache.bin; si no => <cache_root>\pso_cache.bin.
// cache_root vacio => L"pso_cache.bin".
// ---------------------------------------------------------------------------
inline std::wstring DefaultPsoCachePath(const std::wstring& cache_root) {
    if (cache_root.empty()) return L"pso_cache.bin";
    std::wstring s = cache_root;
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) {
        if (s.size() == 3 && s[1] == L':') break;  // conservar "C:\"
        s.pop_back();
    }
    const size_t pos = s.find_last_of(L"\\/");
    const std::wstring last = (pos == std::wstring::npos) ? s : s.substr(pos + 1);
    bool isTranslated = last.size() == 10;
    if (isTranslated) {
        static const wchar_t kTranslated[] = L"translated";
        for (size_t i = 0; i < 10; ++i) {
            wchar_t c = last[i];
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            if (c != kTranslated[i]) {
                isTranslated = false;
                break;
            }
        }
    }
    if (!isTranslated) {
        if (s.back() == L'\\' || s.back() == L'/') return s + L"pso_cache.bin";
        return s + L"\\pso_cache.bin";
    }
    if (pos == std::wstring::npos) return L"pso_cache.bin";
    std::wstring parent = (pos == 0) ? s.substr(0, 1) : s.substr(0, pos);
    if (parent.empty()) return L"pso_cache.bin";
    if (parent.back() == L'\\' || parent.back() == L'/') return parent + L"pso_cache.bin";
    return parent + L"\\pso_cache.bin";
}

}  // namespace mh::pso_cache
