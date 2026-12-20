// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// tools/dxil/selftest.cpp — prueba manual de mesh_dxil (no se compila por
// CMake; ver tools/dxil/README.md). Uso:
//   cl ... selftest.cpp <obj mesh_dxil> /Fe selftest.exe
//   selftest.exe <dir con ms.cso y ps.cso>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "dxil_converter.h"
#include "dxc_com.h"
#include "llvm_ir.h"

using namespace mh::dxil;

static std::vector<uint8_t> ReadAll(const char* path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    std::streamoff sz = in.tellg();
    std::vector<uint8_t> v(static_cast<size_t>(sz));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(v.data()), sz);
    return v;
}

static bool Contains(const std::string& s, const char* needle) {
    return s.find(needle) != std::string::npos;
}

// L-4 (Hito 5B): patron canonico DXIL de AtomicBinOp:
//   call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle <h>, i32 0, i32 <offset>, ...)
// El 2o i32 tras el handle es atomicOp (0 = Add) y el 3o es el offset.
// Se rechaza explicitamente la forma intercambiada (atomicOp = %ssa, offset = 0).
static bool HasCanonicalAtomicAdd(const std::string& ll) {
    const char* kCall = "call i32 @dx.op.atomicBinOp.i32(i32 78, ";
    const char* kHandle = "%dx.types.Handle ";
    const char* kOpZeroOffset = ", i32 0, i32 ";
    bool found = false;
    size_t pos = 0;
    while ((pos = ll.find(kCall, pos)) != std::string::npos) {
        const size_t lineEnd = ll.find('\n', pos);
        const std::string line = ll.substr(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
        pos += std::strlen(kCall);
        const size_t hp = line.find(kHandle);
        if (hp == std::string::npos) continue;
        size_t afterHandle = line.find(',', hp + std::strlen(kHandle));
        if (afterHandle == std::string::npos) continue;
        const std::string ops = line.substr(afterHandle);
        if (ops.rfind(kOpZeroOffset, 0) != 0) continue;
        const size_t offStart = std::strlen(kOpZeroOffset);
        const size_t offEnd = ops.find(',', offStart);
        const std::string off =
            offEnd == std::string::npos ? ops.substr(offStart) : ops.substr(offStart, offEnd - offStart);
        if (off.empty()) continue;
        // El offset debe ser SSA (%...) o literal; nunca vacio ni "undef".
        if (off.find("undef") != std::string::npos) continue;
        if (off[0] != '%' && !(off[0] >= '0' && off[0] <= '9')) continue;
        found = true;
    }
    return found;
}

static bool HasCanonicalWaveOps(const std::string& ll) {
    return Contains(ll, "call i32 @dx.op.waveAllOp(i32 135, i1 true)") &&
           Contains(ll, "call i32 @dx.op.wavePrefixOp(i32 136, i1 true)") &&
           Contains(ll, "call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 ");
}

static bool HasCanonicalRawStoreI16(const std::string& ll) {
    const char* kCall = "call void @dx.op.rawBufferStore.i16(i32 140, %dx.types.Handle ";
    bool found = false;
    size_t pos = 0;
    while ((pos = ll.find(kCall, pos)) != std::string::npos) {
        const size_t lineEnd = ll.find('\n', pos);
        const std::string line = ll.substr(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
        pos += std::strlen(kCall);
        if (line.find(", i32 undef, i16 ") != std::string::npos &&
            line.find("i8 7, i32 2)") != std::string::npos)
            found = true;
    }
    return found;
}

static std::string TrimToken(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Hito 5B render fix: los indices i16 escrita por el CS compacted deben ser
// trunc i32 (add v, %emu.gv) to i16 (indice global g*max_verts+v), no v solo.
// Hito 5B render fix: los argumentos por grupo deben escribir
// BaseVertexLocation = 0 (value3), manteniendo InstanceCount=1 y StartIndex.
static bool HasZeroBaseVertexArgs(const std::string& ll) {
    const char* kCall = "call void @dx.op.rawBufferStore.i32(";
    size_t pos = 0;
    while ((pos = ll.find(kCall, pos)) != std::string::npos) {
        const size_t lineEnd = ll.find('\n', pos);
        const std::string line = ll.substr(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
        pos += std::strlen(kCall);
        if (line.find("i8 15, i32 4)") != std::string::npos &&
            line.find(", i32 0, i32 1, i32 ") != std::string::npos &&
            line.find(", i32 0, i8 15, i32 4)") != std::string::npos)
            return true;
    }
    return false;
}

static bool HasGlobalVertexI16Stores(const std::string& ll) {
    std::vector<std::string> addGvNames;
    std::vector<std::string> truncNames;
    size_t pos = 0;
    while (pos <= ll.size()) {
        const size_t nl = ll.find('\n', pos);
        const std::string line = ll.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? ll.size() + 1 : nl + 1;
        const std::string t = TrimToken(line);
        const size_t eq = t.find(" = ");
        if (eq == std::string::npos || eq == 0 || t[0] != '%') continue;
        const std::string lhs = t.substr(0, eq);
        const std::string rhs = t.substr(eq + 3);
        if (rhs.rfind("add i32 ", 0) == 0 && rhs.find(", %emu.gv") != std::string::npos)
            addGvNames.push_back(lhs);
        else if (rhs.rfind("trunc i32 ", 0) == 0) {
            const size_t to = rhs.find(" to i16");
            if (to != std::string::npos) {
                const std::string src = TrimToken(rhs.substr(10, to - 10));
                if (std::find(addGvNames.begin(), addGvNames.end(), src) != addGvNames.end())
                    truncNames.push_back(lhs);
            }
        }
    }
    const char* kCall = "call void @dx.op.rawBufferStore.i16(";
    bool found = false;
    pos = 0;
    while ((pos = ll.find(kCall, pos)) != std::string::npos) {
        const size_t lineEnd = ll.find('\n', pos);
        const std::string line = ll.substr(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
        pos += std::strlen(kCall);
        const std::string marker = ", i32 undef, i16 ";
        const size_t m = line.find(marker);
        if (m == std::string::npos) continue;
        const size_t end = line.find(", i16 undef", m);
        if (end == std::string::npos) continue;
        const std::string vals = line.substr(m + marker.size(), end - (m + marker.size()));
        bool allOk = true;
        int count = 0;
        size_t vp = 0;
        while (vp <= vals.size()) {
            const size_t comma = vals.find(", i16 ", vp);
            const std::string tok = TrimToken(vals.substr(vp, comma == std::string::npos ? std::string::npos
                                                                                       : comma - vp));
            if (!tok.empty()) {
                ++count;
                if (std::find(truncNames.begin(), truncNames.end(), tok) == truncNames.end()) allOk = false;
            }
            if (comma == std::string::npos) break;
            vp = comma + 6;  // ", i16 "
        }
        if (count == 3 && allOk) found = true;
    }
    return found;
}

static size_t CountOccurrences(const std::string& s, const char* needle) {
    size_t n = 0, pos = 0;
    const size_t len = std::strlen(needle);
    while ((pos = s.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += len;
    }
    return n;
}

static bool ReadTextFile(const std::wstring& path, std::string& out) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

// B2: directorio temporal unico (PID + tag + tick) limpiado antes y despues
// para que los bloques de cache del selftest sean idempotentes en cualquier cwd.
static std::filesystem::path MakeUniqueTempDir(const wchar_t* tag) {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path p =
        std::filesystem::temp_directory_path() /
        (std::wstring(L"mh_selftest_") + tag + L"_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(static_cast<long long>(tick)));
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
    return p;
}

struct TempDirCleanup {
    std::filesystem::path p;
    ~TempDirCleanup() {
        std::error_code ec;
        std::filesystem::remove_all(p, ec);
    }
};

// Contrato §3.6 sin DXC: ambas rutas de topologia (request registro
// 3=TRIANGLE y metadata DXIL 2=TRIANGLE) comparten predicado y E_INVALIDARG.
static bool RunTopologyContractPure() {
    const bool reqOk = IsTriangleOutputTopology(3) && !IsTriangleOutputTopology(0) &&
                       !IsTriangleOutputTopology(1) && !IsTriangleOutputTopology(2) &&
                       !IsTriangleOutputTopology(4) && !IsTriangleOutputTopology(0xFFFFu);
    const bool msOk = IsTriangleMsTopology(2) && !IsTriangleMsTopology(0) && !IsTriangleMsTopology(1) &&
                      !IsTriangleMsTopology(3) && !IsTriangleMsTopology(4) && !IsTriangleMsTopology(0xFFFFLL);
    const bool hrOk = kHrInvalidArg == static_cast<std::int32_t>(0x80070057L) &&
                      std::strcmp(kTopologyRejectReason, "output topology != triangle (3)") == 0;
    const std::string msFixture =
        "; Function Attrs: nounwind\n"
        "define void @main() {\n"
        "  ret void\n"
        "}\n"
        "!dx.shaderModel = !{!3}\n"
        "!dx.entryPoints = !{!5}\n"
        "!3 = !{!\"ms\", i32 6, i32 6}\n"
        "!5 = !{void ()* @main, !\"main\", !6, null, !13}\n"
        "!6 = !{null, !7, null}\n"
        "!7 = !{!8, !11}\n"
        "!8 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}\n"
        "!9 = !{i32 0}\n"
        "!10 = !{i32 3, i32 15}\n"
        "!11 = !{i32 1, !\"NORMAL\", i8 9, i8 0, !9, i8 2, i32 1, i8 3, i32 1, i8 0, !12}\n"
        "!12 = !{i32 3, i32 7}\n"
        "!13 = !{i32 9, !14}\n"
        "!14 = !{!15, i32 64, i32 126, i32 2, i32 0}\n"
        "!15 = !{i32 128, i32 1, i32 1}\n";
    bool parseOk = true;
    try {
        const ir::MsInfo tri = ir::ParseMsInfo(msFixture);
        parseOk = parseOk && tri.triangle && IsTriangleMsTopology(tri.topology_raw);
        std::string lineFixture = msFixture;
        const size_t lp = lineFixture.find("i32 2, i32 0");
        if (lp == std::string::npos) return false;
        lineFixture.replace(lp, 12, "i32 1, i32 0");
        const ir::MsInfo line = ir::ParseMsInfo(lineFixture);
        parseOk = parseOk && !line.triangle && !IsTriangleMsTopology(line.topology_raw);
        std::string pointFixture = msFixture;
        const size_t pp = pointFixture.find("i32 2, i32 0");
        pointFixture.replace(pp, 12, "i32 0, i32 0");
        const ir::MsInfo point = ir::ParseMsInfo(pointFixture);
        parseOk = parseOk && !point.triangle && !IsTriangleMsTopology(point.topology_raw);
    } catch (const std::exception&) {
        parseOk = false;
    }
    std::printf("topo_contract req_ok=%d ms_ok=%d hr_ok=%d parse_ok=%d\n", static_cast<int>(reqOk),
                static_cast<int>(msOk), static_cast<int>(hrOk), static_cast<int>(parseOk));
    return reqOk && msOk && hrOk && parseOk;
}

// Hito 5A Fase 2 sin DXC: validacion de flags NAN_FREE_FAST en variantes y
// compatibilidad de cache (bundle NanFree vs sanitizado).
static void FillScratchLayout(VariantMeta& v) {
    const uint64_t cap = static_cast<uint64_t>(kScratchCap);
    const uint64_t idxBytes = static_cast<uint64_t>(v.max_prims) * 12ull;
    const uint64_t vtxBytes = static_cast<uint64_t>(v.max_verts) * v.vertex_bytes;
    const uint64_t denom = idxBytes + vtxBytes;
    uint64_t groups = cap / denom;
    uint64_t region = (groups * idxBytes + 255ull) & ~255ull;
    while (groups > 0ull && region + groups * vtxBytes > cap) --groups;
    v.max_groups = static_cast<uint32_t>(groups);
    v.idx_region = static_cast<uint32_t>(region);
}

// Hito 5B (ABI 11): layout compactado (3*index_size B por primitiva, cap de
// grupos por la region de argumentos indirectos kMaxFastGroups y, en R16,
// cota uint16 de g*max_verts+v <= 65536).
static void FillScratchLayoutCompacted(VariantMeta& v) {
    const uint64_t cap = static_cast<uint64_t>(kScratchCap);
    const uint64_t idxBytes = static_cast<uint64_t>(v.max_prims) * 3ull * v.index_size;
    uint64_t groupLimit = static_cast<uint64_t>(kMaxFastGroups);
    if (v.index_size == 2u) {
        if (v.max_verts == 0u || v.max_verts > 65536u) {
            v.max_groups = 0;
            v.idx_region = 0;
            return;
        }
        const uint64_t lim16 = 65536ull / static_cast<uint64_t>(v.max_verts);
        if (lim16 < groupLimit) groupLimit = lim16;
    }
    uint64_t groups = cap / idxBytes;
    if (groups > groupLimit) groups = groupLimit;
    uint64_t region = (groups * idxBytes + 255ull) & ~255ull;
    while (groups > 0ull && region > cap) {
        --groups;
        region = (groups * idxBytes + 255ull) & ~255ull;
    }
    v.max_groups = static_cast<uint32_t>(groups);
    v.idx_region = static_cast<uint32_t>(region);
}

static VariantMeta MakeFastVariant(uint32_t extraFlags) {
    VariantMeta v{};
    v.max_verts = 64;
    v.max_prims = 126;
    v.vertex_bytes = 0;
    v.draw_args_offset = kDrawArgsOffset;
    v.trash_offset = kTrashOffset;
    v.numthreads_x = 128;
    v.numthreads_y = 1;
    v.numthreads_z = 1;
    v.index_size = 4;
    v.flags = extraFlags;
    v.cs_size = 128;
    v.vs_size = 64;
    FillScratchLayout(v);
    return v;
}

static VariantMeta MakeFastCompactedVariant(uint32_t extraFlags, uint16_t indexSize) {
    VariantMeta v{};
    v.max_verts = 64;
    v.max_prims = 126;
    v.vertex_bytes = 0;
    v.draw_args_offset = kDrawArgsOffset;
    v.trash_offset = kTrashOffset;
    v.numthreads_x = 128;
    v.numthreads_y = 1;
    v.numthreads_z = 1;
    v.index_size = indexSize;
    v.flags = extraFlags;
    v.cs_size = 128;
    v.vs_size = 64;
    FillScratchLayoutCompacted(v);
    return v;
}

static VariantMeta MakeFallbackVariant(uint32_t extraFlags) {
    VariantMeta v{};
    v.max_verts = 64;
    v.max_prims = 126;
    v.vertex_bytes = 32;
    v.draw_args_offset = kDrawArgsOffset;
    v.trash_offset = kTrashOffset;
    v.numthreads_x = 128;
    v.numthreads_y = 1;
    v.numthreads_z = 1;
    v.index_size = 4;
    v.flags = extraFlags;
    v.cs_size = 128;
    v.vs_size = 64;
    FillScratchLayout(v);
    return v;
}

static bool RunFlagsContractPure() {
    const uint32_t fastBase = kVariantFlagAvailable | kVariantFlagIndexOnly;
    std::string err;

    // 1) FAST AVAILABLE|INDEX_ONLY|NAN_FREE_FAST valido.
    const VariantMeta fastNanFree = MakeFastVariant(fastBase | kVariantFlagNanFreeFast);
    err.clear();
    const bool fastNanFreeOk = ValidateVariantMetaForTest(fastNanFree, true, &err);

    // Sanity: FAST sanitizado y FALLBACK sanitizado validos.
    const VariantMeta fastSan = MakeFastVariant(fastBase | kVariantFlagNanSanitized);
    const VariantMeta fbSan = MakeFallbackVariant(kVariantFlagAvailable | kVariantFlagNanSanitized);
    const bool fastSanOk = ValidateVariantMetaForTest(fastSan, true, &err);
    const bool fbSanOk = ValidateVariantMetaForTest(fbSan, false, &err);

    // 2) FALLBACK con NAN_FREE_FAST rechazado.
    const VariantMeta fbNanFree = MakeFallbackVariant(kVariantFlagAvailable | kVariantFlagNanFreeFast);
    err.clear();
    const bool fbNanFreeRejected = !ValidateVariantMetaForTest(fbNanFree, false, &err) &&
                                   Contains(err, "NAN_FREE_FAST");

    // B4 (Hito 6 Obj 2): FALLBACK sin NAN_SANITIZED rechazado.
    const VariantMeta fbNoSan = MakeFallbackVariant(kVariantFlagAvailable);
    err.clear();
    const bool fbNoSanRejected = !ValidateVariantMetaForTest(fbNoSan, false, &err) &&
                                 Contains(err, "NAN_SANITIZED");

    // 3) NAN_FREE_FAST|NAN_SANITIZED rechazado en FAST.
    const VariantMeta fastConflictReal =
        MakeFastVariant(fastBase | kVariantFlagNanFreeFast | kVariantFlagNanSanitized);
    err.clear();
    const bool conflictRejected = !ValidateVariantMetaForTest(fastConflictReal, true, &err) &&
                                  Contains(err, "conflicts");

    // 4) NAN_FREE_FAST sin AVAILABLE|INDEX_ONLY rechazado.
    const VariantMeta fastNoAvail =
        MakeFastVariant(kVariantFlagNanFreeFast);  // sin AVAILABLE ni INDEX_ONLY
    const VariantMeta fastNoIdx = MakeFastVariant(kVariantFlagAvailable | kVariantFlagNanFreeFast);
    const VariantMeta fastNoAvailBit =
        MakeFastVariant(kVariantFlagIndexOnly | kVariantFlagNanFreeFast);
    err.clear();
    const bool missingBitsRejected =
        !ValidateVariantMetaForTest(fastNoAvail, true, &err) &&
        Contains(err, "AVAILABLE|INDEX_ONLY") &&
        !ValidateVariantMetaForTest(fastNoIdx, true, &err) &&
        Contains(err, "AVAILABLE|INDEX_ONLY") &&
        !ValidateVariantMetaForTest(fastNoAvailBit, true, &err) &&
        Contains(err, "AVAILABLE|INDEX_ONLY");

    // 5) bit reservado 1<<9 rechazado en FAST y FALLBACK (bits 0..8 conocidos).
    const VariantMeta fastReserved = MakeFastVariant(fastBase | kVariantFlagNanFreeFast | (1u << 9));
    const VariantMeta fbReserved = MakeFallbackVariant(kVariantFlagAvailable | (1u << 9));
    err.clear();
    const bool fastReservedRejected = !ValidateVariantMetaForTest(fastReserved, true, &err) &&
                                      Contains(err, "unknown bits");
    err.clear();
    const bool fbReservedRejected = !ValidateVariantMetaForTest(fbReserved, false, &err) &&
                                    Contains(err, "unknown bits");

    // 5b) Hito 5B ABI 11: constantes de region indirecta / trash y flags
    // INDEX_R16 (bit 7) + COMPACTED (bit 8).
    bool abi11ConstantsOk = true;
    abi11ConstantsOk = abi11ConstantsOk && kIndirectDrawArgStride == 20u;
    abi11ConstantsOk = abi11ConstantsOk && kDrawArgsRegionBytes == 64u * 1024u;
    abi11ConstantsOk = abi11ConstantsOk && kIndirectCountReserveBytes == 256u;
    abi11ConstantsOk = abi11ConstantsOk && kMaxFastGroups == 3264u;
    abi11ConstantsOk = abi11ConstantsOk && kIndirectCountOffset == kDrawArgsOffset + kDrawArgsRegionBytes - 16u;
    abi11ConstantsOk = abi11ConstantsOk && kTrashOffset == kScratchCap + kDrawArgsRegionBytes;
    abi11ConstantsOk = abi11ConstantsOk && kVariantFlagIndexR16 == (1u << 7);
    abi11ConstantsOk = abi11ConstantsOk && kVariantFlagCompacted == (1u << 8);
    abi11ConstantsOk = abi11ConstantsOk && kKnownVariantFlagsMask == 0x1FFu;

    // R16 compacted valido: max_verts=64 => cota uint16 65536/64=1024 grupos
    // (min con kMaxFastGroups=3264 y con kScratchCap/idx_bytes).
    const VariantMeta fastC16 =
        MakeFastCompactedVariant(fastBase | kVariantFlagCompacted | kVariantFlagIndexR16, 2);
    err.clear();
    const bool fastC16Ok = ValidateVariantMetaForTest(fastC16, true, &err) &&
                           fastC16.max_groups == 1024u && fastC16.index_size == 2u &&
                           fastC16.idx_region == 774144u &&
                           static_cast<uint64_t>(fastC16.max_groups) * fastC16.max_verts == 65536ull;
    // R16 compacted con max_verts=256 => 65536/256=256 grupos.
    VariantMeta fastC16V256 =
        MakeFastCompactedVariant(fastBase | kVariantFlagCompacted | kVariantFlagIndexR16, 2);
    fastC16V256.max_verts = 256;
    FillScratchLayoutCompacted(fastC16V256);
    err.clear();
    const bool fastC16V256Ok = ValidateVariantMetaForTest(fastC16V256, true, &err) &&
                               fastC16V256.max_groups == 256u &&
                               static_cast<uint64_t>(fastC16V256.max_groups) * fastC16V256.max_verts == 65536ull;
    // R32 compacted valido (index_size=4): sin cota uint16, cap 3264.
    const VariantMeta fastC32 = MakeFastCompactedVariant(fastBase | kVariantFlagCompacted, 4);
    err.clear();
    const bool fastC32Ok = ValidateVariantMetaForTest(fastC32, true, &err) &&
                           fastC32.max_groups == 3264u && fastC32.index_size == 4u;
    // M3: R16 sin COMPACTED rechazado (el emisor legacy non-compacted escribe
    // indices R32 y el proxy elegiria R16_UINT si INDEX_R16 estuviera activo).
    VariantMeta fastR16NC =
        MakeFastVariant(fastBase | kVariantFlagIndexR16);
    fastR16NC.index_size = 2;  // layout no compacted (formula antigua)
    err.clear();
    const bool fastR16NcRejected = !ValidateVariantMetaForTest(fastR16NC, true, &err) &&
                                   Contains(err, "INDEX_R16 requires COMPACTED");

    // Rechazos ABI 11.
    const VariantMeta c16WithoutAvail =
        MakeFastCompactedVariant(kVariantFlagCompacted | kVariantFlagIndexR16, 2);
    const VariantMeta c16WithoutIndexOnly =
        MakeFastCompactedVariant(kVariantFlagAvailable | kVariantFlagCompacted | kVariantFlagIndexR16, 2);
    VariantMeta r16WithoutAvail = MakeFastVariant(kVariantFlagIndexR16);
    r16WithoutAvail.index_size = 2;
    VariantMeta r16WithoutIndexOnly =
        MakeFastVariant(kVariantFlagAvailable | kVariantFlagIndexR16);
    r16WithoutIndexOnly.index_size = 2;
    err.clear();
    const bool abi11MissingBitsRejected =
        !ValidateVariantMetaForTest(c16WithoutAvail, true, &err) && Contains(err, "AVAILABLE|INDEX_ONLY") &&
        !ValidateVariantMetaForTest(c16WithoutIndexOnly, true, &err) && Contains(err, "AVAILABLE|INDEX_ONLY") &&
        !ValidateVariantMetaForTest(r16WithoutAvail, true, &err) && Contains(err, "AVAILABLE|INDEX_ONLY") &&
        !ValidateVariantMetaForTest(r16WithoutIndexOnly, true, &err) && Contains(err, "AVAILABLE|INDEX_ONLY");

    const VariantMeta r16Idx4 =
        MakeFastCompactedVariant(fastBase | kVariantFlagCompacted | kVariantFlagIndexR16, 4);
    const VariantMeta noR16Idx2 = MakeFastCompactedVariant(fastBase | kVariantFlagCompacted, 2);
    err.clear();
    const bool abi11IndexCoherenceRejected =
        !ValidateVariantMetaForTest(r16Idx4, true, &err) && Contains(err, "INDEX_R16 requires index_size == 2") &&
        !ValidateVariantMetaForTest(noR16Idx2, true, &err) && Contains(err, "non-R16");

    const VariantMeta r16BadIdxSize = MakeFastCompactedVariant(fastBase | kVariantFlagCompacted | kVariantFlagIndexR16, 2);
    VariantMeta r16Idx1 = r16BadIdxSize;
    r16Idx1.index_size = 1;
    err.clear();
    const bool abi11BadIndexSizeRejected = !ValidateVariantMetaForTest(r16Idx1, true, &err);

    const VariantMeta fbR16 = MakeFallbackVariant(kVariantFlagAvailable | kVariantFlagIndexR16);
    const VariantMeta fbCompacted = MakeFallbackVariant(kVariantFlagAvailable | kVariantFlagCompacted);
    VariantMeta fbIdx2 = MakeFallbackVariant(kVariantFlagAvailable);
    fbIdx2.index_size = 2;
    err.clear();
    const bool abi11FallbackRejected =
        !ValidateVariantMetaForTest(fbR16, false, &err) && Contains(err, "INDEX_R16") &&
        !ValidateVariantMetaForTest(fbCompacted, false, &err) && Contains(err, "COMPACTED") &&
        !ValidateVariantMetaForTest(fbIdx2, false, &err) && Contains(err, "index_size must be 4");

    // max_groups cap 3264 (R32) / cota uint16 (R16) / formula compacted /
    // offsets ABI 11.
    VariantMeta cTooMany = fastC32;
    cTooMany.max_groups = 3265;
    VariantMeta r16TooMany = fastC16;
    r16TooMany.max_groups = 1025;  // 1025*64=65600 > 65536 (uint16)
    VariantMeta r16ZeroOverflow = fastC16;
    r16ZeroOverflow.max_verts = 0;
    VariantMeta cZero = fastC16;
    cZero.max_groups = 0;
    VariantMeta cBadRegion = fastC16;
    cBadRegion.idx_region += 256;
    VariantMeta cBadIdx = fastC16;
    cBadIdx.max_prims = 0;  // fuera de rango
    VariantMeta cOldTrash = fastC16;
    cOldTrash.trash_offset = kScratchCap + 256u;
    VariantMeta fbOldTrash = MakeFallbackVariant(kVariantFlagAvailable);
    fbOldTrash.trash_offset = kScratchCap + 256u;
    err.clear();
    const bool abi11LayoutRejected =
        !ValidateVariantMetaForTest(cTooMany, true, &err) &&
        !ValidateVariantMetaForTest(r16TooMany, true, &err) && Contains(err, "uint16") &&
        !ValidateVariantMetaForTest(r16ZeroOverflow, true, &err) &&
        !ValidateVariantMetaForTest(cZero, true, &err) &&
        !ValidateVariantMetaForTest(cBadRegion, true, &err) &&
        !ValidateVariantMetaForTest(cBadIdx, true, &err) &&
        !ValidateVariantMetaForTest(cOldTrash, true, &err) &&
        !ValidateVariantMetaForTest(fbOldTrash, false, &err);
    // Unavailable fast (default index_size=0) sigue siendo tolerante.
    VariantMeta fastUnavail{};
    err.clear();
    const bool fastUnavailableOk = ValidateVariantMetaForTest(fastUnavail, true, &err);

    // Cache: bundle NanFree vs sanitizado y politica de request.
    MetaFile metaNanFree{};
    metaNanFree.dxil_ms_hash = 0x1111;
    metaNanFree.dxil_ps_hash = 0x2222;
    metaNanFree.root_sig_hash = 0x3333;
    metaNanFree.dxil_as_hash = 0x4444;
    metaNanFree.fast = fastNanFree;
    metaNanFree.fallback = fbSan;

    MetaFile metaSan{};
    metaSan.dxil_ms_hash = 0x1111;
    metaSan.dxil_ps_hash = 0x2222;
    metaSan.root_sig_hash = 0x3333;
    metaSan.dxil_as_hash = 0x4444;
    metaSan.fast = fastSan;
    metaSan.fallback = fbSan;

    // Bundle FAST sin NAN_FREE_FAST ni NAN_SANITIZED: no reutilizable (Hito 6
    // Obj 2 exige NAN_SANITIZED cuando la peticion no permite NanFree).
    MetaFile metaNoNan{};
    metaNoNan.dxil_ms_hash = 0x1111;
    metaNoNan.dxil_ps_hash = 0x2222;
    metaNoNan.root_sig_hash = 0x3333;
    metaNoNan.dxil_as_hash = 0x4444;
    metaNoNan.fast = MakeFastVariant(fastBase);
    metaNoNan.fallback = fbSan;

    const uint64_t effMs = 0x1111, effPs = 0x2222, effAs = 0x4444;

    // Asegura MESH_HYBRID_STRICT_NAN ausente durante el test de coincidencia.
    wchar_t savedStrict[64] = L"";
    const DWORD savedLen =
        GetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", savedStrict,
                                static_cast<DWORD>(sizeof(savedStrict) / sizeof(savedStrict[0])));
    const bool hadSavedStrict = savedLen > 0 && savedLen < sizeof(savedStrict) / sizeof(savedStrict[0]);
    SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", nullptr);

    ConvertRequest baseReq{};
    baseReq.dxil_ms_hash = 0x1111;
    baseReq.dxil_ps_hash = 0x2222;
    baseReq.root_sig_hash = 0x3333;
    baseReq.allow_fast = true;
    baseReq.force_fallback = false;
    baseReq.trust_asset_finite = false;

    // bundle NanFree no reutilizable con trust_asset_finite=false
    // (allow_fast=true, !force_fallback).
    const bool nanFreeTrustFalseRejected =
        !CacheMetaMatchesRequestForTest(metaNanFree, baseReq, effMs, effPs, effAs);

    // bundle NanFree no reutilizable con force_fallback=true (aun trust=true).
    ConvertRequest fbReq = baseReq;
    fbReq.trust_asset_finite = true;
    fbReq.force_fallback = true;
    const bool nanFreeForceFbRejected =
        !CacheMetaMatchesRequestForTest(metaNanFree, fbReq, effMs, effPs, effAs);

    // bundle sanitizado no reutilizable con trust=true, allow_fast=true,
    // !force_fallback.
    ConvertRequest trustReq = baseReq;
    trustReq.trust_asset_finite = true;
    const bool sanTrustTrueRejected =
        !CacheMetaMatchesRequestForTest(metaSan, trustReq, effMs, effPs, effAs);

    // coincidencias si reutilizables.
    const bool nanFreeTrustTrueHit =
        CacheMetaMatchesRequestForTest(metaNanFree, trustReq, effMs, effPs, effAs);
    const bool sanTrustFalseHit =
        CacheMetaMatchesRequestForTest(metaSan, baseReq, effMs, effPs, effAs);

    // Bundle FAST sin marca de politica NaN no reutilizable con trust=false.
    const bool noNanPolicyRejected =
        !CacheMetaMatchesRequestForTest(metaNoNan, baseReq, effMs, effPs, effAs) &&
        !CacheMetaMatchesRequestForTest(metaNoNan, trustReq, effMs, effPs, effAs);

    // B4: bundle con FALLBACK sin NAN_SANITIZED o con NAN_FREE_FAST no
    // reutilizable (fuerza reconversion) en cualquier request.
    MetaFile metaFbNoSan = metaSan;
    metaFbNoSan.fallback = fbNoSan;
    MetaFile metaFbNanFree = metaSan;
    metaFbNanFree.fallback = MakeFallbackVariant(kVariantFlagAvailable | kVariantFlagNanFreeFast);
    const bool badFallbackCacheRejected =
        !CacheMetaMatchesRequestForTest(metaFbNoSan, baseReq, effMs, effPs, effAs) &&
        !CacheMetaMatchesRequestForTest(metaFbNoSan, trustReq, effMs, effPs, effAs) &&
        !CacheMetaMatchesRequestForTest(metaFbNanFree, baseReq, effMs, effPs, effAs) &&
        !CacheMetaMatchesRequestForTest(metaFbNanFree, trustReq, effMs, effPs, effAs);

    // (d) MESH_HYBRID_STRICT_NAN=1 fuerza saneado: bundle NanFree no
    // reutilizable ni con trust_asset_finite=true; el sanitizado si.
    SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", L"1");
    const bool strictNanFreeRejected =
        !CacheMetaMatchesRequestForTest(metaNanFree, trustReq, effMs, effPs, effAs);
    const bool strictSanHit =
        CacheMetaMatchesRequestForTest(metaSan, trustReq, effMs, effPs, effAs);
    // "0" no activa el flag (semantica EnvFlag): vuelve a permitir NanFree con trust.
    SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", L"0");
    const bool strictZeroNanFreeHit =
        CacheMetaMatchesRequestForTest(metaNanFree, trustReq, effMs, effPs, effAs);

    if (hadSavedStrict)
        SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", savedStrict);
    else
        SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", nullptr);

    const bool ok = fastNanFreeOk && fastSanOk && fbSanOk && fbNanFreeRejected &&
                    conflictRejected && missingBitsRejected && fastReservedRejected &&
                    fbReservedRejected && abi11ConstantsOk && fastC16Ok && fastC16V256Ok &&
                    fastC32Ok && fastR16NcRejected &&
                    abi11MissingBitsRejected && abi11IndexCoherenceRejected &&
                    abi11BadIndexSizeRejected && abi11FallbackRejected && abi11LayoutRejected &&
                    fastUnavailableOk && nanFreeTrustFalseRejected && nanFreeForceFbRejected &&
                    sanTrustTrueRejected && nanFreeTrustTrueHit && sanTrustFalseHit &&
                    noNanPolicyRejected && strictNanFreeRejected && strictSanHit &&
                    strictZeroNanFreeHit && fbNoSanRejected && badFallbackCacheRejected;
    std::printf(
        "b4 fb_no_san_rej=%d cache_bad_fb_rej=%d\n", (int)fbNoSanRejected,
        (int)badFallbackCacheRejected);
    std::printf(
        "flags fast_nanfree=%d fast_san=%d fb_san=%d fb_nanfree_rej=%d conflict_rej=%d "
        "missing_bits_rej=%d resv_fast_rej=%d resv_fb_rej=%d cache_nanfree_trust0_rej=%d "
        "cache_nanfree_fbfb_rej=%d cache_san_trust1_rej=%d cache_nanfree_hit=%d "
        "cache_san_hit=%d no_nan_policy_rej=%d strict_nanfree_rej=%d strict_san_hit=%d "
        "strict0_nanfree_hit=%d | abi11 const=%d c16=%d c16v256=%d c32=%d r16nc_rej=%d "
        "miss_bits_rej=%d idx_coh_rej=%d bad_idx_rej=%d fb_rej=%d layout_rej=%d unavail_ok=%d\n",
        (int)fastNanFreeOk, (int)fastSanOk, (int)fbSanOk, (int)fbNanFreeRejected,
        (int)conflictRejected, (int)missingBitsRejected, (int)fastReservedRejected,
        (int)fbReservedRejected, (int)nanFreeTrustFalseRejected, (int)nanFreeForceFbRejected,
        (int)sanTrustTrueRejected, (int)nanFreeTrustTrueHit, (int)sanTrustFalseHit,
        (int)noNanPolicyRejected, (int)strictNanFreeRejected, (int)strictSanHit,
        (int)strictZeroNanFreeHit, (int)abi11ConstantsOk, (int)fastC16Ok, (int)fastC16V256Ok,
        (int)fastC32Ok, (int)fastR16NcRejected, (int)abi11MissingBitsRejected,
        (int)abi11IndexCoherenceRejected, (int)abi11BadIndexSizeRejected,
        (int)abi11FallbackRejected, (int)abi11LayoutRejected, (int)fastUnavailableOk);
    return ok;
}

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "topo") {
        return RunTopologyContractPure() ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "flags") {
        return RunFlagsContractPure() ? 0 : 1;
    }
    if (argc >= 4 && std::string(argv[1]) == "dump") {
        uint32_t failed = 0;
        uint32_t ok = ConvertDumpDirectory(std::wstring(argv[2], argv[2] + std::strlen(argv[2])),
                                           std::wstring(argv[3], argv[3] + std::strlen(argv[3])),
                                           argc >= 5 ? std::wstring(argv[4], argv[4] + std::strlen(argv[4]))
                                                     : std::wstring(),
                                           &failed);
        std::printf("dump ok=%u failed=%u\n", ok, failed);
        return (failed == 0) ? 0 : 1;
    }
    if (argc >= 3 && std::string(argv[1]) == "trysingle") {
        auto bytes = ReadAll(argv[2]);
        if (bytes.empty()) return 2;
        ConvertRequest q;
        q.ms_bytecode = bytes;
        q.output_topology = 3;
        q.needs_lower16 = true;
        q.cache_root = L"cache_single";
        q.failed_dir = L"failed_single";
        q.log_dir = L".";
        ConvertResult rr = ConvertMeshShader(q);
        bool had16 = false;
        {
            std::string inll, ierr;
            if (dxc::Disassemble(bytes, &inll, &ierr) == 0) had16 = ir::HasNative16Types(inll);
        }
        const bool res16 = (rr.flags & kVariantFlagNeedsLower16) != 0u;
        const bool fb16 = (rr.meta.fallback.flags & kVariantFlagNeedsLower16) != 0u;
        std::printf("trysingle ok=%d hr=%08x flags=%08x reason=%s fb_cs=%u fb_vs=%u fast=%d "
                    "fast_flags=%x fast_idx=%u fast_mg=%u fast_rej=%u needs16_in=%d res=%d fb=%d\n",
                    static_cast<int>(rr.ok), static_cast<unsigned>(rr.hresult), rr.flags, rr.reason.c_str(),
                    rr.meta.fallback.cs_size, rr.meta.fallback.vs_size,
                    static_cast<int>((rr.meta.fast.flags & kVariantFlagAvailable) != 0), rr.meta.fast.flags,
                    (unsigned)rr.meta.fast.index_size, rr.meta.fast.max_groups, rr.meta.fast.idx_region,
                    static_cast<int>(had16), static_cast<int>(res16), static_cast<int>(fb16));
        if (!rr.ok) return 1;
        if (res16 != had16 || fb16 != had16) return 1;
        return 0;
    }
    std::string dir = argc > 1 ? argv[1] : ".";
    auto ms = ReadAll((dir + "\\ms.cso").c_str());
    auto ps = ReadAll((dir + "\\ps.cso").c_str());
    std::printf("ms=%zu ps=%zu\n", ms.size(), ps.size());
    if (ms.empty() || ps.empty()) return 2;

    // Shader model real del MS de entrada (p.ej. ms_6_5 con debug).
    int smMaj = 6, smMin = 5;
    bool inputHad16 = false;
    {
        std::string msll, merr;
        if (dxc::Disassemble(ms, &msll, &merr) == 0) {
            inputHad16 = ir::HasNative16Types(msll);
            const size_t p = msll.find("!\"ms\", i32 ");
            if (p != std::string::npos) {
                size_t i = p + std::strlen("!\"ms\", i32 ");
                int a = 0, b = 0;
                while (i < msll.size() && msll[i] >= '0' && msll[i] <= '9') {
                    a = a * 10 + (msll[i] - '0');
                    ++i;
                }
                const size_t q = msll.find(", i32 ", i);
                if (q != std::string::npos) {
                    size_t j = q + std::strlen(", i32 ");
                    while (j < msll.size() && msll[j] >= '0' && msll[j] <= '9') {
                        b = b * 10 + (msll[j] - '0');
                        ++j;
                    }
                    if (a > 0 && b >= 0) {
                        smMaj = a;
                        smMin = b;
                    }
                }
            }
        }
        std::printf("input_ms_sm=%d.%d input_had_native16=%d\n", smMaj, smMin, static_cast<int>(inputHad16));
    }
    char csSmNeedle[64], vsSmNeedle[64];
    std::snprintf(csSmNeedle, sizeof csSmNeedle, "!\"cs\", i32 %d, i32 %d", smMaj, smMin);
    std::snprintf(vsSmNeedle, sizeof vsSmNeedle, "!\"vs\", i32 %d, i32 %d", smMaj, smMin);

    const uint64_t ms8 = Sha256Hash64(ms.data(), ms.size());
    const uint64_t ps8 = Sha256Hash64(ps.data(), ps.size());
    const uint32_t abiCur = mh::registry::kConvertAbiCurrent;
    std::printf("convert_abi=%u meta_size=%zu variant_size=%zu\n", abiCur, sizeof(MetaFile), sizeof(VariantMeta));
    if (sizeof(MetaFile) != kMetaHeaderSize || sizeof(VariantMeta) != 64u) return 43;
    const uint64_t lh = ComputeLayoutHash(abiCur, ms8, ps8, 0, 0xABC, 128, 1, 1, 64, 126, 3, false);
    std::printf("ms8=%016llx ps8=%016llx lh=%016llx\n", static_cast<unsigned long long>(ms8),
                static_cast<unsigned long long>(ps8), static_cast<unsigned long long>(lh));
    auto canon = LayoutCanonicalBytes(abiCur, ms8, ps8, 0, 0xABC, 128, 1, 1, 64, 126, 3, false);
    std::printf("canon len=%zu magic=%02x%02x%02x%02x\n", canon.size(), canon[0], canon[1], canon[2], canon[3]);
    if (canon.size() != 60) return 3;
    if (Crc32Ieee("123456789", 9) != 0xCBF43926u) {
        std::printf("crc FAIL\n");
        return 4;
    }
    std::printf("sha256abc=%016llx\n", static_cast<unsigned long long>(Sha256Hash64("abc", 3)));

    // M6: HasNative16Types ignora SSA/named/metadata/datalayout y detecta tipos reales.
    {
        const bool s1 = ir::HasNative16Types("define void @main() {\n  %.i16 = fmul fast float %a, %b\n}\n");
        const bool s2 = ir::HasNative16Types("define void @main() {\n  %x = fpext half %h to float\n}\n");
        const bool s3 = ir::HasNative16Types("%\"class.Buffer<vector<half, 4> >\" = type { <4 x half> }\n");
        const bool s4 = ir::HasNative16Types("define void @main() {\n  %p = load i16, i16* %q\n}\n");
        const bool s5 = ir::HasNative16Types("target datalayout = \"i16:32\"\n%i16 = add i32 1, 2\n@half = global i32 0\n");
        std::printf("has16 ssa_i16=%d half=%d vec_half=%d i16_type=%d false_pos=%d\n", (int)s1, (int)s2, (int)s3,
                    (int)s4, (int)s5);
        if (s1 || !s2 || !s3 || !s4 || s5) return 36;
    }

    // R6: leftover check de LowerNative16 token-aware (no confunde %.i16 con tipo).
    {
        auto tryLower = [](const std::string& ll, std::string* out) -> bool {
            try {
                *out = ir::LowerNative16(ll);
                return true;
            } catch (const std::exception& e) {
                *out = e.what();
                return false;
            }
        };
        const std::string head =
            "target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"\n"
            "%dx.types.Handle = type { i8* }\n\n"
            "define void @main() {\n";
        const std::string tail =
            "  ret void\n}\n\n"
            "!dx.entryPoints = !{!0}\n"
            "!0 = !{void ()* @main, !\"main\", null, null, null}\n";
        std::string out;
        const std::string good = head +
            "  %h = fpext half %raw to float\n"
            "  %.i16 = add i32 %a, 1\n" + tail;
        const bool goodOk = tryLower(good, &out);
        const bool goodTransformed = Contains(out, "fmul float %raw, 1.000000e+00") &&
                                     Contains(out, "%.i16 = add i32");
        const std::string badHalf = head + "  %x = fadd fast half %a, %b\n" + tail;
        const bool badHalfRejected = !tryLower(badHalf, &out) &&
                                     Contains(out, "native 16-bit ops other than typed loads");
        const std::string badI16 = head + "  %y = add i16 %a, 1\n" + tail;
        const bool badI16Rejected = !tryLower(badI16, &out) &&
                                    Contains(out, "native 16-bit ops other than typed loads");
        std::printf("lower16_leftover fpext_ssa_ok=%d half_rejected=%d i16_rejected=%d\n",
                    (int)(goodOk && goodTransformed), (int)badHalfRejected, (int)badI16Rejected);
        if (!goodOk || !goodTransformed || !badHalfRejected || !badI16Rejected) return 37;
    }

    ConvertRequest req;
    req.ms_bytecode = ms;
    req.ps_bytecode = ps;
    req.layout_hash = lh;
    req.mesh_group_id = 0x1234;
    req.dxil_ms_hash = ms8;
    req.dxil_ps_hash = ps8;
    req.root_sig_hash = 0xABC;
    req.shader_max_verts = 64;
    req.shader_max_prims = 126;
    req.output_topology = 3;
    // R7: el proxy pasa siempre needs_lower16=true (pasada obligatoria en MS);
    // el flag NEEDS_LOWER16 del resultado solo debe salir si el MS tenia 16-bit real.
    req.needs_lower16 = true;
    req.cache_root = std::wstring(L"cache");
    req.failed_dir = std::wstring(L"failed");
    req.log_dir = std::wstring(L".");
    req.trust_asset_finite = false;

    ConvertResult r = ConvertMeshShader(req);
    std::printf("conv ok=%d cache=%d hr=%08x flags=%08x crc=%08x reason=%s\n", static_cast<int>(r.ok),
                static_cast<int>(r.from_cache), static_cast<unsigned>(r.hresult), r.flags, r.artifact_crc32,
                r.reason.c_str());
    std::printf("meta fast flags=%x idx=%u maxV=%u maxP=%u mg=%u idxreg=%u da=%u trash=%u cs=%u vs=%u | "
                "fb flags=%x maxV=%u maxP=%u vb=%u mg=%u idxreg=%u da=%u trash=%u cs=%u vs=%u crc=%08x\n",
                r.meta.fast.flags, (unsigned)r.meta.fast.index_size, r.meta.fast.max_verts,
                r.meta.fast.max_prims, r.meta.fast.max_groups, r.meta.fast.idx_region,
                r.meta.fast.draw_args_offset, r.meta.fast.trash_offset, r.meta.fast.cs_size,
                r.meta.fast.vs_size, r.meta.fallback.flags, r.meta.fallback.max_verts,
                r.meta.fallback.max_prims, r.meta.fallback.vertex_bytes, r.meta.fallback.max_groups,
                r.meta.fallback.idx_region, r.meta.fallback.draw_args_offset, r.meta.fallback.trash_offset,
                r.meta.fallback.cs_size, r.meta.fallback.vs_size, r.meta.bundle_crc32);
    if (!r.ok) {
        std::printf("CONVERT FAILED\n");
        return 5;
    }
    if (!(r.flags & kVariantFlagAvailable)) return 6;
    if (!(r.meta.fast.flags & kVariantFlagAvailable)) {
        std::printf("FAST unavailable: %s\n", r.reason.c_str());
    } else {
        if (!(r.meta.fast.flags & kVariantFlagIndexOnly)) return 7;
        // Hito 5B ABI 11: FAST debe salir compacted R16 (AVAILABLE|INDEX_ONLY|
        // COMPACTED|INDEX_R16, index_size=2, layout capado a kMaxFastGroups).
        constexpr uint32_t needC =
            kVariantFlagAvailable | kVariantFlagIndexOnly | kVariantFlagCompacted | kVariantFlagIndexR16;
        if ((r.meta.fast.flags & needC) != needC || r.meta.fast.index_size != 2u) return 44;
        if (r.meta.fast.draw_args_offset != kDrawArgsOffset || r.meta.fast.trash_offset != kTrashOffset ||
            r.meta.fallback.draw_args_offset != kDrawArgsOffset || r.meta.fallback.trash_offset != kTrashOffset)
            return 45;
        VariantMeta exp = r.meta.fast;
        FillScratchLayoutCompacted(exp);
        if (r.meta.fast.max_groups != exp.max_groups || r.meta.fast.idx_region != exp.idx_region ||
            r.meta.fast.max_groups > kMaxFastGroups)
            return 46;
        // Cota uint16 del indice global g*max_verts+v en R16 compacted.
        if (static_cast<uint64_t>(r.meta.fast.max_groups) * r.meta.fast.max_verts > 65536ull) return 48;
        if (r.meta.fallback.index_size != 4u) return 47;
    }
    if (!(r.meta.fallback.flags & kVariantFlagAvailable)) return 8;
    // Hito 5A Fase 2: FALLBACK siempre saneado y nunca NAN_FREE_FAST.
    if ((r.meta.fallback.flags & kVariantFlagNanFreeFast) != 0u ||
        !(r.meta.fallback.flags & kVariantFlagNanSanitized))
        return 42;
    // Hito 6 Obj 2 (a): con trust_asset_finite=false toda variante FAST debe
    // llevar NAN_SANITIZED y nunca NAN_FREE_FAST.
    if ((r.meta.fast.flags & kVariantFlagAvailable) != 0u &&
        ((r.meta.fast.flags & kVariantFlagNanFreeFast) != 0u ||
         (r.meta.fast.flags & kVariantFlagNanSanitized) == 0u))
        return 49;
    if (!(r.meta.fast.flags & kVariantFlagNanSanitized) || !(r.meta.fallback.flags & kVariantFlagNanSanitized))
        std::printf("warn: nan sanitized bits missing fast=%x fb=%x\n", r.meta.fast.flags, r.meta.fallback.flags);
    if (r.meta.bundle_crc32 != r.artifact_crc32) return 9;
    {
        const bool resNeeds16 = (r.flags & kVariantFlagNeedsLower16) != 0u;
        const bool fbNeeds16 = (r.meta.fallback.flags & kVariantFlagNeedsLower16) != 0u;
        const bool fastNeeds16 = (r.meta.fast.flags & kVariantFlagNeedsLower16) != 0u;
        std::printf("needs_lower16_flag input16=%d result=%d fb=%d fast=%d\n", (int)inputHad16, (int)resNeeds16,
                    (int)fbNeeds16, (int)fastNeeds16);
        if (resNeeds16 != inputHad16 || fbNeeds16 != inputHad16) return 38;
        if ((r.meta.fast.flags & kVariantFlagAvailable) && fastNeeds16 != inputHad16) return 39;
    }

    std::string ll, err;
    if (!r.fast_vs.empty()) {
        std::int32_t dhr = dxc::Disassemble(r.fast_vs, &ll, &err);
        const size_t selects = CountOccurrences(ll, " = select i1");
        // B8: los 4 storeOutput.f32 de SV_Position (outputSigId 0 en el sample)
        // deben consumir valores ya saneados (%emu.tN), no el valor crudo.
        size_t svStores = 0, svSanitized = 0, svPos = 0;
        const std::string svNeedle = "storeOutput.f32(i32 5, i32 0, i32 0, i8 ";
        while ((svPos = ll.find(svNeedle, svPos)) != std::string::npos) {
            size_t le = ll.find('\n', svPos);
            std::string line = ll.substr(svPos, le == std::string::npos ? std::string::npos : le - svPos);
            ++svStores;
            if (line.find("float %emu.t") != std::string::npos) ++svSanitized;
            svPos += svNeedle.size();
        }
        std::printf("fast_vs disasm hr=%08x len=%zu sanitize=%d selects=%zu storeOutput=%zu svpos_stores=%zu/%zu sm_ok=%d\n",
                    static_cast<unsigned>(dhr), ll.size(), Contains(ll, "2139095040"), selects,
                    CountOccurrences(ll, "call void @dx.op.storeOutput"), svSanitized, svStores,
                    Contains(ll, vsSmNeedle));
        if (dhr != 0 || !Contains(ll, "2139095040") || selects < 4 || Contains(ll, "!dbg") ||
            !Contains(ll, vsSmNeedle) || (svStores > 0 && svSanitized != svStores))
            return 10;
    }
    if (!r.fast_cs.empty()) {
        std::int32_t dhr = dxc::Disassemble(r.fast_cs, &ll, &err);
        const bool hasI16 = HasCanonicalRawStoreI16(ll);
        const bool hasGvI16 = HasGlobalVertexI16Stores(ll);
        const bool hasBase0 = HasZeroBaseVertexArgs(ll);
        const bool hasWave = HasCanonicalWaveOps(ll);
        const bool hasAtomic = HasCanonicalAtomicAdd(ll);
        const bool hasArgsRegion = Contains(ll, "268435456") && Contains(ll, "268500976") &&
                                   Contains(ll, "268500992");
        std::printf("fast_cs disasm hr=%08x len=%zu idxstore=%d i16=%d gv_i16=%d base0=%d wave=%d "
                    "atomic=%d args_region=%d sm_ok=%d\n",
                    static_cast<unsigned>(dhr), ll.size(), Contains(ll, "rawBufferStore.i32"), hasI16,
                    hasGvI16, hasBase0, hasWave, hasAtomic, hasArgsRegion, Contains(ll, csSmNeedle));
        if (dhr != 0 || !Contains(ll, "rawBufferStore.i32") || !hasI16 || !hasGvI16 || !hasBase0 ||
            !hasWave || !hasAtomic || !hasArgsRegion || Contains(ll, "!dbg") || !Contains(ll, csSmNeedle))
            return 11;
    }
    {
        std::int32_t dhr = dxc::Disassemble(r.fallback_cs, &ll, &err);
        const size_t sanitizeChecks = CountOccurrences(ll, "2139095040");
        const size_t fbSelects = CountOccurrences(ll, " = select i1");
        std::printf("fb_cs disasm hr=%08x len=%zu sanitize=%zu selects=%zu f32store=%d sm_ok=%d\n",
                    static_cast<unsigned>(dhr), ll.size(), sanitizeChecks, fbSelects,
                    Contains(ll, "rawBufferStore.f32"), Contains(ll, csSmNeedle));
        if (dhr != 0 || sanitizeChecks < 4 || fbSelects < 4 || !Contains(ll, "rawBufferStore.f32") ||
            Contains(ll, "!dbg") || !Contains(ll, csSmNeedle))
            return 12;
        std::int32_t vdhr = dxc::Disassemble(r.fallback_vs, &ll, &err);
        std::printf("fb_vs disasm hr=%08x len=%zu sm_ok=%d\n", static_cast<unsigned>(vdhr), ll.size(),
                    Contains(ll, vsSmNeedle));
        if (vdhr != 0 || Contains(ll, "!dbg") || !Contains(ll, vsSmNeedle)) return 13;
    }

    ConvertResult r2 = ConvertMeshShader(req);
    std::printf("cache call ok=%d cache=%d crc=%08x eq=%d\n", static_cast<int>(r2.ok),
                static_cast<int>(r2.from_cache), r2.artifact_crc32,
                static_cast<int>(r2.artifact_crc32 == r.artifact_crc32 && r2.fallback_cs == r.fallback_cs));
    if (!r2.ok || !r2.from_cache || r2.fallback_cs != r.fallback_cs) return 14;

    // Hito 6 Obj 2: politica NaN FAST de extremo a extremo con shaders reales.
    // (a) trust_asset_finite=false => FAST saneado (sin NAN_FREE_FAST);
    // (b) trust_asset_finite=true (sin STRICT_NAN) => FAST NanFree;
    // (c) cache: bundle NanFree no se reutiliza con trust=false (reconvierte a
    //     saneado) y bundle saneado se reconvierte a NanFree con trust=true;
    // (d) MESH_HYBRID_STRICT_NAN=1 fuerza saneado incluso con trust=true.
    {
        wchar_t savedStrict[64] = L"";
        const DWORD savedStrictLen =
            GetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", savedStrict,
                                    static_cast<DWORD>(sizeof(savedStrict) / sizeof(savedStrict[0])));
        const bool hadSavedStrict =
            savedStrictLen > 0 && savedStrictLen < sizeof(savedStrict) / sizeof(savedStrict[0]);
        auto restoreStrictEnv = [&]() {
            if (hadSavedStrict)
                SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", savedStrict);
            else
                SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", nullptr);
        };
        SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", nullptr);

        constexpr uint32_t needCompactFlags =
            kVariantFlagAvailable | kVariantFlagIndexOnly | kVariantFlagCompacted | kVariantFlagIndexR16;
        auto fastIsSanitized = [](const ConvertResult& c) -> bool {
            return c.ok && (c.meta.fast.flags & kVariantFlagAvailable) != 0u &&
                   (c.meta.fast.flags & kVariantFlagNanFreeFast) == 0u &&
                   (c.meta.fast.flags & kVariantFlagNanSanitized) != 0u;
        };
        auto fastIsNanFree = [](const ConvertResult& c) -> bool {
            return c.ok && (c.meta.fast.flags & kVariantFlagAvailable) != 0u &&
                   (c.meta.fast.flags & kVariantFlagNanFreeFast) != 0u &&
                   (c.meta.fast.flags & kVariantFlagNanSanitized) == 0u;
        };

        // B2: cada ejecucion usa un subdirectorio temporal unico (PID + tick)
        // limpiado antes y despues; no depende del cwd ni de restos previos.
        const std::filesystem::path nanPolicyRoot = MakeUniqueTempDir(L"cache_nanpolicy");
        TempDirCleanup nanPolicyGuard{nanPolicyRoot};

        ConvertRequest rn = req;
        rn.layout_hash = lh ^ 0x0000000000A11CE1ULL;
        rn.cache_root = nanPolicyRoot.wstring();
        rn.failed_dir = (nanPolicyRoot / L"failed").wstring();
        rn.log_dir = nanPolicyRoot.wstring();
        rn.trust_asset_finite = true;

        // (b) trust=true => FAST NanFree (sin constantes de saneamiento en VS).
        ConvertResult n1 = ConvertMeshShader(rn);
        std::printf("nanpolicy trust1 ok=%d cache=%d fast_flags=%x reason=%s\n", (int)n1.ok,
                    (int)n1.from_cache, n1.meta.fast.flags, n1.reason.c_str());
        bool okN1 = !n1.from_cache && fastIsNanFree(n1);
        if (okN1 && !n1.fast_vs.empty()) {
            std::string vll, verr;
            okN1 = dxc::Disassemble(n1.fast_vs, &vll, &verr) == 0 && !Contains(vll, "2139095040");
        }

        // (c) bundle NanFree + trust=false => reconvierte a saneado compacted R16
        // y no reutiliza cache; la siguiente llamada saneada si es hit.
        ConvertRequest r0 = rn;
        r0.trust_asset_finite = false;
        ConvertResult s1 = ConvertMeshShader(r0);
        const bool okS1 = !s1.from_cache && fastIsSanitized(s1) &&
                          (s1.meta.fast.flags & needCompactFlags) == needCompactFlags &&
                          s1.meta.fast.index_size == 2u;
        ConvertResult s2 = ConvertMeshShader(r0);
        const bool okS2 = s2.from_cache && fastIsSanitized(s2);

        // (c) bundle saneado + trust=true => reconvierte a NanFree; luego hit.
        ConvertResult n2 = ConvertMeshShader(rn);
        const bool okN2 = !n2.from_cache && fastIsNanFree(n2);
        ConvertResult n3 = ConvertMeshShader(rn);
        const bool okN3 = n3.from_cache && fastIsNanFree(n3);

        // (d) STRICT_NAN=1 con trust=true => saneado en nueva conversion y al
        // encontrarse un bundle NanFree cacheado (se reconvierte y reemplaza).
        SetEnvironmentVariableW(L"MESH_HYBRID_STRICT_NAN", L"1");
        ConvertRequest rs = rn;
        rs.layout_hash = lh ^ 0x00000000005771C7ULL;
        ConvertResult st1 = ConvertMeshShader(rs);
        const bool okSt1 = !st1.from_cache && fastIsSanitized(st1) &&
                           (st1.meta.fast.flags & needCompactFlags) == needCompactFlags;
        ConvertResult st2 = ConvertMeshShader(rn);
        const bool okSt2 = !st2.from_cache && fastIsSanitized(st2);
        restoreStrictEnv();

        std::printf("nanpolicy trust0_reconv ok=%d cache=%d flags=%x | trust0_hit ok=%d cache=%d | "
                    "trust1_reconv ok=%d cache=%d flags=%x | trust1_hit ok=%d cache=%d | "
                    "strict_new ok=%d cache=%d flags=%x | strict_existing_nf ok=%d cache=%d flags=%x\n",
                    (int)s1.ok, (int)s1.from_cache, s1.meta.fast.flags, (int)s2.ok, (int)s2.from_cache,
                    (int)n2.ok, (int)n2.from_cache, n2.meta.fast.flags, (int)n3.ok, (int)n3.from_cache,
                    (int)st1.ok, (int)st1.from_cache, st1.meta.fast.flags, (int)st2.ok,
                    (int)st2.from_cache, st2.meta.fast.flags);
        if (!okN1) return 50;
        if (!okS1) return 51;
        if (!okS2) return 52;
        if (!okN2) return 53;
        if (!okN3) return 54;
        if (!okSt1) return 55;
        if (!okSt2) return 56;
    }

    MetaFile lm{};
    std::vector<uint8_t> fcs, fvs, bcs, bvs;
    std::string lerr;
    bool lb = LoadBundle(L"cache", lh, lm, &fcs, &fvs, &bcs, &bvs, &lerr);
    std::printf("LoadBundle=%d err=%s crc=%08x\n", static_cast<int>(lb), lerr.c_str(), lm.bundle_crc32);
    if (!lb || lm.bundle_crc32 != r.meta.bundle_crc32 || bcs != r.fallback_cs) return 15;

    ConvertRequest ra = req;
    ra.as_bytecode = {1, 2, 3};
    ra.layout_hash = 12345;
    ConvertResult rAs = ConvertMeshShader(ra);
    std::printf("as reject ok=%d hr=%08x flags=%08x reason=%s\n", static_cast<int>(rAs.ok),
                static_cast<unsigned>(rAs.hresult), rAs.flags, rAs.reason.c_str());
    if (rAs.ok || rAs.hresult != static_cast<std::int32_t>(0x80070057L) ||
        !(rAs.flags & kVariantFlagRejected) || !(rAs.flags & kVariantFlagAmplification))
        return 16;
    {
        // M10: JSON de fallo con hresult/hr "0x%08x".
        char name[128];
        std::snprintf(name, sizeof name, "%llu_%016llx.json", static_cast<unsigned long long>(req.mesh_group_id),
                      static_cast<unsigned long long>(ms8));
        std::string j;
        const bool readOk = ReadTextFile(std::wstring(L"failed\\") + std::filesystem::path(name).wstring(), j);
        const bool jsonOk = readOk && Contains(j, "\"hresult\":\"0x80070057\"") && Contains(j, "\"hr\":\"0x80070057\"");
        std::printf("json_fail_0x ok=%d file=%s\n", static_cast<int>(jsonOk), name);
        if (!jsonOk) return 24;
    }

    ConvertRequest rt = req;
    rt.output_topology = 1;
    rt.layout_hash = 999;
    ConvertResult rTopo = ConvertMeshShader(rt);
    std::printf("topo reject ok=%d hr=%08x flags=%08x reason=%s\n", static_cast<int>(rTopo.ok),
                static_cast<unsigned>(rTopo.hresult), rTopo.flags, rTopo.reason.c_str());
    if (rTopo.ok || rTopo.hresult != static_cast<std::int32_t>(0x80070057L) || !(rTopo.flags & kVariantFlagRejected))
        return 17;
    {
        char name[128];
        std::snprintf(name, sizeof name, "%llu_%016llx.json", static_cast<unsigned long long>(req.mesh_group_id),
                      static_cast<unsigned long long>(ms8));
        std::string j;
        const bool readOk = ReadTextFile(std::wstring(L"failed\\") + std::filesystem::path(name).wstring(), j);
        const bool jsonOk = readOk && Contains(j, "\"hresult\":\"0x80070057\"") &&
                            Contains(j, "\"hr\":\"0x80070057\"") && Contains(j, "output topology != triangle (3)");
        std::printf("json_fail_topo_0x ok=%d file=%s\n", static_cast<int>(jsonOk), name);
        if (!jsonOk) return 40;
    }

    // Contrato §3.6: las dos rutas de topologia (request registro 3=TRIANGLE
    // y metadata DXIL 2=TRIANGLE) comparten predicado y E_INVALIDARG.
    if (!RunTopologyContractPure()) return 41;

    ConvertRequest rf = req;
    rf.force_fallback = true;
    rf.layout_hash = lh ^ 1;
    rf.cache_root = L"cache_fb";
    ConvertResult rFb = ConvertMeshShader(rf);
    std::printf("force_fb ok=%d fast_avail=%d fb_avail=%d reason=%s\n", static_cast<int>(rFb.ok),
                static_cast<int>((rFb.meta.fast.flags & kVariantFlagAvailable) != 0),
                static_cast<int>((rFb.meta.fallback.flags & kVariantFlagAvailable) != 0), rFb.reason.c_str());
    if (!rFb.ok || (rFb.meta.fast.flags & kVariantFlagAvailable) ||
        !(rFb.meta.fallback.flags & kVariantFlagAvailable))
        return 18;

    std::int32_t lhr = 0;
    std::string lerr2;
    auto low = Lower16Bytecode(ps, &lhr, &lerr2);
    std::printf("Lower16 ps hr=%08x size=%zu err=%s\n", static_cast<unsigned>(lhr), low.size(), lerr2.c_str());
    if (lhr != 0 || low.empty()) return 19;
    {
        std::string lowll, lerr3;
        if (dxc::Disassemble(low, &lowll, &lerr3) != 0 || Contains(lowll, "!dbg") || Contains(lowll, "@llvm.dbg"))
            return 25;
        std::printf("Lower16 ps debug_stripped=1\n");
    }

    auto nvs = NullVsBytecode();
    std::printf("NullVs size=%zu\n", nvs.size());
    if (nvs.empty()) return 20;
    if (dxc::Disassemble(nvs, &ll, &err) != 0) return 21;

    // Limites acotados: shader_max_prims < maxPrims y SetMeshOutputCounts
    // dinamico => FAST descartado, FALLBACK sigue disponible.
    {
        ConvertRequest rb = req;
        rb.layout_hash = lh ^ 2;
        rb.shader_max_prims = 100;
        rb.cache_root = L"cache_bound";
        ConvertResult rB = ConvertMeshShader(rb);
        std::printf("bound_prims ok=%d fast_avail=%d fb_avail=%d reason=%s\n", static_cast<int>(rB.ok),
                    static_cast<int>((rB.meta.fast.flags & kVariantFlagAvailable) != 0),
                    static_cast<int>((rB.meta.fallback.flags & kVariantFlagAvailable) != 0), rB.reason.c_str());
        if (!rB.ok || (rB.meta.fast.flags & kVariantFlagAvailable) ||
            !(rB.meta.fallback.flags & kVariantFlagAvailable))
            return 22;
        ConvertRequest rv = req;
        rv.layout_hash = lh ^ 3;
        rv.shader_max_verts = 32;
        rv.cache_root = L"cache_bound";
        ConvertResult rV = ConvertMeshShader(rv);
        std::printf("bound_verts ok=%d fast_avail=%d fb_avail=%d reason=%s\n", static_cast<int>(rV.ok),
                    static_cast<int>((rV.meta.fast.flags & kVariantFlagAvailable) != 0),
                    static_cast<int>((rV.meta.fallback.flags & kVariantFlagAvailable) != 0), rV.reason.c_str());
        if (!rV.ok || (rV.meta.fast.flags & kVariantFlagAvailable) ||
            !(rV.meta.fallback.flags & kVariantFlagAvailable))
            return 23;
    }

    // C5: secuencia de cache poisoning:
    //  (1) force_fallback -> bundle fallback-only;
    //  (2) allow_fast=true mismo layout_hash -> reconvierte y publica ambas;
    //  (3) allow_fast=true -> hit de cache.
    {
        const std::filesystem::path poisonRoot = MakeUniqueTempDir(L"cache_poison");
        TempDirCleanup poisonGuard{poisonRoot};
        ConvertRequest rp = req;
        rp.layout_hash = lh ^ 0x00000000000F0F0FULL;
        rp.cache_root = poisonRoot.wstring();
        rp.failed_dir = (poisonRoot / L"failed").wstring();
        rp.log_dir = poisonRoot.wstring();
        rp.force_fallback = true;
        ConvertResult p1 = ConvertMeshShader(rp);
        std::printf("poison1 force_fb ok=%d cache=%d fast=%d fb=%d\n", static_cast<int>(p1.ok),
                    static_cast<int>(p1.from_cache),
                    static_cast<int>((p1.meta.fast.flags & kVariantFlagAvailable) != 0),
                    static_cast<int>((p1.meta.fallback.flags & kVariantFlagAvailable) != 0));
        if (!p1.ok || (p1.meta.fast.flags & kVariantFlagAvailable) ||
            !(p1.meta.fallback.flags & kVariantFlagAvailable))
            return 26;
        rp.force_fallback = false;
        ConvertResult p2 = ConvertMeshShader(rp);
        std::printf("poison2 allow_fast ok=%d cache=%d fast=%d index_only=%d fb=%d\n", static_cast<int>(p2.ok),
                    static_cast<int>(p2.from_cache),
                    static_cast<int>((p2.meta.fast.flags & kVariantFlagAvailable) != 0),
                    static_cast<int>((p2.meta.fast.flags & kVariantFlagIndexOnly) != 0),
                    static_cast<int>((p2.meta.fallback.flags & kVariantFlagAvailable) != 0));
        if (!p2.ok || p2.from_cache || (p2.meta.fast.flags & (kVariantFlagAvailable | kVariantFlagIndexOnly)) !=
                                                (kVariantFlagAvailable | kVariantFlagIndexOnly) ||
            !(p2.meta.fallback.flags & kVariantFlagAvailable))
            return 27;
        ConvertResult p3 = ConvertMeshShader(rp);
        std::printf("poison3 cache_hit ok=%d cache=%d fast=%d\n", static_cast<int>(p3.ok),
                    static_cast<int>(p3.from_cache),
                    static_cast<int>((p3.meta.fast.flags & kVariantFlagAvailable) != 0));
        if (!p3.ok || !p3.from_cache || !(p3.meta.fast.flags & kVariantFlagAvailable)) return 28;
        // force_fallback=true sobre bundle con FAST puede reutilizarse (fallback valido).
        ConvertRequest p4req = rp;
        p4req.force_fallback = true;
        ConvertResult p4 = ConvertMeshShader(p4req);
        if (!p4.ok || !p4.from_cache) return 29;
    }

    // B2: bundle con el mismo layout_hash pero hash de request distinto no se acepta.
    {
        ConvertRequest rb = req;
        rb.layout_hash = lh ^ 0x000000000000B2B2ULL;
        rb.cache_root = L"cache_b2";
        ConvertResult b1 = ConvertMeshShader(rb);
        if (!b1.ok) return 30;
        ConvertRequest rb2 = rb;
        rb2.dxil_ms_hash = ms8 ^ 0xDEADBEEFULL;
        ConvertResult b2 = ConvertMeshShader(rb2);
        std::printf("b2_hash_mismatch ok=%d cache=%d\n", static_cast<int>(b2.ok), static_cast<int>(b2.from_cache));
        if (!b2.ok || b2.from_cache) return 31;
    }

    // B9: LoadBundle rechaza meta.bin con max_groups incoherente.
    {
        ConvertRequest rc = req;
        rc.layout_hash = lh ^ 0x000000000000B9B9ULL;
        rc.cache_root = L"cache_b9";
        rc.force_fallback = true;
        ConvertResult c1 = ConvertMeshShader(rc);
        if (!c1.ok) return 32;
        MetaFile m{};
        std::string lerr4;
        if (!LoadBundle(rc.cache_root, rc.layout_hash, m, nullptr, nullptr, nullptr, nullptr, &lerr4)) return 33;
        const std::wstring metaPath = BundleDir(rc.cache_root, rc.layout_hash) + L"\\meta.bin";
        std::vector<uint8_t> bytes;
        {
            std::ifstream in(std::filesystem::path(metaPath), std::ios::binary);
            bytes.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }
        if (bytes.size() != sizeof(MetaFile)) return 34;
        uint32_t badGroups = m.fallback.max_groups + 1;
        std::memcpy(bytes.data() + 128 + 12, &badGroups, 4);
        {
            std::ofstream out(std::filesystem::path(metaPath), std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        MetaFile bad{};
        std::string berr;
        const bool rejected = !LoadBundle(rc.cache_root, rc.layout_hash, bad, nullptr, nullptr, nullptr, nullptr, &berr);
        std::printf("b9_corrupt_rejected=%d err=%s\n", static_cast<int>(rejected), berr.c_str());
        if (!rejected) return 35;
    }

    std::printf("RESULT_OK\n");
    return 0;
}
