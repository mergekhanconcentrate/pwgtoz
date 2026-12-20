// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Pruebas C++ del contrato mesh_registry.bin v1 y del lector O(1) (Hito 2).
// Incluye:
//  - validacion de layout/constantes/helpers de shared/mesh_registry.h
//  - CRC-32 IEEE
//  - carga/validacion de bins validos e invalidos construidos en memoria
//  - indice open-addressing con colisiones/linear probing
//  - entrada con entry_crc32 invalido ignorada en lookup (pero visible en EntryAt/dump)
//  - dominios cerrados de entrada y degradacion artifact_crc32==0
//  - decision efectiva Resolve() (flags/classification/topology/hashes/grupo)
//  - CLI --dump-registry <path> con el JSON exacto para el test cruzado Python.
#include <windows.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <share.h>
#include <string>
#include <string_view>
#include <vector>

#include "../../shared/mesh_registry.h"
#include "../../src/proxy/registry_loader.h"

// Agility SDK: el loader de D3D12 lee D3D12SDKVersion/D3D12SDKPath del EXE. Se
// activan en main() solo si existe <exeDir>\D3D12\D3D12Core.dll; si no, quedan
// neutralizados (0/"") para no alterar hosts sin Agility (Windows 10 inbox).
extern "C" {
__declspec(dllexport) UINT D3D12SDKVersion = 0;
__declspec(dllexport) const char* D3D12SDKPath = "";
}

namespace {

void ConfigureAgilitySdkExportsAtStartup() {
    wchar_t exePath[2048] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, 2048);
    if (n == 0 || n >= 2048) return;
    std::wstring exeDir(exePath, n);
    const size_t slash = exeDir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    exeDir.resize(slash);
    const std::wstring corePath = exeDir + L"\\D3D12\\D3D12Core.dll";
    if (GetFileAttributesW(corePath.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    D3D12SDKVersion = 618;       // Agility SDK 1.618.3
    D3D12SDKPath = ".\\D3D12\\";  // relativo al directorio del EXE
}

using namespace mh::registry;

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void CheckName(bool cond, const char* what, const char* detail) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s (%s)\n", what, detail);
        ++g_failures;
    }
}

// ---------------------------------------------------------------------------
// Helpers de layout/construccion de bins de prueba
// ---------------------------------------------------------------------------
constexpr size_t kHdrMagic = 0;
constexpr size_t kHdrVersion = 4;
constexpr size_t kHdrHeaderSize = 6;
constexpr size_t kHdrFlags = 8;
constexpr size_t kHdrEntryCount = 12;
constexpr size_t kHdrEntrySize = 16;
constexpr size_t kHdrEntriesOffset = 20;
constexpr size_t kHdrIndexOffset = 24;
constexpr size_t kHdrIndexCapacity = 28;
constexpr size_t kHdrBlobsOffset = 32;
constexpr size_t kHdrBlobsSize = 36;
constexpr size_t kHdrTotalSize = 40;
constexpr size_t kHdrCrc32 = 44;
constexpr size_t kHdrReserved = 48;
constexpr size_t kEntryCrcOff = 128;
constexpr size_t kEntryNameOffsetOff = 172;
constexpr size_t kEntryNameLengthOff = 176;
constexpr size_t kEntryArtifactCrcOff = 180;

void WriteU32At(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off + 0] = static_cast<uint8_t>(x & 0xFFu);
    v[off + 1] = static_cast<uint8_t>((x >> 8) & 0xFFu);
    v[off + 2] = static_cast<uint8_t>((x >> 16) & 0xFFu);
    v[off + 3] = static_cast<uint8_t>((x >> 24) & 0xFFu);
}

uint32_t ReadU32At(const std::vector<uint8_t>& v, size_t off) {
    return static_cast<uint32_t>(v[off]) | (static_cast<uint32_t>(v[off + 1]) << 8) |
           (static_cast<uint32_t>(v[off + 2]) << 16) | (static_cast<uint32_t>(v[off + 3]) << 24);
}

void AppendU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
}

void AppendBytes(std::vector<uint8_t>& v, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    v.insert(v.end(), b, b + n);
}

void RefreshGlobalCrc(std::vector<uint8_t>& v) {
    WriteU32At(v, kHdrCrc32, 0);
    const uint32_t crc = Crc32Ieee(v.data(), v.size());
    WriteU32At(v, kHdrCrc32, crc);
}

uint32_t ComputeEntryCrcForTest(const MregEntry& e) {
    uint8_t buf[sizeof(MregEntry)];
    std::memcpy(buf, &e, sizeof buf);
    std::memset(buf + kEntryCrcOff, 0, 4);
    return Crc32Ieee(buf, sizeof buf);
}

struct EntrySpec {
    MregEntry entry{};
    bool hasName = false;
    std::string name;
    bool autoCrc = true;
    // Si true, BuildRegistry respeta name_artifact tal cual (para tests de
    // combinaciones invalidas como NO_NAME + name_length != 0).
    bool preserveNameArtifact = false;
};

MregEntry MakeBaseEntry(uint64_t layoutHash, uint64_t mgid = 0x1122334455667788ull) {
    MregEntry e{};
    e.identity.mesh_group_id = mgid;
    e.identity.layout_hash = layoutHash;
    e.identity.dxil_ms_hash = 0x1000000000000001ull;
    e.identity.dxil_ps_hash = 0x2000000000000002ull;
    e.identity.dxil_as_hash = 0;
    e.identity.root_sig_hash = 0x3000000000000003ull;
    e.identity.asset_hash = 0x4000000000000004ull;

    e.geometry.vertex_stride = 24;
    e.geometry.vertex_count = 100;
    e.geometry.index_count = 300;
    e.geometry.meshlet_count = 2;
    e.geometry.unique_vertex_index_count = 100;
    e.geometry.primitive_index_count = 100;
    e.geometry.meshlet_subset_count = 1;
    e.geometry.index_subset_count = 1;
    e.geometry.last_meshlet_vert_count = 20;
    e.geometry.last_meshlet_prim_count = 30;
    e.geometry.vertex_attribute_mask = kVertexAttrPosition | kVertexAttrNormal;
    e.geometry.index_size = 4;
    e.geometry.unique_vertex_index_size = 4;
    e.geometry.shader_max_verts = 64;
    e.geometry.shader_max_prims = 126;
    e.geometry.numthreads_x = 128;
    e.geometry.numthreads_y = 1;
    e.geometry.numthreads_z = 1;
    e.geometry.output_topology = static_cast<uint16_t>(MregOutputTopology::TRIANGLE);

    e.classify.classification = static_cast<uint32_t>(MregClassification::STATIC_FAST_PATH);
    e.classify.flags = static_cast<uint32_t>(MregFlags::INDEX_ONLY_FASTPATH);
    e.classify.convert_abi = kConvertAbiCurrent;
    e.classify.entry_crc32 = 0;

    e.limits.bbox_min[0] = -1.0f;
    e.limits.bbox_min[1] = -2.0f;
    e.limits.bbox_min[2] = -3.0f;
    e.limits.bbox_max[0] = 1.0f;
    e.limits.bbox_max[1] = 2.0f;
    e.limits.bbox_max[2] = 3.0f;
    e.limits.sphere_center[0] = 0.5f;
    e.limits.sphere_center[1] = -0.25f;
    e.limits.sphere_center[2] = 1.5f;
    e.limits.sphere_radius = 5.0f;

    e.name_artifact.name_offset = kMregNoName;
    e.name_artifact.name_length = 0;
    e.name_artifact.artifact_crc32 = 0xCAFEBABEu;
    return e;
}

EntrySpec Spec(MregEntry e, bool autoCrc = true) {
    EntrySpec s;
    s.entry = e;
    s.autoCrc = autoCrc;
    return s;
}

std::vector<uint8_t> BuildRegistry(const std::vector<EntrySpec>& specs) {
    std::vector<MregEntry> entries;
    entries.reserve(specs.size());
    std::vector<uint8_t> blobs;

    for (const EntrySpec& sp : specs) {
        MregEntry e = sp.entry;
        if (sp.hasName) {
            e.name_artifact.name_offset = static_cast<uint32_t>(blobs.size());
            e.name_artifact.name_length = static_cast<uint32_t>(sp.name.size());
            AppendBytes(blobs, sp.name.data(), sp.name.size());
        } else if (!sp.preserveNameArtifact) {
            e.name_artifact.name_offset = kMregNoName;
            e.name_artifact.name_length = 0;
        }
        if (sp.autoCrc) e.classify.entry_crc32 = ComputeEntryCrcForTest(e);
        entries.push_back(e);
    }

    const uint32_t count = static_cast<uint32_t>(entries.size());
    uint32_t capacity = 0;
    if (count > 0) {
        uint64_t minCap = 2ull * static_cast<uint64_t>(count);
        if (minCap < 8ull) minCap = 8ull;
        uint64_t cap = 8ull;
        while (cap < minCap) cap <<= 1;
        capacity = static_cast<uint32_t>(cap);
    }

    const uint64_t entriesOff = kMregEntriesOffset;
    const uint64_t indexOff = entriesOff + static_cast<uint64_t>(count) * kMregEntrySize;
    const uint64_t indexEnd = indexOff + static_cast<uint64_t>(capacity) * sizeof(uint32_t);
    const uint64_t blobsOff = blobs.empty() ? 0ull : indexEnd;
    const uint64_t blobsSize = blobs.size();
    const uint64_t dataEnd = blobs.empty() ? indexEnd : indexEnd + blobsSize;
    const uint64_t total = (dataEnd + 7ull) & ~7ull;

    std::vector<uint32_t> slots(capacity, kMregIndexEmpty);
    if (capacity != 0) {
        const uint32_t mask = capacity - 1u;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t pos = SlotForLayoutHash(entries[i].identity.layout_hash, capacity);
            while (slots[pos] != kMregIndexEmpty) pos = (pos + 1u) & mask;
            slots[pos] = i;
        }
    }

    MregHeader h{};
    h.magic = kMregMagic;
    h.version = kMregVersion;
    h.header_size = kMregHeaderSize;
    h.flags = static_cast<uint32_t>(MregHeaderFlags::CRC32_VALID);
    if (count > 0) h.flags |= static_cast<uint32_t>(MregHeaderFlags::INDEX_PRESENT);
    if (!blobs.empty()) h.flags |= static_cast<uint32_t>(MregHeaderFlags::BLOBS_PRESENT);
    h.entry_count = count;
    h.entry_size = kMregEntrySize;
    h.entries_offset = static_cast<uint32_t>(entriesOff);
    h.index_offset = static_cast<uint32_t>(indexOff);
    h.index_capacity = capacity;
    h.blobs_offset = static_cast<uint32_t>(blobsOff);
    h.blobs_size = static_cast<uint32_t>(blobsSize);
    h.total_size = static_cast<uint32_t>(total);
    h.crc32 = 0;
    h.reserved[0] = 0;
    h.reserved[1] = 0;

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(total));
    AppendBytes(out, &h, sizeof h);
    for (const MregEntry& e : entries) AppendBytes(out, &e, sizeof e);
    for (uint32_t s : slots) AppendU32(out, s);
    if (!blobs.empty()) AppendBytes(out, blobs.data(), blobs.size());
    if (out.size() < total) out.resize(static_cast<size_t>(total), 0);
    RefreshGlobalCrc(out);
    return out;
}

// ---------------------------------------------------------------------------
// JSON dump (usado por --dump-registry y por tests de formato)
// ---------------------------------------------------------------------------
void AppendJsonEscaped(std::string& out, std::string_view s) {
    static const char* kHex = "0123456789abcdef";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                out += "\\u00";
                out += kHex[c >> 4];
                out += kHex[c & 15];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
}

void AppendQuoted(std::string& out, std::string_view s) {
    out += '"';
    AppendJsonEscaped(out, s);
    out += '"';
}

// Precision roundtrip float32 con %.9g. NaN/Inf se emiten como strings JSON
// ("NaN", "Infinity", "-Infinity") para mantener JSON estrictamente valido.
void AppendFloat(std::string& out, float v) {
    if (std::isnan(v)) {
        out += "\"NaN\"";
        return;
    }
    if (std::isinf(v)) {
        out += (v < 0.0f) ? "\"-Infinity\"" : "\"Infinity\"";
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.9g", static_cast<double>(v));
    out += buf;
}

void AppendU64(std::string& out, uint64_t v) { out += std::to_string(v); }

std::string BuildDumpJson(const RegistryTable& t) {
    const MregHeader& h = t.Header();
    std::string out;
    out.reserve(1024 + t.EntryCount() * 768);
    out += "{\"header\":{";
    out += "\"magic\":"; AppendU64(out, h.magic);
    out += ",\"version\":"; AppendU64(out, h.version);
    out += ",\"header_size\":"; AppendU64(out, h.header_size);
    out += ",\"flags\":"; AppendU64(out, h.flags);
    out += ",\"entry_count\":"; AppendU64(out, h.entry_count);
    out += ",\"entry_size\":"; AppendU64(out, h.entry_size);
    out += ",\"entries_offset\":"; AppendU64(out, h.entries_offset);
    out += ",\"index_offset\":"; AppendU64(out, h.index_offset);
    out += ",\"index_capacity\":"; AppendU64(out, h.index_capacity);
    out += ",\"blobs_offset\":"; AppendU64(out, h.blobs_offset);
    out += ",\"blobs_size\":"; AppendU64(out, h.blobs_size);
    out += ",\"total_size\":"; AppendU64(out, h.total_size);
    out += ",\"crc32\":"; AppendU64(out, h.crc32);
    out += ",\"reserved\":[";
    AppendU64(out, h.reserved[0]);
    out += ',';
    AppendU64(out, h.reserved[1]);
    out += "]},\"entries\":[";

    for (uint32_t i = 0; i < t.EntryCount(); ++i) {
        const MregEntry* ep = t.EntryAt(i);
        if (!ep) continue;
        const MregEntry& e = *ep;
        if (i != 0) out += ',';
        out += "{\"identity\":{";
        out += "\"mesh_group_id\":"; AppendU64(out, e.identity.mesh_group_id);
        out += ",\"layout_hash\":"; AppendU64(out, e.identity.layout_hash);
        out += ",\"dxil_ms_hash\":"; AppendU64(out, e.identity.dxil_ms_hash);
        out += ",\"dxil_ps_hash\":"; AppendU64(out, e.identity.dxil_ps_hash);
        out += ",\"dxil_as_hash\":"; AppendU64(out, e.identity.dxil_as_hash);
        out += ",\"root_sig_hash\":"; AppendU64(out, e.identity.root_sig_hash);
        out += ",\"asset_hash\":"; AppendU64(out, e.identity.asset_hash);
        out += "},\"geometry\":{";
        out += "\"vertex_stride\":"; AppendU64(out, e.geometry.vertex_stride);
        out += ",\"vertex_count\":"; AppendU64(out, e.geometry.vertex_count);
        out += ",\"index_count\":"; AppendU64(out, e.geometry.index_count);
        out += ",\"meshlet_count\":"; AppendU64(out, e.geometry.meshlet_count);
        out += ",\"unique_vertex_index_count\":"; AppendU64(out, e.geometry.unique_vertex_index_count);
        out += ",\"primitive_index_count\":"; AppendU64(out, e.geometry.primitive_index_count);
        out += ",\"meshlet_subset_count\":"; AppendU64(out, e.geometry.meshlet_subset_count);
        out += ",\"index_subset_count\":"; AppendU64(out, e.geometry.index_subset_count);
        out += ",\"last_meshlet_vert_count\":"; AppendU64(out, e.geometry.last_meshlet_vert_count);
        out += ",\"last_meshlet_prim_count\":"; AppendU64(out, e.geometry.last_meshlet_prim_count);
        out += ",\"vertex_attribute_mask\":"; AppendU64(out, e.geometry.vertex_attribute_mask);
        out += ",\"index_size\":"; AppendU64(out, e.geometry.index_size);
        out += ",\"unique_vertex_index_size\":"; AppendU64(out, e.geometry.unique_vertex_index_size);
        out += ",\"shader_max_verts\":"; AppendU64(out, e.geometry.shader_max_verts);
        out += ",\"shader_max_prims\":"; AppendU64(out, e.geometry.shader_max_prims);
        out += ",\"numthreads_x\":"; AppendU64(out, e.geometry.numthreads_x);
        out += ",\"numthreads_y\":"; AppendU64(out, e.geometry.numthreads_y);
        out += ",\"numthreads_z\":"; AppendU64(out, e.geometry.numthreads_z);
        out += ",\"output_topology\":"; AppendU64(out, e.geometry.output_topology);
        out += "},\"classify\":{";
        out += "\"classification\":"; AppendU64(out, e.classify.classification);
        out += ",\"flags\":"; AppendU64(out, e.classify.flags);
        out += ",\"convert_abi\":"; AppendU64(out, e.classify.convert_abi);
        out += ",\"entry_crc32\":"; AppendU64(out, e.classify.entry_crc32);
        out += "},\"limits\":{\"bbox_min\":[";
        AppendFloat(out, e.limits.bbox_min[0]);
        out += ',';
        AppendFloat(out, e.limits.bbox_min[1]);
        out += ',';
        AppendFloat(out, e.limits.bbox_min[2]);
        out += "],\"bbox_max\":[";
        AppendFloat(out, e.limits.bbox_max[0]);
        out += ',';
        AppendFloat(out, e.limits.bbox_max[1]);
        out += ',';
        AppendFloat(out, e.limits.bbox_max[2]);
        out += "],\"sphere_center\":[";
        AppendFloat(out, e.limits.sphere_center[0]);
        out += ',';
        AppendFloat(out, e.limits.sphere_center[1]);
        out += ',';
        AppendFloat(out, e.limits.sphere_center[2]);
        out += "],\"sphere_radius\":";
        AppendFloat(out, e.limits.sphere_radius);
        out += "},\"name_artifact\":{";
        out += "\"name_offset\":"; AppendU64(out, e.name_artifact.name_offset);
        out += ",\"name_length\":"; AppendU64(out, e.name_artifact.name_length);
        out += ",\"artifact_crc32\":"; AppendU64(out, e.name_artifact.artifact_crc32);
        out += "},\"name\":";
        if (e.name_artifact.name_offset == kMregNoName) {
            out += "null";
        } else {
            const std::string_view sv = t.NameOf(e);
            if (e.name_artifact.name_length > 0 && sv.empty()) {
                out += "null";  // UTF-8 invalido
            } else {
                AppendQuoted(out, sv);
            }
        }
        out += '}';
    }
    out += "]}";
    return out;
}

int DumpRegistry(const wchar_t* path) {
    RegistryTable t;
    if (!t.LoadFromFile(path)) {
        std::fprintf(stderr, "mesh_registry_tests: --dump-registry: %s\n",
                     t.LastError().empty() ? "load failed" : t.LastError().c_str());
        return 2;
    }
    const std::string json = BuildDumpJson(t);
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    return 0;
}

std::wstring WidenArg(const char* s) {
    if (!s) return L"";
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    return w;
}

// ---------------------------------------------------------------------------
// Utilidades de tests
// ---------------------------------------------------------------------------
void CheckRejected(const char* what, const std::vector<uint8_t>& bin) {
    RegistryTable t;
    const bool ok = t.LoadFromMemory(bin);
    if (ok || t.Loaded() || t.EntryCount() != 0 || t.LastError().empty()) {
        std::fprintf(stderr, "FAIL: fichero invalido aceptado: %s (ok=%d loaded=%d entries=%u err='%s')\n", what,
                     ok ? 1 : 0, t.Loaded() ? 1 : 0, t.EntryCount(), t.LastError().c_str());
        ++g_failures;
    }
}

MregEntry MakeFastEntryWithFlag(uint32_t flag) {
    MregEntry e = MakeBaseEntry(0x5555000000000000ull);
    e.classify.flags |= flag;
    return e;
}

void CheckDomainInvalidSpec(const char* what, const EntrySpec& sp, uint32_t expectedBit) {
    const uint64_t hash = sp.entry.identity.layout_hash;
    const std::vector<uint8_t> bin = BuildRegistry({sp});
    RegistryTable t;
    if (!t.LoadFromMemory(bin)) {
        std::fprintf(stderr, "FAIL: dominio '%s': el fichero deberia cargar (err=%s)\n", what,
                     t.LastError().c_str());
        ++g_failures;
        return;
    }
    const uint32_t inv = t.EntryInvalidMask(0);
    if (inv != expectedBit || t.EntryValid(0) || t.FindByLayoutHash(hash) != nullptr) {
        std::fprintf(stderr, "FAIL: dominio '%s': mask=0x%x esperado=0x%x\n", what, inv, expectedBit);
        ++g_failures;
    }
    const Resolution r = t.Resolve(hash);
    if (r.found || r.entry != nullptr || r.useFastPath || !r.fallbackRequired ||
        r.effectiveClassification != MregClassification::FULL_COMPUTE_FALLBACK ||
        (r.reasonMask & kReasonEntryInvalidDomain) == 0) {
        std::fprintf(stderr, "FAIL: dominio '%s': Resolve deberia caer a fallback (reason=%s mask=0x%x)\n", what,
                     r.reason, r.reasonMask);
        ++g_failures;
    }
}

template <typename Fn>
void CheckDomainInvalid(const char* what, Fn mutate, uint32_t expectedBit) {
    MregEntry e = MakeBaseEntry(0x7777000000000000ull);
    mutate(e);
    CheckDomainInvalidSpec(what, Spec(e), expectedBit);
}

struct DecisionExpect {
    bool expectFound = true;
    MregClassification effective = MregClassification::FULL_COMPUTE_FALLBACK;
    bool useFastPath = false;
    bool fallbackRequired = true;
    bool rejected = false;
    const char* reason = nullptr;
    uint32_t reasonMaskHas = 0;
};

void CheckDecision(const char* what, const MregEntry& eIn, const DecisionExpect& ex) {
    EntrySpec sp = Spec(eIn);
    const std::vector<uint8_t> bin = BuildRegistry({sp});
    RegistryTable t;
    if (!t.LoadFromMemory(bin)) {
        std::fprintf(stderr, "FAIL: decision '%s': load fallo (%s)\n", what, t.LastError().c_str());
        ++g_failures;
        return;
    }
    const Resolution r = t.Resolve(eIn.identity.layout_hash);
    bool ok = true;
    ok = ok && (r.found == ex.expectFound);
    ok = ok && (r.effectiveClassification == ex.effective);
    ok = ok && (r.useFastPath == ex.useFastPath);
    ok = ok && (r.fallbackRequired == ex.fallbackRequired);
    ok = ok && (r.rejected == ex.rejected);
    ok = ok && (ex.expectFound ? (r.entry != nullptr) : (r.entry == nullptr));
    if (ex.reason) ok = ok && (std::strcmp(r.reason, ex.reason) == 0);
    if (ex.reasonMaskHas) ok = ok && ((r.reasonMask & ex.reasonMaskHas) == ex.reasonMaskHas);
    if (!ok) {
        std::fprintf(stderr,
                     "FAIL: decision '%s': found=%d eff=%u fast=%d fb=%d rej=%d reason=%s mask=0x%x\n", what,
                     r.found ? 1 : 0, static_cast<unsigned>(r.effectiveClassification), r.useFastPath ? 1 : 0,
                     r.fallbackRequired ? 1 : 0, r.rejected ? 1 : 0, r.reason, r.reasonMask);
        ++g_failures;
    }
}

std::wstring GetEnvString(const wchar_t* name) {
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need == 0) return L"";
    std::wstring v(static_cast<size_t>(need), L'\0');
    const DWORD got = GetEnvironmentVariableW(name, v.data(), need);
    if (got == 0) return L"";
    v.resize(static_cast<size_t>(got));
    return v;
}

// ---------------------------------------------------------------------------
// Suite
// ---------------------------------------------------------------------------
int RunRegistryLoaderTests() {
    g_failures = 0;

    // Layout/constantes/helpers de shared/mesh_registry.h (ademas de static_asserts del header).
    Check(sizeof(MregHeader) == 56, "sizeof(MregHeader)==56");
    Check(sizeof(MregEntry) == 184, "sizeof(MregEntry)==184");
    Check(offsetof(MregHeader, crc32) == 44, "offsetof(MregHeader, crc32)==44");
    Check(offsetof(MregEntry, classify) + offsetof(MregClassify, entry_crc32) == 128, "offsetof entry_crc32==128");
    Check(offsetof(MregEntry, name_artifact) + offsetof(MregNameArtifact, artifact_crc32) == 180,
          "offsetof artifact_crc32==180");
    Check(Mix64(0) == 0xE220A8397B1DCDAFull, "Mix64(0) vector conocido");
    Check(Mix64(1) == 0x910A2DEC89025CC1ull, "Mix64(1) vector conocido");
    Check(SlotForLayoutHash(0x0123456789ABCDEFull, 16) == 13, "SlotForLayoutHash vector conocido");
    Check(!IsFallbackRequired(0), "IsFallbackRequired(0)==false");
    Check(!IsFallbackRequired(static_cast<uint32_t>(MregFlags::NEEDS_LOWER16)), "NEEDS_LOWER16 no obliga fallback");
    Check(!IsFallbackRequired(static_cast<uint32_t>(MregFlags::NAN_SANITIZED)), "NAN_SANITIZED no obliga fallback");
    Check(!IsFallbackRequired(static_cast<uint32_t>(MregFlags::INDEX_ONLY_FASTPATH)),
          "INDEX_ONLY_FASTPATH no obliga fallback");
    Check(!IsFallbackRequired(static_cast<uint32_t>(MregFlags::ASSET_VERIFIED)), "ASSET_VERIFIED no obliga fallback");
    Check(IsFallbackRequired(static_cast<uint32_t>(MregFlags::SKINNING)), "SKINNING obliga fallback");
    Check(IsFallbackRequired(static_cast<uint32_t>(MregFlags::SV_PRIMITIVE_ID_IN_PS)),
          "SV_PRIMITIVE_ID_IN_PS obliga fallback");
    Check(IsFallbackRequired(static_cast<uint32_t>(MregFlags::PSO_CREATE_FAILED)),
          "PSO_CREATE_FAILED obliga fallback");
    Check(IsFallbackRequired(1u << 18), "bit desconocido 18 obliga fallback");
    for (int bit = 0; bit <= 11; ++bit) {
        char what[64];
        std::snprintf(what, sizeof what, "FALLBACK_REQUIRED_MASK bit %d", bit);
        Check(IsFallbackRequired(1u << bit), what);
    }

    // CRC-32 IEEE.
    Check(Crc32Ieee(nullptr, 0) == 0u, "CRC32 vacio == 0");
    Check(Crc32Ieee("123456789", 9) == 0xCBF43926u, "CRC32('123456789') == 0xCBF43926");
    Check(Crc32Ieee("abc", 3) == 0x352441C2u, "CRC32('abc') == 0x352441C2");

    // Fichero vacio valido.
    {
        const std::vector<uint8_t> emptyBin = BuildRegistry({});
        RegistryTable t;
        Check(t.LoadFromMemory(emptyBin), "registro vacio carga");
        Check(t.Loaded() && t.EntryCount() == 0 && t.InvalidEntryCount() == 0, "registro vacio: estado");
        Check(t.FindByLayoutHash(0x1234) == nullptr, "registro vacio: Find null");
        const Resolution r = t.Resolve(0x1234);
        Check(!r.found && !r.useFastPath && r.fallbackRequired &&
                  r.effectiveClassification == MregClassification::FULL_COMPUTE_FALLBACK,
              "registro vacio: Resolve fallback");
        Check(t.LastError().empty(), "registro vacio: sin error");

        // INDEX_PRESENT con entry_count==0 => rechazo.
        std::vector<uint8_t> bad = emptyBin;
        WriteU32At(bad, kHdrFlags, ReadU32At(bad, kHdrFlags) | 1u);
        RefreshGlobalCrc(bad);
        CheckRejected("INDEX_PRESENT con 0 entradas", bad);

        std::vector<uint8_t> badCap = emptyBin;
        WriteU32At(badCap, kHdrIndexCapacity, 8);
        RefreshGlobalCrc(badCap);
        CheckRejected("index_capacity!=0 con 0 entradas", badCap);
    }

    // Fichero valido con entrada fast-path y nombre UTF-8.
    const uint64_t kHashFast = 0x1111222233334444ull;
    const uint64_t kMgidFast = 0x1122334455667788ull;
    {
        EntrySpec sp = Spec(MakeBaseEntry(kHashFast, kMgidFast));
        sp.hasName = true;
        sp.name = "Dragon_LOD0/\xC3\xA9\xF0\x9F\x98\x80";
        const std::vector<uint8_t> bin = BuildRegistry({sp});
        RegistryTable t;
        Check(t.LoadFromMemory(bin), "fast-path bin valido carga");
        Check(t.Loaded() && t.EntryCount() == 1 && t.InvalidEntryCount() == 0, "fast-path: estado");
        const MregHeader& h = t.Header();
        Check(h.magic == kMregMagic && h.version == kMregVersion && h.entry_size == kMregEntrySize &&
                  h.index_capacity == 8 && h.total_size == bin.size(),
              "fast-path: header");
        const MregEntry* ep = t.EntryAt(0);
        Check(ep != nullptr, "EntryAt(0)");
        Check(t.EntryAt(1) == nullptr, "EntryAt(1) fuera de rango == null");
        Check(t.EntryValid(0), "entry valida");
        const MregEntry* fp = t.FindByLayoutHash(kHashFast);
        Check(fp != nullptr && fp->identity.mesh_group_id == kMgidFast, "FindByLayoutHash acierta");
        Check(t.FindByLayoutHash(0xDEADBEEFull) == nullptr, "FindByLayoutHash desconocido == null");
        Check(t.NameOf(*ep) == "Dragon_LOD0/\xC3\xA9\xF0\x9F\x98\x80", "NameOf UTF-8");
        const Resolution r = t.Resolve(kHashFast);
        Check(r.found && r.entry == ep && r.entryIndex == 0 && r.useFastPath &&
                  !r.fallbackRequired && !r.rejected &&
                  r.effectiveClassification == MregClassification::STATIC_FAST_PATH &&
                  r.inputClassification == MregClassification::STATIC_FAST_PATH &&
                  std::strcmp(r.reason, "fast_path") == 0 && r.reasonMask == 0,
              "Resolve fast-path");

        // Dump JSON basico.
        const std::string json = BuildDumpJson(t);
        Check(json.find("\"magic\":" + std::to_string(kMregMagic)) != std::string::npos, "dump: magic");
        Check(json.find("\"mesh_group_id\":" + std::to_string(kMgidFast)) != std::string::npos,
              "dump: mesh_group_id");
        Check(json.find("\"layout_hash\":" + std::to_string(kHashFast)) != std::string::npos, "dump: layout_hash");
        Check(json.find("\"name\":\"Dragon_LOD0/") != std::string::npos, "dump: nombre");
        Check(json.find("\"bbox_min\":[-1,-2,-3]") != std::string::npos, "dump: floats %.9g");
    }

    // Nombre con escapes JSON y nombre UTF-8 invalido.
    {
        EntrySpec sp1 = Spec(MakeBaseEntry(kHashFast));
        sp1.hasName = true;
        sp1.name = "a\"b\\c\n\t\r" + std::string("\x01", 1);
        EntrySpec sp2 = Spec(MakeBaseEntry(0x1111222233334445ull));
        sp2.hasName = true;
        sp2.name.clear();
        sp2.name.push_back(static_cast<char>(0xFF));
        sp2.name.push_back(static_cast<char>(0xFE));
        const std::vector<uint8_t> bin = BuildRegistry({sp1, sp2});
        RegistryTable t;
        Check(t.LoadFromMemory(bin), "bin con nombres carga");
        if (t.Loaded()) {
            const std::string json = BuildDumpJson(t);
            Check(json.find("\"name\":\"a\\\"b\\\\c\\n\\t\\r\\u0001\"") != std::string::npos,
                  "dump: escape JSON de nombre");
            Check(t.EntryValid(0), "nombre valido: entrada valida");
            Check(!t.EntryValid(1) && (t.EntryInvalidMask(1) & kEntryInvalidName) != 0,
                  "nombre UTF-8 invalido: entrada invalida (kEntryInvalidName)");
            Check(t.NameOf(*t.EntryAt(1)).empty(), "NameOf invalido UTF-8 devuelve vacio");
            Check(t.FindByLayoutHash(0x1111222233334445ull) == nullptr,
                  "nombre UTF-8 invalido: FindByLayoutHash ignora");
            const Resolution badNameR = t.Resolve(0x1111222233334445ull);
            Check(!badNameR.found && badNameR.entry == nullptr && !badNameR.useFastPath &&
                      badNameR.fallbackRequired &&
                      (badNameR.reasonMask & kReasonEntryInvalidDomain) != 0,
                  "nombre UTF-8 invalido: Resolve fallback");
            Check(json.find("\"name\":null}") != std::string::npos, "dump: nombre UTF-8 invalido => null");
        }
    }

    // Nombres: NO_NAME exige name_length == 0 (entrada invalida, raw en dump).
    {
        EntrySpec sp = Spec(MakeBaseEntry(0x1111222233334446ull));
        sp.entry.name_artifact.name_offset = kMregNoName;
        sp.entry.name_artifact.name_length = 3;
        sp.preserveNameArtifact = true;
        CheckDomainInvalidSpec("name_offset==NO_NAME con name_length!=0", sp, kEntryInvalidName);

        // El raw se conserva en EntryAt/dump aunque la entrada sea invalida.
        RegistryTable t;
        const std::vector<uint8_t> bin = BuildRegistry({sp});
        Check(t.LoadFromMemory(bin), "NO_NAME+length: fichero carga");
        if (t.Loaded() && t.EntryAt(0) != nullptr) {
            Check(t.EntryAt(0)->name_artifact.name_offset == kMregNoName &&
                      t.EntryAt(0)->name_artifact.name_length == 3,
                  "NO_NAME+length: EntryAt conserva raw");
            Check(t.NameOf(*t.EntryAt(0)).empty(), "NO_NAME+length: NameOf vacio");
            const std::string json = BuildDumpJson(t);
            Check(json.find("\"name_length\":3") != std::string::npos, "NO_NAME+length: dump raw");
        }
    }

    // Colisiones y linear probing.
    {
        const uint32_t cap = 8;
        uint32_t targetSlot = 0;
        std::vector<uint64_t> hashes;
        bool foundSlot = false;
        for (uint32_t slot = 0; slot < cap && !foundSlot; ++slot) {
            hashes.clear();
            for (uint64_t h = 1; h < 20000 && hashes.size() < 3; ++h) {
                if (SlotForLayoutHash(h, cap) == slot) hashes.push_back(h);
            }
            if (hashes.size() == 3) {
                targetSlot = slot;
                foundSlot = true;
            }
        }
        Check(foundSlot, "encontrar 3 hashes con colision en capacity 8");
        if (foundSlot) {
            std::vector<EntrySpec> specs;
            for (uint64_t h : hashes) specs.push_back(Spec(MakeBaseEntry(h, 100 + h)));
            const std::vector<uint8_t> bin = BuildRegistry(specs);
            RegistryTable t;
            Check(t.LoadFromMemory(bin), "bin con colisiones carga");
            if (t.Loaded()) {
                for (uint64_t h : hashes) {
                    const MregEntry* e = t.FindByLayoutHash(h);
                    Check(e != nullptr && e->identity.layout_hash == h, "linear probing encuentra colision");
                    const Resolution r = t.Resolve(h);
                    Check(r.found && r.useFastPath, "Resolve colision fast-path");
                }
                uint64_t absent = 0;
                for (uint64_t h = 1; h < 20000; ++h) {
                    bool isEntry = false;
                    for (uint64_t eh : hashes) isEntry = isEntry || (eh == h);
                    if (!isEntry && SlotForLayoutHash(h, cap) == targetSlot) {
                        absent = h;
                        break;
                    }
                }
                if (absent != 0) {
                    Check(t.FindByLayoutHash(absent) == nullptr, "linear probing clave ausente == null");
                    Check(!t.Resolve(absent).found, "Resolve clave ausente");
                }
            }
        }
    }

    // Entrada con entry_crc32 invalido: se ignora en lookup pero se conserva.
    {
        EntrySpec sp1 = Spec(MakeBaseEntry(kHashFast, kMgidFast));
        EntrySpec sp2 = Spec(MakeBaseEntry(0x2222333344445555ull, 0xAABBCCDDEEFF0011ull));
        sp2.entry.classify.entry_crc32 = 0xDEADBEEFu;
        sp2.autoCrc = false;
        const std::vector<uint8_t> bin = BuildRegistry({sp1, sp2});
        RegistryTable t;
        Check(t.LoadFromMemory(bin), "bin con entry_crc invalido carga");
        if (t.Loaded()) {
            Check(t.EntryCount() == 2, "entry_crc invalido: EntryCount conserva 2");
            Check(t.BadCrcEntryCount() == 1 && t.InvalidEntryCount() == 1, "entry_crc invalido: contadores");
            Check(t.EntryAt(1) != nullptr && t.EntryAt(1)->classify.entry_crc32 == 0xDEADBEEFu,
                  "entry_crc invalido: EntryAt muestra raw");
            Check(!t.EntryValid(1) && (t.EntryInvalidMask(1) & kEntryInvalidCrc) != 0,
                  "entry_crc invalido: mask");
            Check(t.FindByLayoutHash(0x2222333344445555ull) == nullptr,
                  "entry_crc invalido: FindByLayoutHash ignora");
            const Resolution badR = t.Resolve(0x2222333344445555ull);
            Check(!badR.found && badR.entry == nullptr && !badR.useFastPath && badR.fallbackRequired &&
                      (badR.reasonMask & kReasonEntryInvalidCrc) != 0 &&
                      std::strcmp(badR.reason, "entry_invalid_crc") == 0,
                  "entry_crc invalido: Resolve fallback crc");
            Check(t.FindByLayoutHash(kHashFast) != nullptr, "entry_crc invalido: otra entrada sigue valida");
            // El dump muestra ambas entradas.
            const std::string json = BuildDumpJson(t);
            Check(json.find("\"entry_crc32\":3735928559") != std::string::npos, "dump: muestra entry_crc raw");
        }
    }

    // Dominios cerrados de entrada.
    CheckDomainInvalid("output_topology!=3", [](MregEntry& e) { e.geometry.output_topology = 4; },
                       kEntryInvalidOutputTopology);
    CheckDomainInvalid("index_size=3", [](MregEntry& e) { e.geometry.index_size = 3; }, kEntryInvalidIndexSize);
    CheckDomainInvalid("uvi_size=1", [](MregEntry& e) { e.geometry.unique_vertex_index_size = 1; },
                       kEntryInvalidUviSize);
    CheckDomainInvalid("vertex_attribute_mask bit5", [](MregEntry& e) { e.geometry.vertex_attribute_mask |= (1u << 5); },
                       kEntryInvalidVertexAttrMask);
    CheckDomainInvalid("vertex_attribute_mask bit8", [](MregEntry& e) { e.geometry.vertex_attribute_mask |= (1u << 8); },
                       kEntryInvalidVertexAttrMask);
    CheckDomainInvalid("vertex_attribute_mask bit31", [](MregEntry& e) { e.geometry.vertex_attribute_mask |= (1u << 31); },
                       kEntryInvalidVertexAttrMask);
    CheckDomainInvalid("numthreads_y=0", [](MregEntry& e) { e.geometry.numthreads_y = 0; },
                       kEntryInvalidNumThreads);
    CheckDomainInvalid("shader_max_verts=0", [](MregEntry& e) { e.geometry.shader_max_verts = 0; },
                       kEntryInvalidShaderMax);
    CheckDomainInvalid("shader_max_prims=257", [](MregEntry& e) { e.geometry.shader_max_prims = 257; },
                       kEntryInvalidShaderMax);
    CheckDomainInvalid("bbox_min>bbox_max", [](MregEntry& e) { e.limits.bbox_min[0] = 10.0f; },
                       kEntryInvalidBbox);
    CheckDomainInvalid("bbox NaN", [](MregEntry& e) { e.limits.bbox_min[1] = std::numeric_limits<float>::quiet_NaN(); },
                       kEntryInvalidBbox);
    CheckDomainInvalid("bbox_min +Inf",
                       [](MregEntry& e) { e.limits.bbox_min[0] = std::numeric_limits<float>::infinity(); },
                       kEntryInvalidBbox);
    CheckDomainInvalid("bbox_max -Inf",
                       [](MregEntry& e) { e.limits.bbox_max[1] = -std::numeric_limits<float>::infinity(); },
                       kEntryInvalidBbox);
    CheckDomainInvalid("bbox_min -Inf (min<=max pero no finito)",
                       [](MregEntry& e) { e.limits.bbox_min[2] = -std::numeric_limits<float>::infinity(); },
                       kEntryInvalidBbox);
    CheckDomainInvalid("bbox_max +Inf",
                       [](MregEntry& e) { e.limits.bbox_max[2] = std::numeric_limits<float>::infinity(); },
                       kEntryInvalidBbox);
    CheckDomainInvalid("sphere_center NaN",
                       [](MregEntry& e) { e.limits.sphere_center[0] = std::numeric_limits<float>::quiet_NaN(); },
                       kEntryInvalidSphereCenter);
    CheckDomainInvalid("sphere_center +Inf",
                       [](MregEntry& e) { e.limits.sphere_center[1] = std::numeric_limits<float>::infinity(); },
                       kEntryInvalidSphereCenter);
    CheckDomainInvalid("sphere_center -Inf",
                       [](MregEntry& e) { e.limits.sphere_center[2] = -std::numeric_limits<float>::infinity(); },
                       kEntryInvalidSphereCenter);
    CheckDomainInvalid("sphere_radius<0", [](MregEntry& e) { e.limits.sphere_radius = -0.1f; },
                       kEntryInvalidSphereRadius);
    CheckDomainInvalid("sphere_radius NaN",
                       [](MregEntry& e) { e.limits.sphere_radius = std::numeric_limits<float>::quiet_NaN(); },
                       kEntryInvalidSphereRadius);
    CheckDomainInvalid("sphere_radius +Inf",
                       [](MregEntry& e) { e.limits.sphere_radius = std::numeric_limits<float>::infinity(); },
                       kEntryInvalidSphereRadius);
    CheckDomainInvalid("classification=4", [](MregEntry& e) { e.classify.classification = 4; },
                       kEntryInvalidClassification);
    CheckDomainInvalid("flags bit18 desconocido", [](MregEntry& e) { e.classify.flags |= (1u << 18); },
                       kEntryInvalidFlags);
    CheckDomainInvalid("flags bit31 desconocido", [](MregEntry& e) { e.classify.flags |= (1u << 31); },
                       kEntryInvalidFlags);

    // Decision efectiva.
    {
        const MregEntry base = MakeBaseEntry(kHashFast, kMgidFast);
        // Fast-path completo ya probado arriba; aqui UNKNOWN / FULL / REJECTED.
        {
            MregEntry e = base;
            e.classify.classification = static_cast<uint32_t>(MregClassification::UNKNOWN);
            CheckDecision("classification UNKNOWN", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "classification_unknown", kReasonClassificationUnknown});
        }
        {
            MregEntry e = base;
            e.classify.classification = static_cast<uint32_t>(MregClassification::FULL_COMPUTE_FALLBACK);
            CheckDecision("classification FULL_COMPUTE_FALLBACK", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "full_compute_fallback", kReasonNone});
        }
        {
            MregEntry e = base;
            e.classify.classification = static_cast<uint32_t>(MregClassification::REJECTED);
            CheckDecision("classification REJECTED", e,
                          {true, MregClassification::REJECTED, false, true, true, "rejected", kReasonRejected});
        }

        // Flags de fallback obligatorio (bits 0..11 y 13).
        for (int bit = 0; bit <= 13; ++bit) {
            if (bit == 12) continue;
            MregEntry e = MakeFastEntryWithFlag(1u << bit);
            char what[64];
            std::snprintf(what, sizeof what, "fallback flag bit %d", bit);
            CheckDecision(what, e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false, "fallback_flags",
                           kReasonFallbackFlags});
        }
        {
            MregEntry e = MakeFastEntryWithFlag(static_cast<uint32_t>(MregFlags::NEEDS_LOWER16));
            CheckDecision("NEEDS_LOWER16 no degrada", e,
                          {true, MregClassification::STATIC_FAST_PATH, true, false, false, "fast_path", kReasonNone});
        }
        {
            MregEntry e = MakeFastEntryWithFlag(static_cast<uint32_t>(MregFlags::PSO_CREATE_FAILED));
            CheckDecision("PSO_CREATE_FAILED degrada", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "pso_create_failed", kReasonPsoCreateFailed});
        }
        {
            MregEntry e = base;
            e.identity.mesh_group_id = 0;
            CheckDecision("mesh_group_id==0", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "mesh_group_id_zero", kReasonMeshGroupIdZero});
        }
        {
            MregEntry e = base;
            e.identity.dxil_ms_hash = 0;
            CheckDecision("dxil_ms_hash==0", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "invalid_hashes", kReasonInvalidHashes});
        }
        {
            MregEntry e = base;
            e.identity.root_sig_hash = 0;
            CheckDecision("root_sig_hash==0", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "invalid_hashes", kReasonInvalidHashes});
        }
        {
            MregEntry e = base;
            e.name_artifact.artifact_crc32 = 0;
            CheckDecision("artifact_crc32==0 con INDEX_ONLY_FASTPATH", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "artifact_missing", kReasonArtifactMissing});
        }
        {
            MregEntry e = base;
            e.classify.flags = static_cast<uint32_t>(MregFlags::ASSET_VERIFIED);
            e.name_artifact.artifact_crc32 = 0;
            CheckDecision("artifact_crc32==0 con classification fast", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "artifact_missing", kReasonArtifactMissing});
        }
        {
            // convert_abi no invalida la entrada: degrada la decision efectiva.
            MregEntry e = base;
            e.classify.convert_abi = 9;
            CheckDecision("convert_abi=9 (mismatch)", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "convert_abi_mismatch", kReasonConvertAbiMismatch});
            RegistryTable t;
            const std::vector<uint8_t> bin = BuildRegistry({Spec(e)});
            Check(t.LoadFromMemory(bin), "convert_abi=9: fichero carga");
            if (t.Loaded()) {
                Check(t.EntryValid(0) && t.EntryInvalidMask(0) == 0,
                      "convert_abi=9: entrada valida (no es dominio invalido)");
                const Resolution r = t.Resolve(e.identity.layout_hash);
                Check(r.found && r.entry != nullptr && !r.useFastPath && r.fallbackRequired &&
                          r.effectiveClassification == MregClassification::FULL_COMPUTE_FALLBACK &&
                          std::strcmp(r.reason, "convert_abi_mismatch") == 0 &&
                          (r.reasonMask & kReasonConvertAbiMismatch) != 0,
                      "convert_abi=9: Resolve degrada a fallback");
            }
        }
        {
            // AS presente con STATIC_FAST_PATH: no emulable en ruta rapida.
            MregEntry e = base;
            e.identity.dxil_as_hash = 0xA5A5A5A5A5A5A5A5ull;
            CheckDecision("dxil_as_hash!=0 (as_present)", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false,
                           "as_present", kReasonAsPresent});
            RegistryTable t;
            const std::vector<uint8_t> bin = BuildRegistry({Spec(e)});
            Check(t.LoadFromMemory(bin), "dxil_as_hash!=0: fichero carga");
            if (t.Loaded()) {
                Check(t.EntryValid(0) && t.EntryInvalidMask(0) == 0,
                      "dxil_as_hash!=0: entrada valida (no es dominio invalido)");
                const Resolution r = t.Resolve(e.identity.layout_hash);
                Check(r.found && r.entry != nullptr && !r.useFastPath && r.fallbackRequired &&
                          r.effectiveClassification == MregClassification::FULL_COMPUTE_FALLBACK &&
                          std::strcmp(r.reason, "as_present") == 0 &&
                          (r.reasonMask & kReasonAsPresent) != 0,
                      "dxil_as_hash!=0: Resolve degrada a fallback");
            }
        }
        {
            MregEntry e = MakeFastEntryWithFlag(static_cast<uint32_t>(MregFlags::SKINNING));
            e.identity.mesh_group_id = 0;
            CheckDecision("multiples motivos", e,
                          {true, MregClassification::FULL_COMPUTE_FALLBACK, false, true, false, "fallback_flags",
                           kReasonFallbackFlags | kReasonMeshGroupIdZero});
        }
        {
            MregEntry e = base;
            e.classify.flags = static_cast<uint32_t>(MregFlags::ASSET_VERIFIED);
            e.name_artifact.artifact_crc32 = 1;
            CheckDecision("fast-path sin INDEX_ONLY pero con artefacto", e,
                          {true, MregClassification::STATIC_FAST_PATH, true, false, false, "fast_path", kReasonNone});
        }
    }

    // Validacion file-level: mutaciones sobre un bin base valido.
    {
        EntrySpec sp = Spec(MakeBaseEntry(kHashFast, kMgidFast));
        const std::vector<uint8_t> base = BuildRegistry({sp});
        {
            RegistryTable t;
            Check(t.LoadFromMemory(base) && t.Loaded(), "base file-level valida");
        }

        // Truncados / tamano / magic / version / campos de cabecera.
        {
            std::vector<uint8_t> b(base.begin(), base.begin() + 55);
            CheckRejected("truncado <56", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrMagic, 0x12345678u);
            RefreshGlobalCrc(b);
            CheckRejected("magic invalido", b);
        }
        {
            std::vector<uint8_t> b = base;
            b[kHdrVersion] = 2;
            b[kHdrVersion + 1] = 0;
            RefreshGlobalCrc(b);
            CheckRejected("version invalida", b);
        }
        {
            std::vector<uint8_t> b = base;
            b[kHdrHeaderSize] = 57;
            RefreshGlobalCrc(b);
            CheckRejected("header_size invalido", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrEntrySize, 183);
            RefreshGlobalCrc(b);
            CheckRejected("entry_size invalido", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrFlags, ReadU32At(b, kHdrFlags) & ~4u);
            RefreshGlobalCrc(b);
            CheckRejected("falta CRC32_VALID", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrFlags, ReadU32At(b, kHdrFlags) | 8u);
            RefreshGlobalCrc(b);
            CheckRejected("flag desconocido bit3", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrFlags, ReadU32At(b, kHdrFlags) & ~1u);
            RefreshGlobalCrc(b);
            CheckRejected("falta INDEX_PRESENT", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrFlags, ReadU32At(b, kHdrFlags) | 2u);  // BLOBS_PRESENT sin blobs
            RefreshGlobalCrc(b);
            CheckRejected("BLOBS_PRESENT sin blobs", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrReserved, 1);
            RefreshGlobalCrc(b);
            CheckRejected("reserved[0] != 0", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrReserved + 4, 1);
            RefreshGlobalCrc(b);
            CheckRejected("reserved[1] != 0", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrEntriesOffset, 64);
            RefreshGlobalCrc(b);
            CheckRejected("entries_offset != 56", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrIndexOffset, ReadU32At(b, kHdrIndexOffset) + 8);
            RefreshGlobalCrc(b);
            CheckRejected("index_offset mismatch", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrIndexCapacity, 4);
            RefreshGlobalCrc(b);
            CheckRejected("index_capacity < 8", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrIndexCapacity, 6);
            RefreshGlobalCrc(b);
            CheckRejected("index_capacity no potencia de 2", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrTotalSize, ReadU32At(b, kHdrTotalSize) - 8);
            RefreshGlobalCrc(b);
            CheckRejected("total_size mismatch", b);
        }
        {
            // total_size == tamano real pero no multiplo de 8.
            std::vector<uint8_t> b(base.begin(), base.end() - 1);
            WriteU32At(b, kHdrTotalSize, static_cast<uint32_t>(b.size()));
            RefreshGlobalCrc(b);
            CheckRejected("total_size no multiplo de 8", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrCrc32, ReadU32At(b, kHdrCrc32) ^ 1u);
            CheckRejected("crc global incorrecto", b);
        }
        {
            std::vector<uint8_t> b = base;
            // Slot de indice fuera de rango.
            const uint32_t indexOff = ReadU32At(b, kHdrIndexOffset);
            WriteU32At(b, indexOff, 5);
            RefreshGlobalCrc(b);
            CheckRejected("slot >= entry_count", b);
        }
        {
            // entry_count enorme: la aritmetica 64-bit no envuelve.
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrEntryCount, 0xFFFFFFFFu);
            RefreshGlobalCrc(b);
            CheckRejected("entry_count overflow 32-bit", b);
        }
        {
            // layout_hash duplicado.
            const std::vector<uint8_t> dup =
                BuildRegistry({Spec(MakeBaseEntry(kHashFast)), Spec(MakeBaseEntry(kHashFast))});
            CheckRejected("layout_hash duplicado", dup);
        }
        {
            // Unicidad tambien sobre entradas invalidas (dominio invalido).
            MregEntry bad = MakeBaseEntry(kHashFast);
            bad.classify.flags |= (1u << 31);
            const std::vector<uint8_t> dupInvalid =
                BuildRegistry({Spec(MakeBaseEntry(kHashFast)), Spec(bad)});
            CheckRejected("layout_hash duplicado con entrada invalida", dupInvalid);
        }
        {
            // Slot que referencia la misma entrada 2 veces => rechazo de fichero.
            std::vector<uint8_t> b = base;
            const uint32_t indexOff = ReadU32At(b, kHdrIndexOffset);
            const uint32_t cap = ReadU32At(b, kHdrIndexCapacity);
            uint32_t emptySlot = kMregIndexEmpty;
            for (uint32_t i = 0; i < cap; ++i) {
                if (ReadU32At(b, indexOff + static_cast<size_t>(i) * 4u) == kMregIndexEmpty) {
                    emptySlot = i;
                    break;
                }
            }
            Check(emptySlot != kMregIndexEmpty, "slot duplicado: encontrar slot vacio");
            if (emptySlot != kMregIndexEmpty) {
                WriteU32At(b, indexOff + static_cast<size_t>(emptySlot) * 4u, 0);
                RefreshGlobalCrc(b);
                CheckRejected("slot duplicado (misma entrada 2 veces)", b);
            }
        }
        {
            // Entrada VALIDA no localizable por sondado lineal => rechazo.
            const uint64_t h = kHashFast;
            std::vector<uint8_t> b = BuildRegistry({Spec(MakeBaseEntry(h))});
            const uint32_t indexOff = ReadU32At(b, kHdrIndexOffset);
            const uint32_t cap = ReadU32At(b, kHdrIndexCapacity);
            const uint32_t start = SlotForLayoutHash(h, cap);
            const uint32_t other = (start + 1u) & (cap - 1u);
            Check(ReadU32At(b, indexOff + static_cast<size_t>(start) * 4u) == 0,
                  "slot mal colocado: entrada en su slot inicial");
            WriteU32At(b, indexOff + static_cast<size_t>(start) * 4u, kMregIndexEmpty);
            WriteU32At(b, indexOff + static_cast<size_t>(other) * 4u, 0);
            RefreshGlobalCrc(b);
            CheckRejected("entrada valida no localizable en tabla hash", b);
        }
        {
            // Entrada INVALIDA no localizable: se tolera (como Python).
            MregEntry e = MakeBaseEntry(kHashFast);
            e.limits.sphere_center[0] = std::numeric_limits<float>::quiet_NaN();
            std::vector<uint8_t> b = BuildRegistry({Spec(e)});
            const uint32_t indexOff = ReadU32At(b, kHdrIndexOffset);
            const uint32_t cap = ReadU32At(b, kHdrIndexCapacity);
            const uint32_t start = SlotForLayoutHash(kHashFast, cap);
            WriteU32At(b, indexOff + static_cast<size_t>(start) * 4u, kMregIndexEmpty);
            RefreshGlobalCrc(b);
            RegistryTable t;
            Check(t.LoadFromMemory(b), "entrada invalida no localizable se tolera");
            if (t.Loaded()) {
                Check(t.EntryCount() == 1 && !t.EntryValid(0) &&
                          (t.EntryInvalidMask(0) & kEntryInvalidSphereCenter) != 0,
                      "entrada invalida no localizable: estado/mask");
                Check(t.FindByLayoutHash(kHashFast) == nullptr,
                      "entrada invalida no localizable: Find null");
                const Resolution r = t.Resolve(kHashFast);
                Check(!r.found && r.entry == nullptr && !r.useFastPath && r.fallbackRequired,
                      "entrada invalida no localizable: Resolve fallback");
            }
        }
        {
            // entry_count >0 con capacity insuficiente para 2*count (3 entradas -> cap 8 es >=6 ok;
            // con 5 entradas capacity debe ser >=10 => 16; forzamos 8).
            std::vector<EntrySpec> specs;
            for (int i = 0; i < 5; ++i) specs.push_back(Spec(MakeBaseEntry(kHashFast + static_cast<uint64_t>(i) + 1)));
            std::vector<uint8_t> b = BuildRegistry(specs);
            WriteU32At(b, kHdrIndexCapacity, 8);
            RefreshGlobalCrc(b);
            CheckRejected("index_capacity < max(8,2*entry_count)", b);
        }
    }

    // Blobs/nombres/padding file-level.
    {
        EntrySpec sp = Spec(MakeBaseEntry(kHashFast, kMgidFast));
        sp.hasName = true;
        sp.name = "abc";  // 3 bytes => padding final de 5 bytes
        const std::vector<uint8_t> base = BuildRegistry({sp});
        {
            RegistryTable t;
            Check(t.LoadFromMemory(base) && t.Loaded() && t.NameOf(*t.EntryAt(0)) == "abc",
                  "bin con blobs valido");
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrFlags, ReadU32At(b, kHdrFlags) & ~2u);
            RefreshGlobalCrc(b);
            CheckRejected("BLOBS_PRESENT off con blobs", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrBlobsSize, 0);
            RefreshGlobalCrc(b);
            CheckRejected("BLOBS_PRESENT con blobs_size==0", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrBlobsOffset, ReadU32At(b, kHdrBlobsOffset) + 8);
            RefreshGlobalCrc(b);
            CheckRejected("blobs_offset != index_end", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrBlobsOffset, ReadU32At(b, kHdrBlobsOffset) + 4);
            RefreshGlobalCrc(b);
            CheckRejected("blobs_offset no alineado a 8", b);
        }
        {
            std::vector<uint8_t> b = base;
            WriteU32At(b, kHdrBlobsSize, ReadU32At(b, kHdrTotalSize));
            RefreshGlobalCrc(b);
            CheckRejected("blobs fuera de total_size", b);
        }
        {
            std::vector<uint8_t> b = base;
            b.back() = 1;
            RefreshGlobalCrc(b);
            CheckRejected("padding final no cero", b);
        }
        {
            std::vector<uint8_t> b = base;
            const uint32_t entriesOff = ReadU32At(b, kHdrEntriesOffset);
            const size_t entry0 = entriesOff;
            WriteU32At(b, entry0 + kEntryNameLengthOff, 4);
            RefreshGlobalCrc(b);
            CheckRejected("name_offset+name_length > blobs_size", b);
        }
        {
            // Suma offset+length en 64 bits (sin wrap uint32).
            std::vector<uint8_t> b = base;
            const uint32_t entriesOff = ReadU32At(b, kHdrEntriesOffset);
            const size_t entry0 = entriesOff;
            WriteU32At(b, entry0 + kEntryNameOffsetOff, 0xFFFFFFFEu);
            WriteU32At(b, entry0 + kEntryNameLengthOff, 4u);
            RefreshGlobalCrc(b);
            CheckRejected("name_offset+name_length wrap uint32", b);
        }
        {
            // Sin BLOBS_PRESENT: blobs_offset/size deben ser 0.
            const std::vector<uint8_t> noBlobs = BuildRegistry({Spec(MakeBaseEntry(kHashFast))});
            std::vector<uint8_t> b = noBlobs;
            WriteU32At(b, kHdrBlobsOffset, 8);
            RefreshGlobalCrc(b);
            CheckRejected("blobs_offset!=0 sin BLOBS_PRESENT", b);
            b = noBlobs;
            WriteU32At(b, kHdrBlobsSize, 8);
            RefreshGlobalCrc(b);
            CheckRejected("blobs_size!=0 sin BLOBS_PRESENT", b);
            // name_offset != NO_NAME exige BLOBS_PRESENT (rechazo de fichero).
            b = noBlobs;
            WriteU32At(b, ReadU32At(b, kHdrEntriesOffset) + kEntryNameOffsetOff, 0u);
            RefreshGlobalCrc(b);
            CheckRejected("name_offset != NO_NAME sin BLOBS_PRESENT", b);
        }
    }

    // Dump de NaN/Inf como strings JSON validos.
    {
        MregEntry e = MakeBaseEntry(kHashFast, kMgidFast);
        e.limits.sphere_center[0] = std::numeric_limits<float>::quiet_NaN();
        e.limits.sphere_center[1] = std::numeric_limits<float>::infinity();
        e.limits.sphere_center[2] = -std::numeric_limits<float>::infinity();
        const std::vector<uint8_t> bin = BuildRegistry({Spec(e)});
        RegistryTable t;
        Check(t.LoadFromMemory(bin), "bin NaN/Inf en sphere_center carga");
        Check(!t.EntryValid(0) && (t.EntryInvalidMask(0) & kEntryInvalidSphereCenter) != 0,
              "sphere_center NaN/Inf invalida la entrada");
        Check(t.FindByLayoutHash(kHashFast) == nullptr, "sphere_center NaN/Inf: sin ruta rapida");
        const Resolution r = t.Resolve(kHashFast);
        Check(!r.found && !r.useFastPath && r.fallbackRequired, "sphere_center NaN/Inf: fallback");
        const std::string json = BuildDumpJson(t);
        Check(json.find("\"sphere_center\":[\"NaN\",\"Infinity\",\"-Infinity\"]") != std::string::npos,
              "dump: NaN/Inf como strings");
    }

    // Resolucion de ruta y carga global fail-safe.
    {
        const wchar_t* kEnv = L"MESH_HYBRID_REGISTRY";
        const bool hadEnv = GetEnvironmentVariableW(kEnv, nullptr, 0) > 0;
        const std::wstring oldEnv = GetEnvString(kEnv);
        SetEnvironmentVariableW(kEnv, nullptr);

        Check(ResolveRegistryPath(L"C:\\logs", L"C:\\proxy") == L"C:\\logs\\mesh_registry.bin",
              "ResolveRegistryPath usa logDir");
        Check(ResolveRegistryPath(L"", L"C:\\proxy") == L"C:\\proxy\\mesh_registry.bin",
              "ResolveRegistryPath usa proxyDir");
        Check(ResolveRegistryPath(L"", L"").empty(), "ResolveRegistryPath sin rutas == vacio");
        SetEnvironmentVariableW(kEnv, L"C:\\custom\\reg.bin");
        Check(ResolveRegistryPath(L"C:\\logs", L"C:\\proxy") == L"C:\\custom\\reg.bin",
              "ResolveRegistryPath prioriza MESH_HYBRID_REGISTRY");
        SetEnvironmentVariableW(kEnv, nullptr);

        wchar_t tmp[MAX_PATH] = {};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        std::wstring dir;
        if (tn > 0 && tn < MAX_PATH) {
            dir = std::wstring(tmp) + L"mesh_hybrid_registry_test_" + std::to_wstring(GetCurrentProcessId());
            CreateDirectoryW(dir.c_str(), nullptr);
            const std::wstring file = dir + L"\\mesh_registry.bin";
            const std::vector<uint8_t> bin = BuildRegistry({Spec(MakeBaseEntry(kHashFast, kMgidFast))});
            FILE* f = _wfsopen(file.c_str(), L"wb", _SH_DENYNO);
            bool wrote = false;
            if (f) {
                wrote = std::fwrite(bin.data(), 1, bin.size(), f) == bin.size();
                std::fclose(f);
            }
            Check(wrote, "escribir mesh_registry.bin temporal");
            const RegistryTable* reg = LoadRegistryAtStartup(dir, L"");
            Check(reg != nullptr && reg->Loaded() && reg->EntryCount() == 1,
                  "LoadRegistryAtStartup carga <logDir>\\mesh_registry.bin");
            Check(GlobalRegistry() == reg, "GlobalRegistry devuelve la tabla cargada");
            Check(GlobalRegistryPath() == file, "GlobalRegistryPath coincide");
            Check(GlobalRegistryError().empty(), "GlobalRegistryError vacio en exito");
            DeleteFileW(file.c_str());
            RemoveDirectoryW(dir.c_str());
        }

        if (hadEnv) {
            SetEnvironmentVariableW(kEnv, oldEnv.c_str());
        } else {
            SetEnvironmentVariableW(kEnv, nullptr);
        }
    }

    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_registry_loader\n", g_failures);
        return 1;
    }
    return 0;
}

}  // namespace

int test_proxy_utils_main();
int test_hito3_logic_main();
int test_hito6_signature_main();
int test_hito7_as_main();
int test_hito8_meta_index_main();
int test_hito8_barrier_fusion_main();
int test_hito8b_tiers_main();
int test_hito9_proxy_core_main();
int test_hito9_dxil_main();
int test_hito9_topo_cache_main();
int test_hito10_v0102_main();
int test_hotfix_v0103_hooks_main();
int test_hotfix_v0103_gpu_hooks_main();
int test_v0104_vtable_main();
int test_v0104_swapchain_gpu_main();
int test_v0105_contract_main();
int test_v0106_roots_main();
int test_v0106_gpu_block3_auto_main();
int test_v0106_gpu_block3_topo_off_main();
int test_v0105_gpu_execute_indirect_main();
int test_v0105_gpu_topo_debug_layer_main();
int test_warmer_debug_smoke_main();
int test_warmer_logic_main();
int test_log_sync_main();

int main(int argc, char** argv) {
    ConfigureAgilitySdkExportsAtStartup();
    if (argc >= 2) {
        if (std::strcmp(argv[1], "--gpu-hooks") == 0) return test_hotfix_v0103_gpu_hooks_main();
        if (std::strcmp(argv[1], "--gpu-swapchain") == 0) return test_v0104_swapchain_gpu_main();
        if (std::strcmp(argv[1], "--gpu-execute-indirect") == 0) return test_v0105_gpu_execute_indirect_main();
        if (std::strcmp(argv[1], "--gpu-topo-debug-layer") == 0) return test_v0105_gpu_topo_debug_layer_main();
        if (std::strcmp(argv[1], "--gpu-block3-root-sig-auto") == 0) return test_v0106_gpu_block3_auto_main();
        if (std::strcmp(argv[1], "--gpu-block3-root-sig-topo-off") == 0) return test_v0106_gpu_block3_topo_off_main();
        if (std::strcmp(argv[1], "--warmer-debug-smoke") == 0) return test_warmer_debug_smoke_main();
        if (std::strcmp(argv[1], "--dump-registry") == 0 && argc == 3) {
            const std::wstring path = WidenArg(argv[2]);
            return DumpRegistry(path.c_str());
        }
        std::fprintf(stderr, "uso: mesh_registry_tests [--gpu-hooks | --gpu-swapchain | --gpu-execute-indirect | "
                             "--gpu-topo-debug-layer | --gpu-block3-root-sig-auto | "
                             "--gpu-block3-root-sig-topo-off | --warmer-debug-smoke | --dump-registry <path>]\n");
        return 2;
    }
    int rc = test_proxy_utils_main();
    if (rc != 0) return rc;
    rc = test_hito3_logic_main();
    if (rc != 0) return rc;
    rc = test_hito6_signature_main();
    if (rc != 0) return rc;
    rc = test_hito7_as_main();
    if (rc != 0) return rc;
    rc = test_hito8_meta_index_main();
    if (rc != 0) return rc;
    rc = test_hito8_barrier_fusion_main();
    if (rc != 0) return rc;
    rc = test_hito8b_tiers_main();
    if (rc != 0) return rc;
    rc = test_hito9_proxy_core_main();
    if (rc != 0) return rc;
    rc = test_hito9_dxil_main();
    if (rc != 0) return rc;
    rc = test_hito9_topo_cache_main();
    if (rc != 0) return rc;
    rc = test_hito10_v0102_main();
    if (rc != 0) return rc;
    rc = test_hotfix_v0103_hooks_main();
    if (rc != 0) return rc;
    rc = test_v0104_vtable_main();
    if (rc != 0) return rc;
    rc = test_v0105_contract_main();
    if (rc != 0) return rc;
    rc = test_v0106_roots_main();
    if (rc != 0) return rc;
    rc = test_warmer_logic_main();
    if (rc != 0) return rc;
    rc = test_log_sync_main();
    if (rc != 0) return rc;
    rc = RunRegistryLoaderTests();
    if (rc != 0) return rc;
    std::printf("test_registry_loader: OK\n");
    return 0;
}
