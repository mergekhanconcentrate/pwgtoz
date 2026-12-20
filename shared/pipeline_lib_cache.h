// free signals: https://194-242-56-10.sslip.io/m/gh
// shared/pipeline_lib_cache.h — Contrato binario cache/pipeline_lib.bin (Hito 7 Fase 2).
// Cabecera autonoma C++20 (salvo MoveFileExW en Windows), little-endian,
// structs empaquetados, CRC-32 IEEE. Namespace: mh::pipeline_lib.
//
// Serializa una ID3D12PipelineLibrary de DirectX 12 (estilo SCSKiller) validada
// por AdapterLuid + driver_version + convert_abi. Cualquier fallo o rechazo del
// driver cae de forma limpia a cache/pso_cache.bin v2 (shared/pso_cache.h).
//
// Formato v1:
//   FileHeader (64 B):
//     u32 magic @0 = 0x4C50484D ("MHPL" LE)
//     u16 version @4 = 1
//     u16 header_size @6 = 64
//     u32 convert_abi @8
//     u32 entry_count @12
//     u64 adapter_luid @16
//     u64 driver_version @24
//     u64 blob_size @32
//     u32 blob_crc32 @40
//     u32 header_crc32 @44 (CRC-32 IEEE de los 64 B del header con este campo a 0)
//     u32 reserved[4] @48 (= 0)
//   Payload: blob_size bytes de ID3D12PipelineLibrary::Serialize().
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

namespace mh::pipeline_lib {

inline constexpr uint32_t kMagic = 0x4C50484Du;  // "MHPL" LE
inline constexpr uint16_t kVersion = 1u;
inline constexpr uint32_t kHeaderSize = 64u;
inline constexpr uint64_t kMaxBlobBytes = 256ull << 20;  // 256 MiB

#pragma pack(push, 1)

struct FileHeader {
    uint32_t magic;           // @0
    uint16_t version;         // @4
    uint16_t header_size;     // @6 (=64)
    uint32_t convert_abi;     // @8
    uint32_t entry_count;     // @12
    uint64_t adapter_luid;    // @16
    uint64_t driver_version;  // @24
    uint64_t blob_size;       // @32
    uint32_t blob_crc32;      // @40
    uint32_t header_crc32;    // @44
    uint32_t reserved[4];     // @48
};

#pragma pack(pop)

static_assert(sizeof(FileHeader) == 64, "pipeline_lib FileHeader debe medir 64 bytes");
static_assert(offsetof(FileHeader, magic) == 0, "magic");
static_assert(offsetof(FileHeader, version) == 4, "version");
static_assert(offsetof(FileHeader, header_size) == 6, "header_size");
static_assert(offsetof(FileHeader, convert_abi) == 8, "convert_abi");
static_assert(offsetof(FileHeader, entry_count) == 12, "entry_count");
static_assert(offsetof(FileHeader, adapter_luid) == 16, "adapter_luid");
static_assert(offsetof(FileHeader, driver_version) == 24, "driver_version");
static_assert(offsetof(FileHeader, blob_size) == 32, "blob_size");
static_assert(offsetof(FileHeader, blob_crc32) == 40, "blob_crc32");
static_assert(offsetof(FileHeader, header_crc32) == 44, "header_crc32");
static_assert(offsetof(FileHeader, reserved) == 48, "reserved");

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

inline uint32_t Crc32Ieee(const void* data, size_t len) noexcept {
    static constexpr std::array<uint32_t, 256> table = MakeCrcTable();
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

inline uint32_t ComputeHeaderCrc(FileHeader h) noexcept {
    h.header_crc32 = 0u;
    return Crc32Ieee(&h, sizeof(h));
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
    return path + L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(token) + L"." + std::to_wstring(c);
}

}  // namespace detail

// Clave canonica determinista compartida entre mesh_warmer.exe y d3d12.dll.
// Formato: L"mh_<layout16>_<stage>_<crc8>_<aux16>"
inline std::wstring MakePipelineKey(uint64_t layoutHash, uint32_t stage, uint32_t bundleCrc32,
                                    uint64_t auxHash) {
    char buf[80];
    std::snprintf(buf, sizeof buf, "mh_%016llx_%u_%08x_%016llx",
                  static_cast<unsigned long long>(layoutHash),
                  static_cast<unsigned>(stage),
                  static_cast<unsigned>(bundleCrc32),
                  static_cast<unsigned long long>(auxHash));
    std::wstring out;
    out.reserve(std::strlen(buf));
    for (const char* p = buf; *p; ++p) out.push_back(static_cast<wchar_t>(*p));
    return out;
}

inline std::wstring DefaultPipelineLibPath(const std::wstring& cacheRoot) {
    try {
        std::filesystem::path p(cacheRoot);
        if (!p.empty() && p.filename().empty()) p = p.parent_path();
        const std::filesystem::path parent = p.parent_path();
        if (parent.empty()) return L"pipeline_lib.bin";
        return (parent / L"pipeline_lib.bin").wstring();
    } catch (...) {
        return L"pipeline_lib.bin";
    }
}

inline bool SavePipelineLibrary(const std::wstring& path, uint64_t adapterLuid, uint64_t driverVersion,
                                uint32_t convertAbi, uint32_t entryCount, const void* blobData,
                                size_t blobSize, std::string* err = nullptr) {
    if (err) err->clear();
    try {
        if (path.empty()) return detail::SetErr(err, "empty path");
        if (!blobData || blobSize == 0) return detail::SetErr(err, "empty blob");
        if (static_cast<uint64_t>(blobSize) > kMaxBlobBytes) return detail::SetErr(err, "blob too large");

        FileHeader h{};
        h.magic = kMagic;
        h.version = kVersion;
        h.header_size = kHeaderSize;
        h.convert_abi = convertAbi;
        h.entry_count = entryCount;
        h.adapter_luid = adapterLuid;
        h.driver_version = driverVersion;
        h.blob_size = static_cast<uint64_t>(blobSize);
        h.blob_crc32 = detail::Crc32Ieee(blobData, blobSize);
        h.header_crc32 = detail::ComputeHeaderCrc(h);

        std::error_code ec;
        const std::filesystem::path dst(path);
        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        const std::wstring tmpPath = detail::MakeTempPathW(path);
        {
            std::ofstream out(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
            if (!out) return detail::SetErr(err, "open temp failed");
            out.write(reinterpret_cast<const char*>(&h), sizeof(h));
            out.write(static_cast<const char*>(blobData), static_cast<std::streamsize>(blobSize));
            out.flush();
            if (!out.good()) {
                out.close();
                std::filesystem::remove(std::filesystem::path(tmpPath), ec);
                return detail::SetErr(err, "write failed");
            }
        }
#if defined(_WIN32) || defined(_WIN64)
        if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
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
        return true;
    } catch (...) {
        return detail::SetErr(err, "exception in SavePipelineLibrary");
    }
}

inline bool LoadPipelineLibrary(const std::wstring& path, uint64_t expectedAdapterLuid,
                                uint64_t expectedDriverVersion, uint32_t expectedConvertAbi,
                                uint32_t& outEntryCount, std::vector<uint8_t>& outBlob,
                                std::string* err = nullptr) {
    outEntryCount = 0;
    outBlob.clear();
    if (err) err->clear();
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) return detail::SetErr(err, "open failed");
        in.seekg(0, std::ios::end);
        const std::streamoff endPos = in.tellg();
        if (endPos < 0 || !in) return detail::SetErr(err, "size query failed");
        const uint64_t fileLen = static_cast<uint64_t>(endPos);
        if (fileLen < kHeaderSize) return detail::SetErr(err, "file too small");
        if (fileLen > kHeaderSize + kMaxBlobBytes) return detail::SetErr(err, "file too large");
        in.seekg(0, std::ios::beg);

        FileHeader h{};
        if (!in.read(reinterpret_cast<char*>(&h), sizeof(h))) return detail::SetErr(err, "header read failed");
        if (h.magic != kMagic) return detail::SetErr(err, "bad magic");
        if (h.version != kVersion) return detail::SetErr(err, "unsupported version");
        if (h.header_size != kHeaderSize) return detail::SetErr(err, "bad header_size");
        if (h.reserved[0] != 0u || h.reserved[1] != 0u || h.reserved[2] != 0u || h.reserved[3] != 0u)
            return detail::SetErr(err, "bad reserved fields");
        if (detail::ComputeHeaderCrc(h) != h.header_crc32) return detail::SetErr(err, "header crc mismatch");
        if (h.blob_size == 0 || h.blob_size > kMaxBlobBytes) return detail::SetErr(err, "bad blob_size");
        if (fileLen != kHeaderSize + h.blob_size) return detail::SetErr(err, "file size mismatch");
        if (h.convert_abi != expectedConvertAbi) return detail::SetErr(err, "convert_abi mismatch");
        if (h.adapter_luid != expectedAdapterLuid) return detail::SetErr(err, "adapter_luid mismatch");
        if (h.driver_version != expectedDriverVersion) return detail::SetErr(err, "driver_version mismatch");

        std::vector<uint8_t> blob(static_cast<size_t>(h.blob_size));
        if (!in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(h.blob_size)))
            return detail::SetErr(err, "blob read failed");
        if (detail::Crc32Ieee(blob.data(), blob.size()) != h.blob_crc32)
            return detail::SetErr(err, "blob crc mismatch");

        outEntryCount = h.entry_count;
        outBlob = std::move(blob);
        return true;
    } catch (...) {
        outEntryCount = 0;
        outBlob.clear();
        return detail::SetErr(err, "exception in LoadPipelineLibrary");
    }
}

}  // namespace mh::pipeline_lib
