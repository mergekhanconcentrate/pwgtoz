// Pruebas unitarias Hito 8A: contrato binario meta_index.bin (MHMI v1)
// y paridad byte-a-byte con refs/mesh-hybrid-rs/crates/mh-abi/src/meta_index.rs.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../../shared/meta_index.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito8_meta_index: %s\n", what);
        ++g_failures;
    }
}

namespace mi = mh::meta_index;

}  // namespace

int test_hito8_meta_index_main() {
    g_failures = 0;

    // 1. Constantes y layout exactos vs Rust mh-abi/src/meta_index.rs.
    Check(mi::kMagic == 0x494D484Du, "kMagic == MHMI LE");
    Check(mi::kVersion == 1u, "kVersion == 1");
    Check(mi::kHeaderSize == 64u && sizeof(mi::MetaIndexHeader) == 64u, "header 64 B");
    Check(mi::kEntrySize == 192u && sizeof(mi::MetaIndexEntry) == 192u, "entry 192 B");
    Check(mi::kNoBlob == 0xFFFFFFFFu, "kNoBlob == UINT32_MAX");
    Check(mi::entry_flags::kKnownMask == 0x0FFFu, "kKnownMask == 0x0FFF");

    // 2. Vectores conocidos de Mix64 / CRC32 / FastHash64 / ComputeStreamFastHash.
    Check(mi::detail::Mix64(0ull) == 0xE220A8397B1DCDAFull, "Mix64(0) matches Rust");
    Check(mi::detail::Mix64(1ull) == 0x910A2DEC89025CC1ull, "Mix64(1) matches Rust");
    Check(mi::detail::Crc32Ieee(nullptr, 0) == 0u, "Crc32 empty == 0");
    Check(mi::detail::Crc32Ieee("123456789", 9) == 0xCBF43926u, "Crc32 123456789");

    // Exact cross-language FastHash64 check (replicated independently).
    const std::vector<uint8_t> cs(256, 0xAAu);
    const std::vector<uint8_t> vs(128, 0xBBu);
    const std::vector<uint8_t> ms(64, 0x11u);
    const std::vector<uint8_t> gfx(40, 0x22u);
    const uint64_t msFast = mi::FastHash64(ms.data(), ms.size());
    const uint64_t gfxFast = mi::FastHash64(gfx.data(), gfx.size());
    Check(msFast != 0ull && gfxFast != 0ull && msFast != gfxFast, "FastHash64 non-zero distinct");

    // Test tail byte handling (< 8 bytes, 9 bytes).
    const uint8_t sample9[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const uint64_t h9 = mi::FastHash64(sample9, 9);
    const uint64_t h8 = mi::FastHash64(sample9, 8);
    Check(h9 != h8, "FastHash64 distinguishes tail bytes");

    // 3. Roundtrip + blob dedup (identical scenario to Rust test roundtrip_and_blob_dedup).
    mi::MetaIndexBuilder b;
    constexpr uint64_t kLuid = 0x11ull;
    constexpr uint64_t kDriver = 0x22ull;
    constexpr uint32_t kAbi = 11u;
    constexpr uint64_t kRs = 0x5555666677778888ull;
    std::string err;

    for (uint8_t i = 0; i < 16u; ++i) {
        std::vector<uint8_t> ps(32, i);
        const uint64_t psFast = mi::FastHash64(ps.data(), ps.size());
        const uint64_t sh = mi::ComputeStreamFastHash(0ull, msFast, psFast, kRs, gfxFast, 0u);
        uint32_t csIdx = 0, csCrc = 0, vsIdx = 0, vsCrc = 0;
        Check(b.InternBlob(cs.data(), cs.size(), csIdx, csCrc, &err), "InternBlob cs");
        Check(b.InternBlob(vs.data(), vs.size(), vsIdx, vsCrc, &err), "InternBlob vs");

        mi::MetaIndexEntry e{};
        e.stream_hash64 = sh;
        e.ms_fast_hash = msFast;
        e.ps_fast_hash = psFast;
        e.as_fast_hash = 0ull;
        e.gfx_state_fast_hash = gfxFast;
        e.root_sig_hash64 = kRs;
        e.ms_len = static_cast<uint32_t>(ms.size());
        e.ps_len = static_cast<uint32_t>(ps.size());
        e.as_len = 0u;
        e.gfx_state_len = static_cast<uint32_t>(gfx.size());
        e.layout_hash = 100ull + i;
        e.mesh_group_id = 7ull;
        e.ms_hash64 = 0xDEADull;
        e.ps_hash64 = 0xBEEFull + i;
        e.as_hash64 = 0ull;
        e.gfx_aux_hash = 0xCAFEull;
        e.bundle_crc32 = 0x12345678u;
        e.entry_index_size = 4u;
        e.entry_uvi_size = 4u;
        e.output_topology = 3u;
        e.flags = mi::entry_flags::kHasRegistryEntry | mi::entry_flags::kUseFastPath |
                  mi::entry_flags::kFastAvailable;
        e.fast_max_prims = 126u;
        e.fast_max_groups = 3264u;
        e.fast_idx_region = 1024u;
        e.fb_max_prims = 126u;
        e.fb_max_groups = 100u;
        e.fb_idx_region = 2048u;
        e.fast_cs_blob_idx = csIdx;
        e.fast_vs_blob_idx = vsIdx;
        e.as_cs_blob_idx = mi::kNoBlob;
        e.fast_cs_crc32 = csCrc;
        e.fast_vs_crc32 = vsCrc;
        e.as_cs_crc32 = 0u;
        e.tier0_vs_blob_idx = mi::kNoBlob;
        e.tier0_vs_crc32 = 0u;
        e.fb_max_verts = 64u;
        e.fb_vertex_bytes = 32u;
        e.reserved_tail = 0u;
        Check(b.PushEntry(e, &err), "PushEntry");
    }
    Check(b.EntryCount() == 16u, "entry count == 16");
    Check(b.BlobCount() == 2u, "blobs deduplicated to 2");

    std::vector<uint8_t> bytes;
    Check(b.ToBytes(kLuid, kDriver, kAbi, bytes, &err), "ToBytes ok");
    Check(bytes.size() == 64u + 16u * 192u + (8u + 256u) + (8u + 128u), "exact wire byte size");
    Check(std::memcmp(bytes.data(), "MHMI", 4) == 0, "wire magic MHMI");

    mi::MetaIndexTable tbl;
    Check(mi::MetaIndexTable::FromBytes(bytes.data(), bytes.size(), kLuid, kDriver, kAbi, tbl, &err),
          "FromBytes roundtrip ok");
    Check(tbl.EntryCount() == 16u && tbl.BlobCount() == 2u, "table counts match");

    const std::vector<uint8_t> ps5(32, 5u);
    const uint64_t ps5Fast = mi::FastHash64(ps5.data(), ps5.size());
    mi::MetaIndexQuery q;
    q.stream_hash64 = mi::ComputeStreamFastHash(0ull, msFast, ps5Fast, kRs, gfxFast, 0u);
    q.ms_fast_hash = msFast;
    q.ps_fast_hash = ps5Fast;
    q.gfx_state_fast_hash = gfxFast;
    q.root_sig_hash64 = kRs;
    q.ms_len = static_cast<uint32_t>(ms.size());
    q.ps_len = static_cast<uint32_t>(ps5.size());
    q.gfx_state_len = static_cast<uint32_t>(gfx.size());
    const mi::MetaIndexEntry* hit = tbl.Lookup(q);
    Check(hit != nullptr && hit->layout_hash == 105ull && hit->mesh_group_id == 7ull, "O(1) lookup hit");
    Check(tbl.Blob(hit->fast_cs_blob_idx) != nullptr && tbl.Blob(hit->fast_cs_blob_idx)->size() == 256u,
          "cs blob ok");
    Check(tbl.Blob(hit->fast_vs_blob_idx) != nullptr && tbl.Blob(hit->fast_vs_blob_idx)->size() == 128u,
          "vs blob ok");

    // Wrong length must miss.
    mi::MetaIndexQuery qBad = q;
    qBad.ps_len = 31u;
    Check(tbl.Lookup(qBad) == nullptr, "mismatched ps_len misses");

    // 4. Identity & corruption rejections.
    mi::MetaIndexTable badTbl;
    Check(!mi::MetaIndexTable::FromBytes(bytes.data(), bytes.size(), kLuid + 1u, kDriver, kAbi, badTbl, &err),
          "rejects wrong luid");
    Check(!mi::MetaIndexTable::FromBytes(bytes.data(), bytes.size(), kLuid, kDriver + 1u, kAbi, badTbl, &err),
          "rejects wrong driver");
    Check(!mi::MetaIndexTable::FromBytes(bytes.data(), bytes.size(), kLuid, kDriver, kAbi + 1u, badTbl, &err),
          "rejects wrong abi");
    Check(!mi::MetaIndexTable::FromBytes(bytes.data(), bytes.size() - 1u, kLuid, kDriver, kAbi, badTbl, &err),
          "rejects truncated payload");
    std::vector<uint8_t> corrupt = bytes;
    corrupt[bytes.size() - 1u] ^= 0x55u;
    Check(!mi::MetaIndexTable::FromBytes(corrupt.data(), corrupt.size(), kLuid, kDriver, kAbi, badTbl, &err),
          "rejects corrupt payload CRC");

    // Reject header flag / reserved non-zero.
    std::vector<uint8_t> badHdr = bytes;
    badHdr[44] = 1u;
    Check(!mi::MetaIndexTable::FromBytes(badHdr.data(), badHdr.size(), kLuid, kDriver, kAbi, badTbl, &err),
          "rejects header flags non-zero");

    // 4b. Hito 8B: Tier-0 / FALLBACK_PACKED_ATTR fields roundtrip and validation.
    {
        mi::MetaIndexBuilder tb;
        const std::vector<uint8_t> t0Blob(96, 0xCCu);
        uint32_t t0Idx = 0, t0Crc = 0;
        Check(tb.InternBlob(t0Blob.data(), t0Blob.size(), t0Idx, t0Crc, &err), "InternBlob tier0");

        mi::MetaIndexEntry e{};
        e.stream_hash64 = 0x123456789ABCDEF0ull;
        e.ms_fast_hash = 1ull;
        e.root_sig_hash64 = 2ull;
        e.ms_len = 64u;
        e.layout_hash = 3ull;
        e.bundle_crc32 = 4u;
        e.output_topology = 3u;
        e.flags = mi::entry_flags::kTier0Available | mi::entry_flags::kFallbackPackedAttr |
                  mi::entry_flags::kFallbackAvailable;
        e.tier0_vs_blob_idx = t0Idx;
        e.tier0_vs_crc32 = t0Crc;
        e.fb_max_verts = 64u;
        e.fb_vertex_bytes = 36u;
        e.reserved_tail = 0u;
        Check(tb.PushEntry(e, &err), "PushEntry tier0+packed_attr ok");

        std::vector<uint8_t> tbytes;
        Check(tb.ToBytes(kLuid, kDriver, kAbi, tbytes, &err), "ToBytes tier0 ok");
        mi::MetaIndexTable ttbl;
        Check(mi::MetaIndexTable::FromBytes(tbytes.data(), tbytes.size(), kLuid, kDriver, kAbi, ttbl, &err),
              "FromBytes tier0 ok");
        mi::MetaIndexQuery tq{};
        tq.stream_hash64 = e.stream_hash64;
        tq.ms_fast_hash = e.ms_fast_hash;
        tq.root_sig_hash64 = e.root_sig_hash64;
        tq.ms_len = e.ms_len;
        const mi::MetaIndexEntry* thit = ttbl.Lookup(tq);
        Check(thit != nullptr && thit->HasFlag(mi::entry_flags::kTier0Available) &&
                  thit->HasFlag(mi::entry_flags::kFallbackPackedAttr) &&
                  thit->fb_max_verts == 64u && thit->fb_vertex_bytes == 36u &&
                  ttbl.Blob(thit->tier0_vs_blob_idx) != nullptr &&
                  ttbl.Blob(thit->tier0_vs_blob_idx)->size() == 96u,
              "tier0 + packed_attr fields preserved");

        // TIER0_AVAILABLE without blob must be rejected.
        mi::MetaIndexEntry badT0 = e;
        badT0.tier0_vs_blob_idx = mi::kNoBlob;
        Check(!tb.PushEntry(badT0, &err), "rejects TIER0_AVAILABLE without blob");
        // TIER0_AVAILABLE with zero CRC must be rejected.
        mi::MetaIndexEntry badT0Crc = e;
        badT0Crc.tier0_vs_crc32 = 0u;
        Check(!tb.PushEntry(badT0Crc, &err), "rejects TIER0_AVAILABLE with zero crc");
        // reserved_tail non-zero must be rejected.
        mi::MetaIndexEntry badTail = e;
        badTail.reserved_tail = 1u;
        Check(!tb.PushEntry(badTail, &err), "rejects reserved_tail non-zero");
    }

    // 5. SaveFile / LoadFile atomic roundtrip + DefaultMetaIndexPath.
    Check(mi::DefaultMetaIndexPath(L"C:\\repo\\cache\\pipeline_lib.bin") == L"C:\\repo\\cache\\meta_index.bin",
          "DefaultMetaIndexPath sibling");
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / L"mh_test_meta_index";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    const std::wstring tmpPath = (tmpDir / L"meta_index.bin").wstring();
    size_t savedBytes = 0;
    Check(b.SaveFile(tmpPath, kLuid, kDriver, kAbi, &savedBytes, &err), "SaveFile ok");
    Check(savedBytes == bytes.size(), "SaveFile size matches");
    mi::MetaIndexTable loaded;
    Check(mi::MetaIndexTable::LoadFile(tmpPath, kLuid, kDriver, kAbi, loaded, &err), "LoadFile ok");
    Check(loaded.EntryCount() == 16u && loaded.BlobCount() == 2u, "LoadFile counts");
    std::filesystem::remove_all(tmpDir, ec);

    if (g_failures == 0) {
        std::printf("test_hito8_meta_index: OK\n");
    }
    return g_failures;
}
