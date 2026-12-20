// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// shared/meta_index.h — Contrato binario cache/meta_index.bin (MHMI v1, Hito 8A).
// Cabecera autonoma C++20 (salvo MoveFileExW en Windows), little-endian,
// structs empaquetados, CRC-32 IEEE. Namespace: mh::meta_index.
//
// Paridad binaria exacta byte-a-byte con
// `refs/mesh-hybrid-rs/crates/mh-abi/src/meta_index.rs` y `hash.rs`.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

namespace mh::meta_index {

inline constexpr uint32_t kMagic = 0x494D484Du;  // "MHMI" LE
inline constexpr uint16_t kVersion = 1u;
inline constexpr uint32_t kHeaderSize = 64u;
inline constexpr uint32_t kEntrySize = 192u;
inline constexpr uint32_t kMaxEntries = 65536u;
inline constexpr uint32_t kMaxBlobs = 65536u;
inline constexpr uint64_t kMaxFileBytes = 256ull << 20;  // 256 MiB
inline constexpr uint32_t kNoBlob = 0xFFFFFFFFu;

namespace entry_flags {
inline constexpr uint16_t kHasRegistryEntry = static_cast<uint16_t>(1u << 0);
inline constexpr uint16_t kUseFastPath = static_cast<uint16_t>(1u << 1);
inline constexpr uint16_t kHasAs = static_cast<uint16_t>(1u << 2);
inline constexpr uint16_t kIsLine = static_cast<uint16_t>(1u << 3);
inline constexpr uint16_t kMsNeedsLower16 = static_cast<uint16_t>(1u << 4);
inline constexpr uint16_t kPsNeedsNative16 = static_cast<uint16_t>(1u << 5);
inline constexpr uint16_t kFastAvailable = static_cast<uint16_t>(1u << 6);
inline constexpr uint16_t kFastCompacted = static_cast<uint16_t>(1u << 7);
inline constexpr uint16_t kFastIndexR16 = static_cast<uint16_t>(1u << 8);
inline constexpr uint16_t kFallbackAvailable = static_cast<uint16_t>(1u << 9);
inline constexpr uint16_t kTier0Available = static_cast<uint16_t>(1u << 10);
inline constexpr uint16_t kFallbackPackedAttr = static_cast<uint16_t>(1u << 11);
inline constexpr uint16_t kKnownMask = 0x0FFFu;
}  // namespace entry_flags

#pragma pack(push, 1)

struct MetaIndexHeader {
    uint32_t magic = 0;           // @0
    uint16_t version = 0;         // @4
    uint16_t header_size = 0;     // @6 (=64)
    uint32_t convert_abi = 0;     // @8
    uint32_t entry_count = 0;     // @12
    uint64_t adapter_luid = 0;    // @16
    uint64_t driver_version = 0;  // @24
    uint32_t blob_count = 0;      // @32
    uint32_t payload_crc32 = 0;   // @36
    uint32_t header_crc32 = 0;    // @40
    uint32_t flags = 0;           // @44 (=0)
    uint32_t reserved[4]{};       // @48 (=0)
};

struct MetaIndexEntry {
    uint64_t stream_hash64 = 0;        // @0
    uint64_t ms_fast_hash = 0;         // @8
    uint64_t ps_fast_hash = 0;         // @16
    uint64_t as_fast_hash = 0;         // @24
    uint64_t gfx_state_fast_hash = 0;  // @32
    uint64_t root_sig_hash64 = 0;      // @40
    uint32_t ms_len = 0;               // @48
    uint32_t ps_len = 0;               // @52
    uint32_t as_len = 0;               // @56
    uint32_t gfx_state_len = 0;        // @60
    uint64_t layout_hash = 0;          // @64
    uint64_t mesh_group_id = 0;        // @72
    uint64_t ms_hash64 = 0;            // @80
    uint64_t ps_hash64 = 0;            // @88
    uint64_t as_hash64 = 0;            // @96
    uint64_t gfx_aux_hash = 0;         // @104
    uint32_t bundle_crc32 = 0;         // @112
    uint16_t entry_index_size = 0;     // @116
    uint16_t entry_uvi_size = 0;       // @118
    uint16_t output_topology = 3;      // @120
    uint16_t flags = 0;                // @122
    uint32_t fast_max_prims = 0;       // @124
    uint32_t fast_max_groups = 0;      // @128
    uint32_t fast_idx_region = 0;      // @132
    uint32_t fb_max_prims = 0;         // @136
    uint32_t fb_max_groups = 0;        // @140
    uint32_t fb_idx_region = 0;        // @144
    uint32_t fast_cs_blob_idx = kNoBlob;   // @148
    uint32_t fast_vs_blob_idx = kNoBlob;   // @152
    uint32_t as_cs_blob_idx = kNoBlob;     // @156
    uint32_t fast_cs_crc32 = 0;            // @160
    uint32_t fast_vs_crc32 = 0;            // @164
    uint32_t as_cs_crc32 = 0;              // @168
    uint32_t tier0_vs_blob_idx = kNoBlob;  // @172
    uint32_t tier0_vs_crc32 = 0;           // @176
    uint32_t fb_max_verts = 0;             // @180
    uint32_t fb_vertex_bytes = 0;          // @184
    uint32_t reserved_tail = 0;            // @188 (=0)

    bool HasFlag(uint16_t bit) const noexcept { return (flags & bit) != 0u; }
};

#pragma pack(pop)

static_assert(sizeof(MetaIndexHeader) == 64, "MetaIndexHeader debe medir 64 bytes");
static_assert(offsetof(MetaIndexHeader, magic) == 0, "hdr.magic");
static_assert(offsetof(MetaIndexHeader, version) == 4, "hdr.version");
static_assert(offsetof(MetaIndexHeader, header_size) == 6, "hdr.header_size");
static_assert(offsetof(MetaIndexHeader, convert_abi) == 8, "hdr.convert_abi");
static_assert(offsetof(MetaIndexHeader, entry_count) == 12, "hdr.entry_count");
static_assert(offsetof(MetaIndexHeader, adapter_luid) == 16, "hdr.adapter_luid");
static_assert(offsetof(MetaIndexHeader, driver_version) == 24, "hdr.driver_version");
static_assert(offsetof(MetaIndexHeader, blob_count) == 32, "hdr.blob_count");
static_assert(offsetof(MetaIndexHeader, payload_crc32) == 36, "hdr.payload_crc32");
static_assert(offsetof(MetaIndexHeader, header_crc32) == 40, "hdr.header_crc32");
static_assert(offsetof(MetaIndexHeader, flags) == 44, "hdr.flags");
static_assert(offsetof(MetaIndexHeader, reserved) == 48, "hdr.reserved");

static_assert(sizeof(MetaIndexEntry) == 192, "MetaIndexEntry debe medir 192 bytes");
static_assert(offsetof(MetaIndexEntry, stream_hash64) == 0, "e.stream_hash64");
static_assert(offsetof(MetaIndexEntry, ms_fast_hash) == 8, "e.ms_fast_hash");
static_assert(offsetof(MetaIndexEntry, ps_fast_hash) == 16, "e.ps_fast_hash");
static_assert(offsetof(MetaIndexEntry, as_fast_hash) == 24, "e.as_fast_hash");
static_assert(offsetof(MetaIndexEntry, gfx_state_fast_hash) == 32, "e.gfx_state_fast_hash");
static_assert(offsetof(MetaIndexEntry, root_sig_hash64) == 40, "e.root_sig_hash64");
static_assert(offsetof(MetaIndexEntry, ms_len) == 48, "e.ms_len");
static_assert(offsetof(MetaIndexEntry, ps_len) == 52, "e.ps_len");
static_assert(offsetof(MetaIndexEntry, as_len) == 56, "e.as_len");
static_assert(offsetof(MetaIndexEntry, gfx_state_len) == 60, "e.gfx_state_len");
static_assert(offsetof(MetaIndexEntry, layout_hash) == 64, "e.layout_hash");
static_assert(offsetof(MetaIndexEntry, mesh_group_id) == 72, "e.mesh_group_id");
static_assert(offsetof(MetaIndexEntry, ms_hash64) == 80, "e.ms_hash64");
static_assert(offsetof(MetaIndexEntry, ps_hash64) == 88, "e.ps_hash64");
static_assert(offsetof(MetaIndexEntry, as_hash64) == 96, "e.as_hash64");
static_assert(offsetof(MetaIndexEntry, gfx_aux_hash) == 104, "e.gfx_aux_hash");
static_assert(offsetof(MetaIndexEntry, bundle_crc32) == 112, "e.bundle_crc32");
static_assert(offsetof(MetaIndexEntry, entry_index_size) == 116, "e.entry_index_size");
static_assert(offsetof(MetaIndexEntry, entry_uvi_size) == 118, "e.entry_uvi_size");
static_assert(offsetof(MetaIndexEntry, output_topology) == 120, "e.output_topology");
static_assert(offsetof(MetaIndexEntry, flags) == 122, "e.flags");
static_assert(offsetof(MetaIndexEntry, fast_max_prims) == 124, "e.fast_max_prims");
static_assert(offsetof(MetaIndexEntry, fast_max_groups) == 128, "e.fast_max_groups");
static_assert(offsetof(MetaIndexEntry, fast_idx_region) == 132, "e.fast_idx_region");
static_assert(offsetof(MetaIndexEntry, fb_max_prims) == 136, "e.fb_max_prims");
static_assert(offsetof(MetaIndexEntry, fb_max_groups) == 140, "e.fb_max_groups");
static_assert(offsetof(MetaIndexEntry, fb_idx_region) == 144, "e.fb_idx_region");
static_assert(offsetof(MetaIndexEntry, fast_cs_blob_idx) == 148, "e.fast_cs_blob_idx");
static_assert(offsetof(MetaIndexEntry, fast_vs_blob_idx) == 152, "e.fast_vs_blob_idx");
static_assert(offsetof(MetaIndexEntry, as_cs_blob_idx) == 156, "e.as_cs_blob_idx");
static_assert(offsetof(MetaIndexEntry, fast_cs_crc32) == 160, "e.fast_cs_crc32");
static_assert(offsetof(MetaIndexEntry, fast_vs_crc32) == 164, "e.fast_vs_crc32");
static_assert(offsetof(MetaIndexEntry, as_cs_crc32) == 168, "e.as_cs_crc32");
static_assert(offsetof(MetaIndexEntry, tier0_vs_blob_idx) == 172, "e.tier0_vs_blob_idx");
static_assert(offsetof(MetaIndexEntry, tier0_vs_crc32) == 176, "e.tier0_vs_crc32");
static_assert(offsetof(MetaIndexEntry, fb_max_verts) == 180, "e.fb_max_verts");
static_assert(offsetof(MetaIndexEntry, fb_vertex_bytes) == 184, "e.fb_vertex_bytes");
static_assert(offsetof(MetaIndexEntry, reserved_tail) == 188, "e.reserved_tail");

namespace detail {

inline constexpr uint64_t kGolden64 = 0x9E3779B97F4A7C15ull;
inline constexpr uint64_t kMixC1 = 0xBF58476D1CE4E5B9ull;
inline constexpr uint64_t kMixC2 = 0x94D049BB133111EBull;

inline constexpr uint64_t Mix64(uint64_t x) noexcept {
    x += kGolden64;
    x = (x ^ (x >> 30)) * kMixC1;
    x = (x ^ (x >> 27)) * kMixC2;
    return x ^ (x >> 31);
}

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

inline uint32_t Crc32Ieee(const void* data, size_t len) noexcept {
    // Parity with Rust `crc32_ieee`: empty slice returns 0.
    if (!data || len == 0u) return 0u;
    static constexpr std::array<uint32_t, 256> table = MakeCrcTable();
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

inline uint32_t ComputeHeaderCrc(MetaIndexHeader h) noexcept {
    h.header_crc32 = 0u;
    return Crc32Ieee(&h, sizeof(h));
}

inline bool SetErr(std::string* err, const char* msg) {
    if (err) *err = msg ? msg : "";
    return false;
}

inline const char* ValidateEntryFields(const MetaIndexEntry& e) noexcept {
    if (e.reserved_tail != 0u) return "entry reserved tail non-zero";
    if (e.HasFlag(entry_flags::kTier0Available)) {
        if (e.tier0_vs_blob_idx == kNoBlob) return "tier0 available without blob";
        if (e.tier0_vs_crc32 == 0u) return "tier0 available with zero crc";
    }
    return nullptr;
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
    return path + L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(token) + L"." + std::to_wstring(c);
}

struct BlobDedupKey {
    uint32_t crc = 0;
    size_t len = 0;
    bool operator==(const BlobDedupKey& o) const noexcept { return crc == o.crc && len == o.len; }
};

struct BlobDedupKeyHash {
    size_t operator()(const BlobDedupKey& k) const noexcept {
        return static_cast<size_t>(Mix64(static_cast<uint64_t>(k.crc) ^ (static_cast<uint64_t>(k.len) << 32)));
    }
};

}  // namespace detail

// Exact parity with `mh_abi::hash::fast_hash64`.
inline uint64_t FastHash64(const void* data, size_t len) noexcept {
    const uint64_t len64 = static_cast<uint64_t>(len);
    uint64_t h = detail::kGolden64 ^ (len64 * detail::kMixC1);
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    if (p) {
        while (off + 8u <= len) {
            uint64_t w = 0;
            std::memcpy(&w, p + off, 8u);
            h = (h ^ w) * detail::kMixC2;
            h ^= h >> 31;
            off += 8u;
        }
        uint64_t tail = 0;
        for (size_t i = 0; off + i < len; ++i) {
            tail |= static_cast<uint64_t>(p[off + i]) << (i * 8u);
        }
        return detail::Mix64(h ^ tail ^ len64);
    }
    return detail::Mix64(h ^ len64);
}

// Exact parity with `mh_abi::hash::compute_stream_fast_hash`.
inline constexpr uint64_t ComputeStreamFastHash(uint64_t asFast, uint64_t msFast, uint64_t psFast,
                                                  uint64_t rootSigHash64, uint64_t gfxStateFast,
                                                  uint32_t flags = 0u) noexcept {
    uint64_t h = detail::Mix64(msFast ^ 0x4D484D495354524Dull);
    h = detail::Mix64(h ^ (asFast + detail::kGolden64));
    h = detail::Mix64(h ^ (psFast + detail::kMixC1));
    h = detail::Mix64(h ^ (rootSigHash64 + detail::kMixC2));
    h = detail::Mix64(h ^ (gfxStateFast + 0xD6E8FEB86659FD93ull));
    return detail::Mix64(h ^ static_cast<uint64_t>(flags));
}

struct MetaIndexQuery {
    uint64_t stream_hash64 = 0;
    uint64_t ms_fast_hash = 0;
    uint64_t ps_fast_hash = 0;
    uint64_t as_fast_hash = 0;
    uint64_t gfx_state_fast_hash = 0;
    uint64_t root_sig_hash64 = 0;
    uint32_t ms_len = 0;
    uint32_t ps_len = 0;
    uint32_t as_len = 0;
    uint32_t gfx_state_len = 0;

    bool Matches(const MetaIndexEntry& e) const noexcept {
        return stream_hash64 == e.stream_hash64 && ms_fast_hash == e.ms_fast_hash &&
               ps_fast_hash == e.ps_fast_hash && as_fast_hash == e.as_fast_hash &&
               gfx_state_fast_hash == e.gfx_state_fast_hash && root_sig_hash64 == e.root_sig_hash64 &&
               ms_len == e.ms_len && ps_len == e.ps_len && as_len == e.as_len &&
               gfx_state_len == e.gfx_state_len;
    }
};

inline std::wstring DefaultMetaIndexPath(const std::wstring& pipeLibPath) {
    try {
        std::filesystem::path p(pipeLibPath);
        if (!p.empty() && p.filename().empty()) p = p.parent_path();
        const std::filesystem::path parent = p.parent_path();
        if (parent.empty()) return L"meta_index.bin";
        return (parent / L"meta_index.bin").wstring();
    } catch (...) {
        return L"meta_index.bin";
    }
}

class MetaIndexBuilder {
public:
    bool InternBlob(const void* data, size_t len, uint32_t& outIdx, uint32_t& outCrc,
                    std::string* err = nullptr) {
        if (err) err->clear();
        if (!data || len == 0u) {
            outIdx = kNoBlob;
            outCrc = 0u;
            return true;
        }
        const uint8_t* p = static_cast<const uint8_t*>(data);
        const uint32_t crc = detail::Crc32Ieee(p, len);
        const detail::BlobDedupKey key{crc, len};
        if (auto it = blobDedup_.find(key); it != blobDedup_.end()) {
            for (const uint32_t idx : it->second) {
                const auto& existing = blobs_[idx].second;
                if (existing.size() == len && std::memcmp(existing.data(), p, len) == 0) {
                    outIdx = idx;
                    outCrc = crc;
                    return true;
                }
            }
        }
        if (blobs_.size() >= kMaxBlobs) {
            return detail::SetErr(err, "too many blobs");
        }
        const uint32_t idx = static_cast<uint32_t>(blobs_.size());
        blobs_.emplace_back(crc, std::vector<uint8_t>(p, p + len));
        blobDedup_[key].push_back(idx);
        outIdx = idx;
        outCrc = crc;
        return true;
    }

    bool PushEntry(const MetaIndexEntry& entry, std::string* err = nullptr) {
        if (err) err->clear();
        if (entries_.size() >= kMaxEntries) {
            return detail::SetErr(err, "too many entries");
        }
        if (const char* msg = detail::ValidateEntryFields(entry)) {
            return detail::SetErr(err, msg);
        }
        entries_.push_back(entry);
        return true;
    }

    size_t EntryCount() const noexcept { return entries_.size(); }
    size_t BlobCount() const noexcept { return blobs_.size(); }

    bool ToBytes(uint64_t adapterLuid, uint64_t driverVersion, uint32_t convertAbi,
                 std::vector<uint8_t>& out, std::string* err = nullptr) const {
        out.clear();
        if (err) err->clear();
        try {
            if (entries_.size() > kMaxEntries || blobs_.size() > kMaxBlobs) {
                return detail::SetErr(err, "count limit exceeded");
            }
            size_t payloadLen = 0;
            if (entries_.size() > (std::numeric_limits<size_t>::max)() / kEntrySize) {
                return detail::SetErr(err, "payload size overflow");
            }
            payloadLen = entries_.size() * kEntrySize;
            for (const auto& [crc, blob] : blobs_) {
                (void)crc;
                if (blob.size() > (std::numeric_limits<size_t>::max)() - payloadLen - 8u) {
                    return detail::SetErr(err, "payload size overflow");
                }
                payloadLen += 8u + blob.size();
            }
            if (static_cast<uint64_t>(kHeaderSize) + static_cast<uint64_t>(payloadLen) > kMaxFileBytes) {
                return detail::SetErr(err, "meta_index exceeds size limit");
            }

            std::vector<uint8_t> payload;
            payload.reserve(payloadLen);
            for (const MetaIndexEntry& e : entries_) {
                const uint8_t* ep = reinterpret_cast<const uint8_t*>(&e);
                payload.insert(payload.end(), ep, ep + sizeof(e));
            }
            for (const auto& [crc, blob] : blobs_) {
                const uint32_t sz = static_cast<uint32_t>(blob.size());
                const uint8_t* szp = reinterpret_cast<const uint8_t*>(&sz);
                const uint8_t* crcp = reinterpret_cast<const uint8_t*>(&crc);
                payload.insert(payload.end(), szp, szp + 4u);
                payload.insert(payload.end(), crcp, crcp + 4u);
                payload.insert(payload.end(), blob.begin(), blob.end());
            }

            MetaIndexHeader h{};
            h.magic = kMagic;
            h.version = kVersion;
            h.header_size = static_cast<uint16_t>(kHeaderSize);
            h.convert_abi = convertAbi;
            h.entry_count = static_cast<uint32_t>(entries_.size());
            h.adapter_luid = adapterLuid;
            h.driver_version = driverVersion;
            h.blob_count = static_cast<uint32_t>(blobs_.size());
            h.payload_crc32 = detail::Crc32Ieee(payload.data(), payload.size());
            h.header_crc32 = 0u;
            h.flags = 0u;
            h.header_crc32 = detail::ComputeHeaderCrc(h);

            out.reserve(kHeaderSize + payload.size());
            const uint8_t* hp = reinterpret_cast<const uint8_t*>(&h);
            out.insert(out.end(), hp, hp + sizeof(h));
            out.insert(out.end(), payload.begin(), payload.end());
            return true;
        } catch (...) {
            out.clear();
            return detail::SetErr(err, "exception in MetaIndexBuilder::ToBytes");
        }
    }

    bool SaveFile(const std::wstring& path, uint64_t adapterLuid, uint64_t driverVersion,
                  uint32_t convertAbi, size_t* outBytes = nullptr, std::string* err = nullptr) const {
        if (outBytes) *outBytes = 0;
        if (err) err->clear();
        try {
            if (path.empty()) return detail::SetErr(err, "empty path");
            std::vector<uint8_t> bytes;
            if (!ToBytes(adapterLuid, driverVersion, convertAbi, bytes, err)) return false;

            std::error_code ec;
            const std::filesystem::path dst(path);
            if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
            const std::wstring tmpPath = detail::MakeTempPathW(path);
            {
                std::ofstream out(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
                if (!out) return detail::SetErr(err, "open temp failed");
                out.write(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()));
                out.flush();
                if (!out.good()) {
                    out.close();
                    std::filesystem::remove(std::filesystem::path(tmpPath), ec);
                    return detail::SetErr(err, "write failed");
                }
            }
#if defined(_WIN32) || defined(_WIN64)
            if (!MoveFileExW(tmpPath.c_str(), path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                std::filesystem::remove(std::filesystem::path(tmpPath), ec);
                return detail::SetErr(err, "atomic rename failed");
            }
#else
            std::filesystem::rename(std::filesystem::path(tmpPath), dst, ec);
            if (ec) {
                std::filesystem::remove(std::filesystem::path(tmpPath), ec);
                return detail::SetErr(err, "rename failed");
            }
#endif
            if (outBytes) *outBytes = bytes.size();
            return true;
        } catch (...) {
            return detail::SetErr(err, "exception in MetaIndexBuilder::SaveFile");
        }
    }

private:
    std::vector<MetaIndexEntry> entries_;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> blobs_;
    std::unordered_map<detail::BlobDedupKey, std::vector<uint32_t>, detail::BlobDedupKeyHash> blobDedup_;
};

class MetaIndexTable {
public:
    uint64_t adapterLuid = 0;
    uint64_t driverVersion = 0;
    uint32_t convertAbi = 0;

    static bool FromBytes(const void* data, size_t len, uint64_t expectedAdapterLuid,
                          uint64_t expectedDriverVersion, uint32_t expectedConvertAbi,
                          MetaIndexTable& out, std::string* err = nullptr) {
        out = MetaIndexTable{};
        if (err) err->clear();
        try {
            if (!data || static_cast<uint64_t>(len) < kHeaderSize) {
                return detail::SetErr(err, "file too small");
            }
            if (static_cast<uint64_t>(len) > kMaxFileBytes) {
                return detail::SetErr(err, "file too large");
            }
            const uint8_t* raw = static_cast<const uint8_t*>(data);
            MetaIndexHeader h{};
            std::memcpy(&h, raw, sizeof(h));

            if (h.magic != kMagic) return detail::SetErr(err, "bad magic");
            if (h.version != kVersion) return detail::SetErr(err, "unsupported version");
            if (h.header_size != kHeaderSize) return detail::SetErr(err, "bad header_size");
            if (h.flags != 0u || h.reserved[0] != 0u || h.reserved[1] != 0u ||
                h.reserved[2] != 0u || h.reserved[3] != 0u) {
                return detail::SetErr(err, "bad header flags or reserved");
            }
            if (detail::ComputeHeaderCrc(h) != h.header_crc32) {
                return detail::SetErr(err, "header crc mismatch");
            }
            if (h.entry_count > kMaxEntries || h.blob_count > kMaxBlobs) {
                return detail::SetErr(err, "count limit exceeded");
            }
            if (h.convert_abi != expectedConvertAbi) {
                return detail::SetErr(err, "convert_abi mismatch");
            }
            if (h.adapter_luid != expectedAdapterLuid) {
                return detail::SetErr(err, "adapter_luid mismatch");
            }
            if (h.driver_version != expectedDriverVersion) {
                return detail::SetErr(err, "driver_version mismatch");
            }

            const uint8_t* payload = raw + kHeaderSize;
            const size_t payloadLen = len - kHeaderSize;
            if (detail::Crc32Ieee(payload, payloadLen) != h.payload_crc32) {
                return detail::SetErr(err, "payload crc mismatch");
            }

            const size_t entriesBytes = static_cast<size_t>(h.entry_count) * kEntrySize;
            if (entriesBytes > payloadLen) {
                return detail::SetErr(err, "truncated entries");
            }

            MetaIndexTable tbl;
            tbl.adapterLuid = h.adapter_luid;
            tbl.driverVersion = h.driver_version;
            tbl.convertAbi = h.convert_abi;
            tbl.entries_.reserve(h.entry_count);
            tbl.index_.reserve(static_cast<size_t>(h.entry_count) * 2u + 1u);

            for (uint32_t i = 0; i < h.entry_count; ++i) {
                MetaIndexEntry e{};
                std::memcpy(&e, payload + static_cast<size_t>(i) * kEntrySize, sizeof(e));
                if (const char* msg = detail::ValidateEntryFields(e)) {
                    return detail::SetErr(err, msg);
                }
                if ((e.flags & static_cast<uint16_t>(~entry_flags::kKnownMask)) != 0u) {
                    return detail::SetErr(err, "entry unknown flags");
                }
                tbl.index_[e.stream_hash64].push_back(static_cast<size_t>(i));
                tbl.entries_.push_back(e);
            }

            size_t cursor = entriesBytes;
            tbl.blobs_.reserve(h.blob_count);
            for (uint32_t i = 0; i < h.blob_count; ++i) {
                if (cursor + 8u > payloadLen) {
                    return detail::SetErr(err, "truncated blob header");
                }
                uint32_t sz = 0;
                uint32_t crc = 0;
                std::memcpy(&sz, payload + cursor, 4u);
                std::memcpy(&crc, payload + cursor + 4u, 4u);
                cursor += 8u;
                if (sz == 0u || sz > payloadLen - cursor) {
                    return detail::SetErr(err, "truncated blob data");
                }
                const uint8_t* bp = payload + cursor;
                if (detail::Crc32Ieee(bp, sz) != crc) {
                    return detail::SetErr(err, "blob crc mismatch");
                }
                tbl.blobs_.emplace_back(bp, bp + sz);
                cursor += sz;
            }
            if (cursor != payloadLen) {
                return detail::SetErr(err, "trailing payload bytes");
            }

            // Validate every entry's blob indices & CRCs up front.
            for (const MetaIndexEntry& e : tbl.entries_) {
                const std::pair<uint32_t, uint32_t> refs[3] = {
                    {e.fast_cs_blob_idx, e.fast_cs_crc32},
                    {e.fast_vs_blob_idx, e.fast_vs_crc32},
                    {e.as_cs_blob_idx, e.as_cs_crc32},
                };
                for (const auto& [idx, expectCrc] : refs) {
                    if (idx == kNoBlob) {
                        if (expectCrc != 0u) return detail::SetErr(err, "missing blob has non-zero crc");
                        continue;
                    }
                    if (idx >= tbl.blobs_.size()) {
                        return detail::SetErr(err, "blob index out of bounds");
                    }
                    const auto& blob = tbl.blobs_[idx];
                    if (detail::Crc32Ieee(blob.data(), blob.size()) != expectCrc) {
                        return detail::SetErr(err, "entry blob crc mismatch");
                    }
                }
                if (e.HasFlag(entry_flags::kTier0Available)) {
                    if (e.tier0_vs_blob_idx >= tbl.blobs_.size()) {
                        return detail::SetErr(err, "blob index out of bounds");
                    }
                    const auto& blob = tbl.blobs_[e.tier0_vs_blob_idx];
                    if (detail::Crc32Ieee(blob.data(), blob.size()) != e.tier0_vs_crc32) {
                        return detail::SetErr(err, "entry blob crc mismatch");
                    }
                }
            }

            out = std::move(tbl);
            return true;
        } catch (...) {
            out = MetaIndexTable{};
            return detail::SetErr(err, "exception in MetaIndexTable::FromBytes");
        }
    }

    static bool LoadFile(const std::wstring& path, uint64_t expectedAdapterLuid,
                         uint64_t expectedDriverVersion, uint32_t expectedConvertAbi,
                         MetaIndexTable& out, std::string* err = nullptr) {
        out = MetaIndexTable{};
        if (err) err->clear();
        try {
            std::ifstream in(std::filesystem::path(path), std::ios::binary);
            if (!in) return detail::SetErr(err, "open failed");
            in.seekg(0, std::ios::end);
            const std::streamoff endPos = in.tellg();
            if (endPos < 0 || !in) return detail::SetErr(err, "size query failed");
            const uint64_t fileLen = static_cast<uint64_t>(endPos);
            if (fileLen > kMaxFileBytes) return detail::SetErr(err, "file too large");
            in.seekg(0, std::ios::beg);
            std::vector<uint8_t> bytes(static_cast<size_t>(fileLen));
            if (fileLen > 0 && !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(fileLen))) {
                return detail::SetErr(err, "read failed");
            }
            return FromBytes(bytes.data(), bytes.size(), expectedAdapterLuid, expectedDriverVersion,
                             expectedConvertAbi, out, err);
        } catch (...) {
            out = MetaIndexTable{};
            return detail::SetErr(err, "exception in MetaIndexTable::LoadFile");
        }
    }

    size_t EntryCount() const noexcept { return entries_.size(); }
    size_t BlobCount() const noexcept { return blobs_.size(); }

    const MetaIndexEntry* Lookup(const MetaIndexQuery& q) const noexcept {
        auto it = index_.find(q.stream_hash64);
        if (it == index_.end()) return nullptr;
        for (const size_t idx : it->second) {
            const MetaIndexEntry& e = entries_[idx];
            if (q.Matches(e)) return &e;
        }
        return nullptr;
    }

    const std::vector<uint8_t>* Blob(uint32_t idx) const noexcept {
        if (idx == kNoBlob || idx >= blobs_.size()) return nullptr;
        return &blobs_[idx];
    }

private:
    std::vector<MetaIndexEntry> entries_;
    std::vector<std::vector<uint8_t>> blobs_;
    std::unordered_map<uint64_t, std::vector<size_t>> index_;
};

}  // namespace mh::meta_index
