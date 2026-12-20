// src/dxil/dxil_converter.cpp — implementación de mesh_dxil (Hito 3).
#include "dxil_converter.h"
#include "null_vs_blob.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>

#include "dxc_com.h"
#include "llvm_ir.h"
#include "registry_min.h"

namespace mh::dxil {
namespace {

constexpr uint32_t kLayoutMagic = 0x594C484Du;  // "MHLY" LE

// ---------------------------------------------------------------------------
// SHA-256 (copia propia; mesh_dxil no enlaza src/proxy)
// ---------------------------------------------------------------------------
constexpr uint32_t kShaK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t Rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void ShaCompress(uint32_t st[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)blk[i * 4] << 24 | (uint32_t)blk[i * 4 + 1] << 16 | (uint32_t)blk[i * 4 + 2] << 8 |
               (uint32_t)blk[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + kShaK[i] + w[i];
        uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    st[0] += a, st[1] += b, st[2] += c, st[3] += d, st[4] += e, st[5] += f, st[6] += g, st[7] += h;
}

std::array<uint8_t, 32> Sha256Digest(const void* data, size_t len) noexcept {
    std::array<uint8_t, 32> out{};
    if (!data && len) return out;
    uint32_t st[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (len - off >= 64) {
        ShaCompress(st, p + off);
        off += 64;
    }
    uint8_t tail[128];
    size_t rem = len - off;
    if (rem) std::memcpy(tail, p + off, rem);
    tail[rem] = 0x80;
    size_t total = (rem + 1 <= 56) ? 64 : 128;
    std::memset(tail + rem + 1, 0, total - rem - 1);
    uint64_t bits = static_cast<uint64_t>(len) * 8u;
    for (int i = 0; i < 8; ++i) tail[total - 1 - i] = static_cast<uint8_t>(bits >> (8 * i));
    ShaCompress(st, tail);
    if (total == 128) ShaCompress(st, tail + 64);
    for (int i = 0; i < 8; ++i) {
        out[static_cast<size_t>(i * 4)] = static_cast<uint8_t>(st[i] >> 24);
        out[static_cast<size_t>(i * 4 + 1)] = static_cast<uint8_t>(st[i] >> 16);
        out[static_cast<size_t>(i * 4 + 2)] = static_cast<uint8_t>(st[i] >> 8);
        out[static_cast<size_t>(i * 4 + 3)] = static_cast<uint8_t>(st[i]);
    }
    return out;
}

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

uint32_t CrcUpdate(uint32_t state, const void* data, size_t len) noexcept {
    if (!data || !len) return state;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) state = kCrcTable[(state ^ p[i]) & 0xFFu] ^ (state >> 8);
    return state;
}

// ---------------------------------------------------------------------------
// little-endian packing
// ---------------------------------------------------------------------------
void PushLE16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
}
void PushLE32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xFFu));
}
void PushLE64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xFFu));
}

// ---------------------------------------------------------------------------
// strings / paths
// ---------------------------------------------------------------------------
std::string FormatHex16(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}
std::string FormatHex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08x", static_cast<unsigned int>(v));
    return buf;
}
std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') return dir + name;
    return dir + L"\\" + name;
}
bool EnvFlag(const wchar_t* name) {
    wchar_t buf[64];
    DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return false;
    std::wstring v(buf, n);
    return !v.empty() && v != L"0";
}
void EnsureDir(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);
}
void RemoveAllQuiet(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dir), ec);
}
// MESH_HYBRID_STRICT_NAN=1 (o cualquier valor definido, no vacio y distinto
// de "0", misma semantica que EnvFlag/MESH_HYBRID_DUMP) fuerza SIEMPRE el
// saneamiento NaN/Inf, ignorando trust_asset_finite.
bool StrictNanEnv() { return EnvFlag(L"MESH_HYBRID_STRICT_NAN"); }
// Solo la variante FAST puede omitir el clamping NaN/Inf, y unicamente si el
// caller verifico el asset finito offline y no se fuerza FALLBACK ni strict.
bool AllowNanFreeFast(const ConvertRequest& req) {
    return req.trust_asset_finite && req.allow_fast && !req.force_fallback && !StrictNanEnv();
}

bool ReadFileAll(const std::wstring& path, std::vector<uint8_t>* out, std::string* err) {
    if (out) out->clear();
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
        if (!in) {
            if (err) *err = "cannot open file";
            return false;
        }
        std::streamoff sz = in.tellg();
        if (sz < 0) {
            if (err) *err = "cannot stat file";
            return false;
        }
        if (static_cast<uint64_t>(sz) > (256ull << 20)) {
            if (err) *err = "file too large";
            return false;
        }
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        in.seekg(0, std::ios::beg);
        if (sz > 0 && !in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) {
            if (err) *err = "cannot read file";
            return false;
        }
        if (out) *out = std::move(buf);
        return true;
    } catch (...) {
        if (err) *err = "exception reading file";
        return false;
    }
}
bool WriteFileAll(const std::wstring& path, const void* data, size_t len) {
    try {
        std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (len > 0) out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
        return out.good();
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// JSON escape / failure log
// ---------------------------------------------------------------------------
std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

struct FailureInfo {
    int32_t hr = kHrFail;
    std::string reason;
    uint32_t flags = 0;
    uint64_t layout_hash = 0;
    uint64_t mesh_group_id = 0;
    uint64_t ms_hash = 0;
    uint64_t ps_hash = 0;
    uint64_t as_hash = 0;
    uint64_t root_sig_hash = 0;
};

void WriteFailureJson(const ConvertRequest& req, const FailureInfo& fi) {
    try {
        std::wstring dir = req.failed_dir;
        if (dir.empty() && !req.log_dir.empty()) dir = JoinPath(req.log_dir, L"failed");
        if (dir.empty()) return;
        EnsureDir(dir);
        std::string msHash16 = (fi.ms_hash == 0 && req.ms_bytecode.empty())
                                   ? std::string("0000000000000000")
                                   : FormatHex16(fi.ms_hash);
        std::wstring mgid = fi.mesh_group_id != 0 ? std::to_wstring(fi.mesh_group_id) : std::wstring(L"unknown");
        std::wstring base = JoinPath(dir, mgid + L"_" + Widen(msHash16));
        std::string hrStr = FormatHex32(static_cast<uint32_t>(fi.hr));
        std::string json;
        json += "{\"type\":\"dxil_conversion_failed\"";
        json += ",\"hresult\":\"0x" + hrStr + "\"";
        json += ",\"hr\":\"0x" + hrStr + "\"";
        json += ",\"reason\":\"" + JsonEscape(fi.reason) + "\"";
        json += ",\"source\":\"dxil_converter\"";
        json += ",\"layout_hash\":\"0x" + FormatHex16(fi.layout_hash) + "\"";
        json += ",\"root_sig_hash\":\"0x" + FormatHex16(fi.root_sig_hash) + "\"";
        json += ",\"flags\":" + std::to_string(fi.flags);
        json += ",\"mesh_group_id\":" + std::to_string(fi.mesh_group_id);
        json += ",\"ms_hash\":\"0x" + FormatHex16(fi.ms_hash) + "\"";
        json += ",\"ps_hash\":\"0x" + FormatHex16(fi.ps_hash) + "\"";
        json += ",\"as_hash\":\"0x" + FormatHex16(fi.as_hash) + "\"";
        json += "}\n";
        (void)WriteFileAll(base + L".json", json.data(), json.size());
        if (EnvFlag(L"MESH_HYBRID_DUMP")) {
            if (!req.ms_bytecode.empty())
                (void)WriteFileAll(base + L".ms.dxil", req.ms_bytecode.data(), req.ms_bytecode.size());
            if (!req.ps_bytecode.empty())
                (void)WriteFileAll(base + L".ps.dxil", req.ps_bytecode.data(), req.ps_bytecode.size());
            if (!req.as_bytecode.empty())
                (void)WriteFileAll(base + L".as.dxil", req.as_bytecode.data(), req.as_bytecode.size());
        }
    } catch (...) {
    }
}

uint64_t EffectiveHash(uint64_t supplied, const std::vector<uint8_t>& bytes) {
    if (supplied != 0) return supplied;
    if (bytes.empty()) return 0;
    return Sha256Hash64(bytes.data(), bytes.size());
}

// ---------------------------------------------------------------------------
// Concurrencia: un mutex por layout_hash + temporal unico por llamada (M3)
// ---------------------------------------------------------------------------
std::shared_ptr<std::recursive_mutex> GetLayoutMutex(uint64_t key) {
    static std::mutex mu;
    static std::unordered_map<uint64_t, std::weak_ptr<std::recursive_mutex>> map;
    std::lock_guard<std::mutex> g(mu);
    auto it = map.find(key);
    if (it != map.end()) {
        if (auto sp = it->second.lock()) return sp;
    }
    auto sp = std::make_shared<std::recursive_mutex>();
    map[key] = sp;
    if (map.size() > 4096u) {
        for (auto jt = map.begin(); jt != map.end();) {
            if (jt->second.expired())
                jt = map.erase(jt);
            else
                ++jt;
        }
    }
    return sp;
}

struct LayoutLock {
    std::shared_ptr<std::recursive_mutex> m;
    std::unique_lock<std::recursive_mutex> lk;
    explicit LayoutLock(uint64_t key) : m(GetLayoutMutex(key)), lk(*m) {}
    LayoutLock(const LayoutLock&) = delete;
    LayoutLock& operator=(const LayoutLock&) = delete;
    LayoutLock(LayoutLock&&) noexcept = default;
    LayoutLock& operator=(LayoutLock&&) noexcept = default;
};

std::wstring UniqueTempTag() {
    static std::atomic<uint64_t> seq{0};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    char buf[96];
    std::snprintf(buf, sizeof buf, "%lu_%lu_%llu", static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(GetCurrentThreadId()), static_cast<unsigned long long>(n));
    return Widen(buf);
}

// C5/B2: un bundle cacheado solo es reutilizable si sus hashes coinciden con la
// request (los campos no cero) y, cuando la request permite FAST, contiene la
// variante FAST (AVAILABLE|INDEX_ONLY). Un bundle fallback-only no envenena la
// cache de una peticion con allow_fast=true.
bool CacheMetaMatchesRequest(const MetaFile& meta, const ConvertRequest& req, uint64_t eff_ms,
                             uint64_t eff_ps, uint64_t eff_as) {
    const uint64_t wantMs = req.dxil_ms_hash != 0 ? req.dxil_ms_hash : eff_ms;
    const uint64_t wantPs = req.dxil_ps_hash != 0 ? req.dxil_ps_hash : eff_ps;
    if (wantMs != 0 && meta.dxil_ms_hash != wantMs) return false;
    if (wantPs != 0 && meta.dxil_ps_hash != wantPs) return false;
    if (req.root_sig_hash != 0 && meta.root_sig_hash != req.root_sig_hash) return false;
    if (meta.dxil_as_hash != eff_as) return false;
    const bool wantsFast = req.allow_fast && !req.force_fallback && eff_as == 0 &&
                           IsTriangleOutputTopology(req.output_topology);
    const bool wantNanFree = AllowNanFreeFast(req);
    const bool cachedNanFree = (meta.fast.flags & kVariantFlagNanFreeFast) != 0u;
    const bool cachedNanSanitized = (meta.fast.flags & kVariantFlagNanSanitized) != 0u;
    const bool fallbackNanFree = (meta.fallback.flags & kVariantFlagNanFreeFast) != 0u;
    const bool fallbackNanSanitized = (meta.fallback.flags & kVariantFlagNanSanitized) != 0u;
    // Hito 6 Obj 2 (auditoria B4): un FALLBACK cacheado debe estar siempre
    // saneado (NAN_SANITIZED y nunca NAN_FREE_FAST). Si no cumple, se fuerza
    // la reconversion en lugar de reutilizarlo.
    if (fallbackNanFree || !fallbackNanSanitized) return false;
    if (!req.packed_attr && (meta.fallback.flags & kVariantFlagPackedAttr) != 0u) return false;
    if (eff_as != 0 && meta.reserved[0] == 0u) return false;
    if (wantsFast) {
        constexpr uint32_t need = kVariantFlagAvailable | kVariantFlagIndexOnly;
        if ((meta.fast.flags & need) != need) return false;
        // Hito 5A Fase 2: el bundle cacheado solo es reutilizable si su
        // politica NaN coincide con la peticion actual. Un bundle sanitizado
        // no sirve para FAST verificado (se reconvierte a NanFreeFast) y un
        // bundle NanFreeFast nunca se reutiliza sin asset verificado o con
        // MESH_HYBRID_STRICT_NAN=1 (se reconvierte y reemplaza por sanitizado).
        // Hito 6 Obj 2: ademas un bundle sanitizado sin NAN_SANITIZED se
        // rechaza para no reutilizar variantes sin garantia de saneamiento.
        if (wantNanFree) {
            if (!cachedNanFree || cachedNanSanitized) return false;
        } else {
            if (cachedNanFree || !cachedNanSanitized) return false;
        }
    } else if (cachedNanFree) {
        // Sin FAST permitido (force_fallback / allow_fast=false) tampoco se
        // acepta un bundle cacheado con la variante NanFreeFast: se fuerza la
        // reconversion y el reemplazo atomico por un bundle saneado.
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Serialización / bundle
// ---------------------------------------------------------------------------
std::array<uint8_t, sizeof(MetaFile)> PackMeta(const MetaFile& meta, bool zeroCrc) {
    std::array<uint8_t, sizeof(MetaFile)> bytes{};
    std::memcpy(bytes.data(), &meta, sizeof(MetaFile));
    if (zeroCrc) std::memset(bytes.data() + offsetof(MetaFile, bundle_crc32), 0, 4);
    return bytes;
}

uint32_t ComputeBundleCrc(const MetaFile& meta, const std::vector<uint8_t>& fastCs,
                          const std::vector<uint8_t>& fastVs, const std::vector<uint8_t>& fbCs,
                          const std::vector<uint8_t>& fbVs,
                          const std::vector<uint8_t>* asCs = nullptr,
                          const std::vector<uint8_t>* tier0Vs = nullptr) {
    auto metaBytes = PackMeta(meta, true);
    uint32_t st = 0xFFFFFFFFu;
    st = CrcUpdate(st, metaBytes.data(), metaBytes.size());
    if (!fastCs.empty()) st = CrcUpdate(st, fastCs.data(), fastCs.size());
    if (!fastVs.empty()) st = CrcUpdate(st, fastVs.data(), fastVs.size());
    if (!fbCs.empty()) st = CrcUpdate(st, fbCs.data(), fbCs.size());
    if (!fbVs.empty()) st = CrcUpdate(st, fbVs.data(), fbVs.size());
    if (asCs && !asCs->empty()) st = CrcUpdate(st, asCs->data(), asCs->size());
    if (tier0Vs && !tier0Vs->empty()) st = CrcUpdate(st, tier0Vs->data(), tier0Vs->size());
    return st ^ 0xFFFFFFFFu;
}

bool ValidateVariantBasic(const VariantMeta& v, bool isFast, std::string* err) {
    if (v.reserved[0] != 0u || v.reserved[1] != 0u) {
        if (err) *err = "variant reserved field non-zero";
        return false;
    }
    // Hito 5B (ABI 11): bits 0..8 definidos (NAN_FREE_FAST, INDEX_R16 y
    // COMPACTED); 9..31 reservados y rechazados.
    if ((v.flags & ~kKnownVariantFlagsMask) != 0u) {
        if (err) *err = "variant flags have unknown bits";
        return false;
    }
    const bool nanFree = (v.flags & kVariantFlagNanFreeFast) != 0u;
    const bool nanSanitized = (v.flags & kVariantFlagNanSanitized) != 0u;
    const bool indexR16 = (v.flags & kVariantFlagIndexR16) != 0u;
    const bool compactedFlag = (v.flags & kVariantFlagCompacted) != 0u;
    const bool packedAttrFlag = (v.flags & kVariantFlagPackedAttr) != 0u;
    const bool avail = (v.flags & kVariantFlagAvailable) != 0u;
    const bool indexOnly = (v.flags & kVariantFlagIndexOnly) != 0u;
    if (packedAttrFlag && isFast) {
        if (err) *err = "PACKED_ATTR flag invalid on fast variant";
        return false;
    }
    if (nanFree) {
        if (!isFast) {
            if (err) *err = "NAN_FREE_FAST flag invalid on fallback variant";
            return false;
        }
        if (nanSanitized) {
            if (err) *err = "NAN_FREE_FAST conflicts with NAN_SANITIZED";
            return false;
        }
        constexpr uint32_t needFast = kVariantFlagAvailable | kVariantFlagIndexOnly;
        if ((v.flags & needFast) != needFast) {
            if (err) *err = "NAN_FREE_FAST requires AVAILABLE|INDEX_ONLY";
            return false;
        }
    }
    if (indexR16) {
        if (!isFast) {
            if (err) *err = "INDEX_R16 flag invalid on fallback variant";
            return false;
        }
        constexpr uint32_t needFast = kVariantFlagAvailable | kVariantFlagIndexOnly;
        if ((v.flags & needFast) != needFast) {
            if (err) *err = "INDEX_R16 requires AVAILABLE|INDEX_ONLY";
            return false;
        }
        // Hito 7 Fase 1: INDEX_R16 es valido en FAST tanto con COMPACTED
        // (FAST_R16_COMPACTED, ExecuteIndirect) como sin COMPACTED
        // (FAST_R16_DIRECT, DrawIndexedInstanced directo sin wave ops/atomicos).
    }
    if (compactedFlag) {
        if (!isFast) {
            if (err) *err = "COMPACTED flag invalid on fallback variant";
            return false;
        }
        constexpr uint32_t needFast = kVariantFlagAvailable | kVariantFlagIndexOnly;
        if ((v.flags & needFast) != needFast) {
            if (err) *err = "COMPACTED requires AVAILABLE|INDEX_ONLY";
            return false;
        }
    }
    if (isFast) {
        if (avail != indexOnly) {
            if (err) *err = "fast variant AVAILABLE/INDEX_ONLY incoherent";
            return false;
        }
        if (!avail) {
            if (v.cs_size != 0u || v.vs_size != 0u) {
                if (err) *err = "unavailable fast variant has artifact sizes";
                return false;
            }
            // Tolerancia: variante no disponible puede venir con index_size
            // 0 (default VariantMeta{}), 2 o 4.
            if (v.index_size != 0u && v.index_size != 2u && v.index_size != 4u) {
                if (err) *err = "variant index_size must be 0, 2 or 4";
                return false;
            }
            return true;
        }
        if (v.vertex_bytes != 0u || v.cs_size == 0u || v.vs_size == 0u) {
            if (err) *err = "fast variant missing artifacts or vertex_bytes != 0";
            return false;
        }
        if (v.index_size != 2u && v.index_size != 4u) {
            if (err) *err = "variant index_size must be 2 or 4";
            return false;
        }
        // ABI 11 / Hito 7: index_size == 2 si y solo si INDEX_R16 (R16 solo
        // FAST, compacted o direct; sin INDEX_R16 siempre index_size == 4).
        if (indexR16) {
            if (v.index_size != 2u) {
                if (err) *err = "INDEX_R16 requires index_size == 2";
                return false;
            }
        } else if (v.index_size != 4u) {
            if (err) *err = "fast non-R16 variant requires index_size == 4";
            return false;
        }
    } else {
        if (!avail) {
            if (err) *err = "fallback variant not AVAILABLE";
            return false;
        }
        if (v.cs_size == 0u || v.vs_size == 0u) {
            if (err) *err = "fallback variant missing artifacts";
            return false;
        }
        if (v.vertex_bytes == 0u) {
            if (err) *err = "fallback variant vertex_bytes == 0";
            return false;
        }
        if (v.index_size != 4u) {
            if (err) *err = "fallback variant index_size must be 4";
            return false;
        }
        // Hito 6 Obj 2 (auditoria B4): FALLBACK siempre se sanea; exige
        // NAN_SANITIZED (NAN_FREE_FAST ya se rechaza arriba en no-FAST).
        if (!nanSanitized) {
            if (err) *err = "fallback variant missing NAN_SANITIZED";
            return false;
        }
    }
    // B9: limites y layout de scratch coherentes con el contrato y sin overflow.
    if (v.draw_args_offset != kDrawArgsOffset || v.trash_offset != kTrashOffset) {
        if (err) *err = "variant scratch offsets mismatch";
        return false;
    }
    if (v.max_verts < 1u || v.max_verts > 256u) {
        if (err) *err = "variant max_verts out of range";
        return false;
    }
    if (v.max_prims < 1u || v.max_prims > 256u) {
        if (err) *err = "variant max_prims out of range";
        return false;
    }
    if (v.numthreads_x == 0u || v.numthreads_y == 0u || v.numthreads_z == 0u) {
        if (err) *err = "variant numthreads must be > 0";
        return false;
    }
    const uint64_t cap = static_cast<uint64_t>(kScratchCap);
    const uint64_t maxVerts = v.max_verts;
    const uint64_t maxPrims = v.max_prims;
    const uint64_t vertexBytes = v.vertex_bytes;
    const bool fastCompacted = isFast && (compactedFlag || indexR16);
    uint64_t idxBytes = 0;
    uint64_t expGroups = 0;
    uint64_t expRegion = 0;
    if (fastCompacted) {
        // ABI 11: bloque fijo de 3*index_size B por primitiva; cap de grupos
        // por la region de argumentos indirectos (kMaxFastGroups) y, en R16,
        // cota adicional por rango uint16 del indice global g*max_verts+v
        // (no por BaseVertexLocation: SV_VertexID no lo incorpora).
        if (vertexBytes != 0ull) {
            if (err) *err = "compacted variant requires vertex_bytes == 0";
            return false;
        }
        const uint64_t idxProduct = static_cast<uint64_t>(v.max_groups) * maxVerts;
        if (idxProduct > 0x7FFFFFFFull) {
            if (err) *err = "compacted max_groups*max_verts overflows i32 index";
            return false;
        }
        if (v.index_size == 2u) {
            if (maxVerts == 0ull || maxVerts > 65536ull) {
                if (err) *err = "compacted R16 max_verts out of uint16 range";
                return false;
            }
            if (idxProduct > 65536ull) {
                if (err) *err = "compacted R16 max_groups*max_verts exceeds uint16 index range";
                return false;
            }
        }
        idxBytes = maxPrims * 3ull * static_cast<uint64_t>(v.index_size);  // <= 3072
        uint64_t groupLimit = static_cast<uint64_t>(kMaxFastGroups);
        if (v.index_size == 2u) {
            const uint64_t lim16 = 65536ull / maxVerts;
            if (lim16 < groupLimit) groupLimit = lim16;
        }
        expGroups = cap / idxBytes;
        if (expGroups > groupLimit) expGroups = groupLimit;
        if (expGroups == 0ull) {
            if (err) *err = "variant max_groups zero";
            return false;
        }
        expRegion = (expGroups * idxBytes + 255ull) & ~255ull;
        while (expGroups > 0ull && expRegion > cap) {
            --expGroups;
            expRegion = (expGroups * idxBytes + 255ull) & ~255ull;
        }
        if (expGroups == 0ull) {
            if (err) *err = "variant max_groups zero after layout adjust";
            return false;
        }
    } else {
        // ABI 10 (no compacted: FAST legacy R32 y FALLBACK): triangulo (12 B/prim)
        // o linea (8 B/prim, Hito 7 Fase 3 solo FALLBACK).
        auto checkNonCompacted = [&](uint64_t bytesPerPrim) -> bool {
            const uint64_t ib = maxPrims * bytesPerPrim;
            if (vertexBytes > cap || (vertexBytes != 0ull && maxVerts > cap / vertexBytes)) return false;
            const uint64_t vb = maxVerts * vertexBytes;
            const uint64_t denom = ib + vb;
            if (denom == 0ull || denom > cap) return false;
            uint64_t eg = cap / denom;
            if (eg == 0ull) return false;
            uint64_t er = (eg * ib + 255ull) & ~255ull;
            while (eg > 0ull && er + eg * vb > cap) --eg;
            if (eg == 0ull) return false;
            return static_cast<uint64_t>(v.max_groups) == eg && static_cast<uint64_t>(v.idx_region) == er;
        };
        idxBytes = maxPrims * 12ull;  // <= 3072
        if (vertexBytes > cap || (vertexBytes != 0ull && maxVerts > cap / vertexBytes)) {
            if (err) *err = "variant vertex scratch size out of range";
            return false;
        }
        const uint64_t vtxBytes = maxVerts * vertexBytes;  // <= cap
        const uint64_t denom = idxBytes + vtxBytes;
        if (denom == 0ull || denom > cap) {
            if (err) *err = "variant scratch layout exceeds capacity";
            return false;
        }
        expGroups = cap / denom;
        if (expGroups == 0ull) {
            if (err) *err = "variant max_groups zero";
            return false;
        }
        expRegion = (expGroups * idxBytes + 255ull) & ~255ull;  // formula contrato
        while (expGroups > 0ull && expRegion + expGroups * vtxBytes > cap) --expGroups;
        if (expGroups == 0ull) {
            if (err) *err = "variant max_groups zero after layout adjust";
            return false;
        }
        if (!isFast && (static_cast<uint64_t>(v.max_groups) != expGroups ||
                        static_cast<uint64_t>(v.idx_region) != expRegion)) {
            if (checkNonCompacted(8ull)) {
                expGroups = v.max_groups;
                expRegion = v.idx_region;
            }
        }
    }
    if (static_cast<uint64_t>(v.max_groups) != expGroups) {
        if (err) *err = "variant max_groups incoherent with scratch layout";
        return false;
    }
    if (static_cast<uint64_t>(v.idx_region) != expRegion) {
        if (err) *err = "variant idx_region incoherent with scratch layout";
        return false;
    }
    // max_groups * max_verts * vertex_bytes = max_groups * vtx_bytes <= cap (sin overflow).
    const uint64_t vtxBytesCheck = maxVerts * vertexBytes;
    uint64_t prod = static_cast<uint64_t>(v.max_groups) * maxVerts;
    if (vertexBytes != 0ull && prod > UINT64_MAX / vertexBytes) {
        if (err) *err = "variant scratch product overflow";
        return false;
    }
    if (vertexBytes != 0ull && static_cast<uint64_t>(v.max_groups) * vtxBytesCheck > cap) {
        if (err) *err = "variant scratch layout overflow";
        return false;
    }
    return true;
}

bool ReadArtifact(const std::wstring& dir, const wchar_t* name, uint32_t expectSize, uint32_t expectCrc,
                  std::vector<uint8_t>* out, std::string* err) {
    if (out) out->clear();
    if (expectSize == 0u) {
        if (expectCrc != 0u) {
            if (err) *err = "zero-size artifact has non-zero crc";
            return false;
        }
        return true;
    }
    std::vector<uint8_t> data;
    std::string rerr;
    if (!ReadFileAll(JoinPath(dir, name), &data, &rerr)) {
        if (err) *err = "read artifact failed: " + rerr;
        return false;
    }
    if (data.size() != expectSize) {
        if (err) *err = "artifact size mismatch";
        return false;
    }
    if (Crc32Ieee(data.data(), data.size()) != expectCrc) {
        if (err) *err = "artifact crc mismatch";
        return false;
    }
    if (out) *out = std::move(data);
    return true;
}

// ---------------------------------------------------------------------------
// JSON mínimo para capture.jsonl
// ---------------------------------------------------------------------------
bool JsonExtractField(const std::string& line, const std::string& key, bool* present, std::string* value) {
    const std::string needle = "\"" + key + "\"";
    size_t p = line.find(needle);
    while (p != std::string::npos) {
        // Asegurarse de que la comilla siguiente tras el nombre es el cierre
        // (la búsqueda por needle ya lo garantiza).
        size_t i = p + needle.size();
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i < line.size() && line[i] == ':') {
            ++i;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (i >= line.size()) return false;
            if (line[i] == 'n') {  // null
                if (present) *present = false;
                if (value) value->clear();
                return true;
            }
            if (line[i] == '"') {
                ++i;
                std::string out;
                while (i < line.size()) {
                    char c = line[i];
                    if (c == '\\' && i + 1 < line.size()) {
                        out.push_back(line[i + 1]);
                        i += 2;
                        continue;
                    }
                    if (c == '"') break;
                    out.push_back(c);
                    ++i;
                }
                if (present) *present = true;
                if (value) *value = out;
                return true;
            }
            size_t j = i;
            while (j < line.size() && line[j] != ',' && line[j] != '}' && line[j] != ' ' && line[j] != '\t') ++j;
            if (present) *present = true;
            if (value) *value = line.substr(i, j - i);
            return true;
        }
        p = line.find(needle, p + needle.size());
    }
    return false;
}

uint64_t ParseLogHashU64(const std::string& raw) {
    std::string s;
    for (char c : raw) {
        if (c != ' ' && c != '\t' && c != '"') s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (s.rfind("0x", 0) == 0) s = s.substr(2);
    if (s.empty() || s == "null" || s == "unknown") return 0;
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (char c : s)
        if (hexval(c) < 0) return 0;
    if (s.size() >= 16) {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            int hi = hexval(s[static_cast<size_t>(i * 2)]);
            int lo = hexval(s[static_cast<size_t>(i * 2 + 1)]);
            uint8_t b = static_cast<uint8_t>((hi << 4) | lo);
            v |= static_cast<uint64_t>(b) << (8 * i);
        }
        return v;
    }
    uint64_t v = 0;
    for (char c : s) v = (v << 4) | static_cast<uint64_t>(hexval(c));
    return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// SHA-256 / CRC / layout hash públicos
// ---------------------------------------------------------------------------
uint64_t Sha256Hash64(const void* data, size_t len) noexcept {
    if (!data && len) return 0;
    auto d = Sha256Digest(data, len);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(d[static_cast<size_t>(i)]) << (8 * i);
    return v;
}

uint32_t Crc32Ieee(const void* data, size_t len) noexcept {
    if (!data || len == 0) return 0u;
    return CrcUpdate(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> LayoutCanonicalBytes(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16,
    uint16_t layout_version, uint32_t policy_override) {
    std::vector<uint8_t> out;
    out.reserve(60);
    PushLE32(out, kLayoutMagic);
    PushLE16(out, layout_version);
    PushLE32(out, convert_abi);
    PushLE64(out, dxil_ms_hash);
    PushLE64(out, dxil_ps_hash);
    PushLE64(out, dxil_as_hash);
    PushLE64(out, root_sig_hash);
    PushLE16(out, numthreads_x);
    PushLE16(out, numthreads_y);
    PushLE16(out, numthreads_z);
    PushLE16(out, shader_max_verts);
    PushLE16(out, shader_max_prims);
    PushLE16(out, output_topology);
    PushLE16(out, 0u);
    uint32_t policy = (policy_override != 0xFFFFFFFFu)
                          ? policy_override
                          : (needs_lower16 ? mh::registry::kLayoutPolicyNeedsLower16 : 0u);
    PushLE32(out, policy);
    return out;
}

uint64_t ComputeLayoutHash(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16) {
    auto canon = LayoutCanonicalBytes(convert_abi, dxil_ms_hash, dxil_ps_hash, dxil_as_hash, root_sig_hash,
                                      numthreads_x, numthreads_y, numthreads_z, shader_max_verts,
                                      shader_max_prims, output_topology, needs_lower16);
    return Sha256Hash64(canon.data(), canon.size());
}

// ---------------------------------------------------------------------------
// Bundle
// ---------------------------------------------------------------------------
std::wstring BundleDir(const std::wstring& cache_root, uint64_t layout_hash) {
    std::wstring base = cache_root;
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    std::wstring rel = L"v" + std::to_wstring(mh::registry::kConvertAbiCurrent) + L"\\" +
                       Widen(FormatHex16(layout_hash));
    if (base.empty()) return rel;
    return base + L"\\" + rel;
}

bool LoadBundle(const std::wstring& cache_root, uint64_t layout_hash, MetaFile& out_meta,
                std::vector<uint8_t>* out_fast_cs, std::vector<uint8_t>* out_fast_vs,
                std::vector<uint8_t>* out_fallback_cs, std::vector<uint8_t>* out_fallback_vs,
                std::string* err, std::vector<uint8_t>* out_as_cs,
                std::vector<uint8_t>* out_tier0_vs) {
    try {
        if (err) err->clear();
        // Coordina con la publicacion atomica del mismo layout_hash (M3).
        LayoutLock bundleLock(layout_hash);
        const std::wstring dir = BundleDir(cache_root, layout_hash);
        std::vector<uint8_t> metaBytes;
        std::string rerr;
        if (!ReadFileAll(JoinPath(dir, L"meta.bin"), &metaBytes, &rerr)) {
            if (err) *err = "meta.bin: " + rerr;
            return false;
        }
        if (metaBytes.size() != sizeof(MetaFile)) {
            if (err) *err = "meta.bin size mismatch";
            return false;
        }
        MetaFile meta{};
        std::memcpy(&meta, metaBytes.data(), sizeof meta);
        if (meta.magic != kMetaMagic) { if (err) *err = "meta.bin invalid magic"; return false; }
        if (meta.version != kMetaVersion) { if (err) *err = "meta.bin unsupported version"; return false; }
        if (meta.header_size != kMetaHeaderSize) { if (err) *err = "meta.bin header_size mismatch"; return false; }
        if (meta.convert_abi != mh::registry::kConvertAbiCurrent) {
            if (err) *err = "meta.bin convert_abi mismatch";
            return false;
        }
        if (meta.reserved0 != 0u) {
            if (err) *err = "meta.bin reserved0 non-zero";
            return false;
        }
        // Hito 7 Fase 3 / Hito 8B: reserved[0..2] guardan (as_cs_size, as_cs_crc32,
        // as_payload_bytes) cuando dxil_as_hash != 0; para bundles sin AS guardan
        // (tier0_vs_size, tier0_vs_crc32, 0) o todos a 0.
        uint32_t asCsSize = 0u;
        uint32_t asCsCrc = 0u;
        uint32_t tier0VsSize = 0u;
        uint32_t tier0VsCrc = 0u;
        if (meta.dxil_as_hash == 0ull) {
            const bool allZero = (meta.reserved[0] == 0u && meta.reserved[1] == 0u && meta.reserved[2] == 0u);
            if (!allZero) {
                const auto t0 = Tier0VsMeta(meta);
                if (!t0) {
                    if (err) *err = "meta.bin reserved fields invalid";
                    return false;
                }
                tier0VsSize = t0->first;
                tier0VsCrc = t0->second;
            }
        } else {
            asCsSize = meta.reserved[0];
            asCsCrc = meta.reserved[1];
            const uint32_t asPayloadBytes = meta.reserved[2];
            if (asCsSize == 0u || asCsCrc == 0u || asPayloadBytes == 0u ||
                asPayloadBytes > kAsMaxPayloadBytes) {
                if (err) *err = "meta.bin invalid AS metadata in reserved fields";
                return false;
            }
        }
        if (meta.layout_hash != layout_hash) { if (err) *err = "meta.bin layout_hash mismatch"; return false; }
        if (!ValidateVariantBasic(meta.fast, true, err)) return false;
        if (!ValidateVariantBasic(meta.fallback, false, err)) return false;

        std::vector<uint8_t> fastCs, fastVs, fbCs, fbVs, asCs, tier0Vs;
        if (!ReadArtifact(dir, L"fast_cs.dxil", meta.fast.cs_size, meta.fast.cs_crc32, &fastCs, err)) return false;
        if (!ReadArtifact(dir, L"fast_vs.dxil", meta.fast.vs_size, meta.fast.vs_crc32, &fastVs, err)) return false;
        if (!ReadArtifact(dir, L"fallback_cs.dxil", meta.fallback.cs_size, meta.fallback.cs_crc32, &fbCs, err))
            return false;
        if (!ReadArtifact(dir, L"fallback_vs.dxil", meta.fallback.vs_size, meta.fallback.vs_crc32, &fbVs, err))
            return false;
        if (asCsSize > 0u) {
            if (!ReadArtifact(dir, L"as_cs.dxil", asCsSize, asCsCrc, &asCs, err)) return false;
        }
        if (tier0VsSize > 0u) {
            if (!ReadArtifact(dir, L"tier0_vs.dxil", tier0VsSize, tier0VsCrc, &tier0Vs, err)) return false;
        }

        // bundle.crc32 (hex 8 + '\n').
        std::vector<uint8_t> crcFile;
        if (!ReadFileAll(JoinPath(dir, L"bundle.crc32"), &crcFile, &rerr)) {
            if (err) *err = "bundle.crc32: " + rerr;
            return false;
        }
        std::string crcText(reinterpret_cast<const char*>(crcFile.data()), crcFile.size());
        while (!crcText.empty() && (crcText.back() == '\n' || crcText.back() == '\r' || crcText.back() == ' '))
            crcText.pop_back();
        if (crcText.size() != 8) {
            if (err) *err = "bundle.crc32 invalid format";
            return false;
        }
        uint32_t fileCrc = 0;
        for (char c : crcText) {
            int hv;
            if (c >= '0' && c <= '9') hv = c - '0';
            else if (c >= 'a' && c <= 'f') hv = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') hv = c - 'A' + 10;
            else { if (err) *err = "bundle.crc32 invalid hex"; return false; }
            fileCrc = (fileCrc << 4) | static_cast<uint32_t>(hv);
        }
        if (fileCrc != meta.bundle_crc32) {
            if (err) *err = "bundle.crc32 mismatch";
            return false;
        }
        const uint32_t calcCrc =
            ComputeBundleCrc(meta, fastCs, fastVs, fbCs, fbVs,
                             asCs.empty() ? nullptr : &asCs,
                             tier0Vs.empty() ? nullptr : &tier0Vs);
        if (calcCrc != meta.bundle_crc32) {
            if (err) *err = "bundle crc mismatch";
            return false;
        }

        out_meta = meta;
        if (out_fast_cs) *out_fast_cs = std::move(fastCs);
        if (out_fast_vs) *out_fast_vs = std::move(fastVs);
        if (out_fallback_cs) *out_fallback_cs = std::move(fbCs);
        if (out_fallback_vs) *out_fallback_vs = std::move(fbVs);
        if (out_as_cs) *out_as_cs = std::move(asCs);
        if (out_tier0_vs) *out_tier0_vs = std::move(tier0Vs);
        return true;
    } catch (...) {
        if (err) *err = "exception in LoadBundle";
        return false;
    }
}

// ---------------------------------------------------------------------------
// Conversión
// ---------------------------------------------------------------------------
ConvertResult ConvertMeshShader(const ConvertRequest& req) {
    ConvertResult res;
    const uint64_t effMs = EffectiveHash(req.dxil_ms_hash, req.ms_bytecode);
    const uint64_t effPs = EffectiveHash(req.dxil_ps_hash, req.ps_bytecode);
    const uint64_t effAs = EffectiveHash(0, req.as_bytecode);

    auto failWith = [&](int32_t hr, const std::string& reason, uint32_t flags) -> ConvertResult {
        res.ok = false;
        res.from_cache = false;
        res.hresult = hr;
        res.reason = reason;
        res.flags = flags | req.flags_hint;
        res.artifact_crc32 = 0;
        res.bundle_dir.clear();
        FailureInfo fi;
        fi.hr = hr;
        fi.reason = reason;
        fi.flags = res.flags;
        fi.layout_hash = req.layout_hash;
        fi.mesh_group_id = req.mesh_group_id;
        fi.ms_hash = effMs;
        fi.ps_hash = effPs;
        fi.as_hash = effAs;
        fi.root_sig_hash = req.root_sig_hash;
        WriteFailureJson(req, fi);
        return res;
    };

    try {
        // Hito 7 Fase 3: soportamos AS+MS (fallback-only) y topologia TRIANGLE (3) o LINE (2).
        if (!IsSupportedOutputTopology(req.output_topology)) {
            return failWith(kHrInvalidArg, kTopologyRejectReason, kVariantFlagRejected);
        }
        const bool hasAs = !req.as_bytecode.empty();
        if (req.ms_bytecode.empty()) return failWith(kHrInvalidArg, "empty ms bytecode", kVariantFlagRejected);

        // Serializa por layout_hash (M3): dos hilos con el mismo layout no
        // compiten por el mismo directorio de bundle. Los layout_hash desconocidos
        // (0) usan el cubo 0 y luego adquieren su cubo real al derivarlo.
        LayoutLock primaryLock(req.layout_hash);
        std::optional<LayoutLock> computedLock;

        // Caché: LoadBundle + B2 (hashes) + C5 (no aceptar fallback-only cuando
        // la request permite FAST, para no envenenar la cache).
        auto tryLoadCache = [&](uint64_t lh) -> bool {
            if (lh == 0) return false;
            MetaFile cached{};
            std::vector<uint8_t> fcs, fvs, bcs, bvs, ascs, t0vs;
            std::string lerr;
            if (!LoadBundle(req.cache_root, lh, cached, &fcs, &fvs, &bcs, &bvs, &lerr, &ascs, &t0vs)) return false;
            if (!CacheMetaMatchesRequest(cached, req, effMs, effPs, effAs)) return false;
            res.ok = true;
            res.from_cache = true;
            res.hresult = 0;
            res.reason = "cached";
            res.meta = cached;
            res.bundle_dir = BundleDir(req.cache_root, lh);
            res.fast_cs = std::move(fcs);
            res.fast_vs = std::move(fvs);
            res.fallback_cs = std::move(bcs);
            res.fallback_vs = std::move(bvs);
            res.as_cs = std::move(ascs);
            res.tier0_vs = std::move(t0vs);
            res.artifact_crc32 = cached.bundle_crc32;
            res.flags = (cached.fast.flags | cached.fallback.flags) | req.flags_hint;
            return true;
        };

        if (req.layout_hash != 0 && tryLoadCache(req.layout_hash)) return res;

        // Desensamblar MS y parsear metadata.
        std::string ms_ll_raw;
        std::string dxcErr;
        int32_t hr = dxc::Disassemble(req.ms_bytecode, &ms_ll_raw, &dxcErr);
        if (hr != 0) return failWith(hr, "MS disassemble: " + dxcErr, kVariantFlagRejected);
        ir::MsInfo msInfo;
        try {
            msInfo = ir::ParseMsInfo(ms_ll_raw);
        } catch (const std::exception& e) {
            return failWith(kHrFail, std::string("MS parse: ") + e.what(), kVariantFlagRejected);
        }
        if (msInfo.kind != "ms")
            return failWith(kHrFail, "not a mesh shader (" + msInfo.kind + ")", kVariantFlagRejected);
        if (msInfo.sm_major < 6 || (msInfo.sm_major == 6 && msInfo.sm_minor < 5))
            return failWith(kHrFail, "mesh shaders below SM 6.5 not supported yet", kVariantFlagRejected);
        if (!IsSupportedMsTopology(msInfo.topology_raw))
            return failWith(kHrInvalidArg, kTopologyRejectReason, kVariantFlagRejected);
        const bool isLine = IsLineMsTopology(msInfo.topology_raw);
        const uint16_t topoCode = isLine ? 2u : 3u;
        if (req.output_topology != 0u && req.output_topology != topoCode)
            return failWith(kHrInvalidArg, "output topology mismatch between request and MS DXIL",
                            kVariantFlagRejected);
        const bool msHadLower16 = msInfo.has_native16_types || (msInfo.shader_flags & 0x20LL) != 0;

        // lower16 SIEMPRE sobre mesh shaders (limpiar flag 0x20; error si quedan half/i16).
        std::string ms_ll;
        try {
            ms_ll = ir::LowerNative16(ms_ll_raw);
        } catch (const std::exception& e) {
            return failWith(kHrFail, std::string("lower16: ") + e.what(),
                            kVariantFlagNeedsLower16 | kVariantFlagRejected);
        }
        uint32_t commonFlags = 0;
        if (msHadLower16) commonFlags |= kVariantFlagNeedsLower16;

        // Hito 7 Fase 3: si hay Amplification Shader, validarlo y traducirlo a AS_CS.
        std::vector<uint8_t> as_cs;
        uint32_t asPayloadBytes = 0u;
        if (hasAs) {
            commonFlags |= kVariantFlagAmplification;
            std::string as_ll_raw;
            int32_t ahr = dxc::Disassemble(req.as_bytecode, &as_ll_raw, &dxcErr);
            if (ahr != 0)
                return failWith(ahr, "AS disassemble: " + dxcErr, commonFlags | kVariantFlagRejected);
            ir::AsInfo asInfo;
            try {
                asInfo = ir::ParseAsInfo(as_ll_raw);
            } catch (const std::exception& e) {
                return failWith(kHrFail, std::string("AS parse: ") + e.what(),
                                commonFlags | kVariantFlagRejected);
            }
            if (asInfo.kind != "as")
                return failWith(kHrFail, "not an amplification shader (" + asInfo.kind + ")",
                                commonFlags | kVariantFlagRejected);
            if (asInfo.sm_major < 6 || (asInfo.sm_major == 6 && asInfo.sm_minor < 5))
                return failWith(kHrFail, "amplification shaders below SM 6.5 not supported yet",
                                commonFlags | kVariantFlagRejected);
            if (asInfo.payload_bytes <= 0 || asInfo.payload_bytes > static_cast<long long>(kAsMaxPayloadBytes))
                return failWith(kHrInvalidArg, "AS payload_bytes out of supported range",
                                commonFlags | kVariantFlagRejected);
            if (msInfo.payload_bytes > 0 && msInfo.payload_bytes != asInfo.payload_bytes)
                return failWith(kHrInvalidArg, "AS/MS payload_bytes mismatch",
                                commonFlags | kVariantFlagRejected);
            asPayloadBytes = static_cast<uint32_t>(asInfo.payload_bytes);
            if (asInfo.has_native16_types || (asInfo.shader_flags & 0x20LL) != 0)
                commonFlags |= kVariantFlagNeedsLower16;
            std::string as_ll;
            try {
                as_ll = ir::LowerNative16(as_ll_raw);
            } catch (const std::exception& e) {
                return failWith(kHrFail, std::string("AS lower16: ") + e.what(),
                                commonFlags | kVariantFlagRejected);
            }
            try {
                auto asRes = ir::ConvertAs(as_ll, kAsMaxWorklistEntries);
                std::string aerr;
                int32_t ashr = dxc::Assemble(asRes.ll, &as_cs, &aerr);
                if (ashr != 0)
                    return failWith(ashr, "AS_CS assemble: " + aerr, commonFlags | kVariantFlagRejected);
            } catch (const std::exception& e) {
                return failWith(kHrFail, std::string("AS convert: ") + e.what(),
                                commonFlags | kVariantFlagRejected);
            }
        }

        // PS opcional: desensamblar y obtener inputs.
        const bool hasPs = !req.ps_bytecode.empty();
        std::string ps_ll;
        std::vector<ir::SigElem> ps_inputs;
        if (hasPs) {
            int32_t phr = dxc::Disassemble(req.ps_bytecode, &ps_ll, &dxcErr);
            if (phr != 0) return failWith(phr, "PS disassemble: " + dxcErr, commonFlags | kVariantFlagRejected);
            try {
                ps_inputs = ir::ParsePsInputs(ps_ll);
            } catch (const std::exception& e) {
                return failWith(kHrFail, std::string("PS parse: ") + e.what(), commonFlags | kVariantFlagRejected);
            }
        }
        const std::vector<ir::SigElem>* psiPtr = hasPs ? &ps_inputs : nullptr;

        // layout_hash: si el llamante no lo trae, derivarlo de los metadatos del MS.
        uint64_t layout_hash = req.layout_hash;
        if (layout_hash == 0) {
            const uint16_t ntx = static_cast<uint16_t>(std::clamp<long long>(msInfo.ntx, 0, 65535));
            const uint16_t nty = static_cast<uint16_t>(std::clamp<long long>(msInfo.nty, 0, 65535));
            const uint16_t ntz = static_cast<uint16_t>(std::clamp<long long>(msInfo.ntz, 0, 65535));
            const uint16_t mv = static_cast<uint16_t>(std::clamp<long long>(msInfo.max_verts, 0, 65535));
            const uint16_t mp = static_cast<uint16_t>(std::clamp<long long>(msInfo.max_prims, 0, 65535));
            layout_hash = ComputeLayoutHash(mh::registry::kConvertAbiCurrent, effMs, effPs, effAs,
                                            req.root_sig_hash, ntx, nty, ntz, mv, mp, topoCode, msHadLower16);
            if (layout_hash != 0) {
                computedLock.emplace(layout_hash);
                if (tryLoadCache(layout_hash)) return res;
            }
        }

        // -------------------------------------------------------------------
        // FAST: CS index-only + MS como VS. No fatal si falla.
        // -------------------------------------------------------------------
        VariantMeta fastMeta{};
        std::vector<uint8_t> fast_cs, fast_vs;
        bool fastOk = false;
        std::string fastWhy;
        std::string fastLegacyNote;
        // Hito 5A Fase 2: FAST verificado (asset finito offline, sin strict)
        // omite el clamping NaN/Inf por vertice; en cualquier otro caso se
        // mantiene el saneamiento. FALLBACK se sanea SIEMPRE.
        const bool allowNanFree = AllowNanFreeFast(req);
        if (hasAs) {
            fastWhy = "as+ms fallback-only";
        } else if (isLine) {
            fastWhy = "line topology fallback-only";
        } else if (!req.allow_fast) {
            fastWhy = "allow_fast=false";
        } else if (req.force_fallback) {
            fastWhy = "force_fallback=true";
        } else {
            try {
                auto blocker = ir::VsModeBlocker(ms_ll);
                if (blocker) {
                    fastWhy = *blocker;
                } else {
                    const long long maxVerts = msInfo.max_verts;
                    const long long maxPrims = msInfo.max_prims;
                    if (req.shader_max_verts != 0 && static_cast<long long>(req.shader_max_verts) != maxVerts) {
                        fastWhy = "shader_max_verts mismatch";
                    } else if (req.shader_max_prims != 0 &&
                               (static_cast<long long>(req.shader_max_prims) > maxPrims ||
                                req.shader_max_prims == 0)) {
                        fastWhy = "shader_max_prims out of range";
                    } else {
                        long long bound = maxPrims;
                        if (req.shader_max_prims != 0)
                            bound = std::min<long long>(maxPrims, static_cast<long long>(req.shader_max_prims));
                        if (ir::CountsCanExceedPrims(ms_ll, bound, maxPrims)) {
                            fastWhy = "SetMeshOutputCounts can exceed bounded max_prims";
                        } else {
                            auto vsres = ir::ConvertMsToVs(ms_ll, !allowNanFree);
                            std::vector<uint8_t> vsBlob;
                            std::string aerr;
                            bool vsOk = true;
                            int32_t vhr = dxc::Assemble(vsres.ll, &vsBlob, &aerr);
                            if (vhr != 0) {
                                fastWhy = "VS assemble: " + aerr;
                                vsOk = false;
                            } else if (hasPs) {
                                std::string vsLl, derr;
                                int32_t dhr = dxc::Disassemble(vsBlob, &vsLl, &derr);
                                if (dhr != 0) {
                                    fastWhy = "VS disassemble: " + derr;
                                    vsOk = false;
                                } else {
                                    auto probs = ir::CheckLinkage(vsLl, ps_ll);
                                    if (!probs.empty()) {
                                        fastWhy = "VS/PS linkage mismatch: ";
                                        for (size_t i = 0; i < probs.size(); ++i) {
                                            if (i) fastWhy += "; ";
                                            fastWhy += probs[i];
                                        }
                                        vsOk = false;
                                    }
                                }
                            }
                            if (vsOk) {
                                // VS OK: generar CS index-only. Hito 5B: primero
                                // ABI 11 compacted R16; si falla la generacion o
                                // el ensamblado/validacion DXC se reintenta la ruta
                                // FAST legacy non-compacted R32 (ABI 10).
                                auto tryBuildFastCs = [&](bool compacted, int idxSize, VariantMeta& outMeta,
                                                          std::vector<uint8_t>& outBlob,
                                                          std::string& errOut) -> bool {
                                    try {
                                        auto csres =
                                            ir::ConvertMs(ms_ll, psiPtr, true, bound, !allowNanFree, compacted,
                                                          idxSize);
                                        std::vector<uint8_t> csBlob;
                                        std::string cerr;
                                        int32_t chr = dxc::Assemble(csres.ll, &csBlob, &cerr);
                                        if (chr != 0) {
                                            errOut = std::string(compacted ? "compacted R16 CS assemble: "
                                                                           : "legacy CS assemble: ") +
                                                     cerr;
                                            return false;
                                        }
                                        outBlob = std::move(csBlob);
                                        outMeta = VariantMeta{};
                                        outMeta.max_verts = static_cast<uint32_t>(csres.meta.max_verts);
                                        outMeta.max_prims = static_cast<uint32_t>(bound);
                                        outMeta.vertex_bytes = 0;
                                        outMeta.max_groups = static_cast<uint32_t>(csres.meta.max_groups);
                                        outMeta.idx_region = static_cast<uint32_t>(csres.meta.idx_region);
                                        outMeta.draw_args_offset = kDrawArgsOffset;
                                        outMeta.trash_offset = kTrashOffset;
                                        outMeta.numthreads_x = static_cast<uint16_t>(msInfo.ntx);
                                        outMeta.numthreads_y = static_cast<uint16_t>(msInfo.nty);
                                        outMeta.numthreads_z = static_cast<uint16_t>(msInfo.ntz);
                                        outMeta.index_size = static_cast<uint16_t>(idxSize);
                                        outMeta.flags =
                                            kVariantFlagAvailable | kVariantFlagIndexOnly | commonFlags;
                                        if (compacted) {
                                            outMeta.flags |= kVariantFlagCompacted;
                                        }
                                        if (idxSize == 2) {
                                            outMeta.flags |= kVariantFlagIndexR16;
                                        }
                                        if (allowNanFree) {
                                            outMeta.flags |= kVariantFlagNanFreeFast;
                                        } else {
                                            // Hito 6 Obj 2: con sanitize_nan=true la
                                            // variante FAST siempre lleva NAN_SANITIZED
                                            // (incluso si el MS no emite stores f32).
                                            outMeta.flags |= kVariantFlagNanSanitized;
                                        }
                                        outMeta.cs_size = static_cast<uint32_t>(outBlob.size());
                                        outMeta.vs_size = static_cast<uint32_t>(vsBlob.size());
                                        outMeta.cs_crc32 = Crc32Ieee(outBlob.data(), outBlob.size());
                                        outMeta.vs_crc32 = Crc32Ieee(vsBlob.data(), vsBlob.size());
                                        return true;
                                    } catch (const std::exception& e) {
                                        errOut = std::string(compacted ? "compacted R16: " : "legacy CS: ") +
                                                 e.what();
                                        return false;
                                    }
                                };
                                const bool preferDirect = ir::ShouldPreferDirectR16(ms_ll);
                                VariantMeta r16Meta{};
                                std::vector<uint8_t> r16Cs;
                                std::string r16Err;
                                if (tryBuildFastCs(!preferDirect, 2, r16Meta, r16Cs, r16Err)) {
                                    fastOk = true;
                                    fast_cs = std::move(r16Cs);
                                    fast_vs = std::move(vsBlob);
                                    fastMeta = r16Meta;
                                } else {
                                    std::string r16Err2;
                                    if (tryBuildFastCs(preferDirect, 2, r16Meta, r16Cs, r16Err2)) {
                                        fastOk = true;
                                        fast_cs = std::move(r16Cs);
                                        fast_vs = std::move(vsBlob);
                                        fastMeta = r16Meta;
                                        fastLegacyNote = r16Err;
                                    } else {
                                        VariantMeta legacyMeta{};
                                        std::vector<uint8_t> legacyCs;
                                        std::string legacyErr;
                                        if (tryBuildFastCs(false, 4, legacyMeta, legacyCs, legacyErr)) {
                                            fastOk = true;
                                            fast_cs = std::move(legacyCs);
                                            fast_vs = std::move(vsBlob);
                                            fastMeta = legacyMeta;
                                            fastLegacyNote = r16Err + "; " + r16Err2;
                                        } else {
                                            fastWhy = r16Err + "; " + r16Err2 + "; " + legacyErr;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } catch (const std::exception& e) {
                fastOk = false;
                fast_cs.clear();
                fast_vs.clear();
                fastMeta = VariantMeta{};
                fastWhy = e.what();
            }
        }

        // Hito 6 Obj 2: defensa de la politica NaN de FAST. Solo un request con
        // trust_asset_finite=true (sin force_fallback ni STRICT_NAN) puede
        // producir una variante NanFreeFast; en cualquier otro caso la variante
        // FAST debe ir marcada como NAN_SANITIZED y nunca como NAN_FREE_FAST.
        if (fastOk) {
            const bool builtNanFree = (fastMeta.flags & kVariantFlagNanFreeFast) != 0u;
            const bool builtNanSan = (fastMeta.flags & kVariantFlagNanSanitized) != 0u;
            const bool nanPolicyMismatch =
                builtNanFree != allowNanFree || builtNanSan != !allowNanFree;
            assert(!nanPolicyMismatch);
            if (nanPolicyMismatch) {
                if (allowNanFree)
                    fastMeta.flags = (fastMeta.flags | kVariantFlagNanFreeFast) & ~kVariantFlagNanSanitized;
                else
                    fastMeta.flags = (fastMeta.flags | kVariantFlagNanSanitized) & ~kVariantFlagNanFreeFast;
            }
        }

        // -------------------------------------------------------------------
        // FALLBACK: CS completo + VS generado. Obligatorio.
        // -------------------------------------------------------------------
        VariantMeta fbMeta{};
        std::vector<uint8_t> fb_cs, fb_vs;
        try {
            // FALLBACK siempre con saneamiento NaN/Inf (sanitize_nan=true implicito).
            auto csres = ir::ConvertMs(ms_ll, psiPtr, false, 0, true, false, 4, hasAs, asPayloadBytes,
                                       req.packed_attr);
            std::string cerr;
            int32_t chr = dxc::Assemble(csres.ll, &fb_cs, &cerr);
            if (chr != 0)
                return failWith(chr, "fallback CS assemble: " + cerr, commonFlags | kVariantFlagRejected);
            std::string hlsl = ir::GenVs(csres.meta, csres.outputs, psiPtr);
            std::string verr;
            // C6: target VS con el SM real del MS (ms_6_5 -> vs_6_5; ms_6_6 -> vs_6_6).
            const std::wstring vsTarget =
                L"vs_" + std::to_wstring(msInfo.sm_major) + L"_" + std::to_wstring(msInfo.sm_minor);
            int32_t vhr = dxc::CompileHlsl(hlsl, vsTarget, &fb_vs, &verr);
            if (vhr != 0)
                return failWith(vhr, "fallback VS compile: " + verr, commonFlags | kVariantFlagRejected);
            if (hasPs) {
                std::string vsLl, derr;
                int32_t dhr = dxc::Disassemble(fb_vs, &vsLl, &derr);
                if (dhr != 0)
                    return failWith(dhr, "fallback VS disassemble: " + derr,
                                    commonFlags | kVariantFlagRejected);
                auto probs = ir::CheckLinkage(vsLl, ps_ll);
                if (!probs.empty()) {
                    std::string why = "fallback VS/PS linkage mismatch: ";
                    for (size_t i = 0; i < probs.size(); ++i) {
                        if (i) why += "; ";
                        why += probs[i];
                    }
                    return failWith(kHrFail, why, commonFlags | kVariantFlagRejected);
                }
            }
            fbMeta = VariantMeta{};
            fbMeta.max_verts = static_cast<uint32_t>(csres.meta.max_verts);
            fbMeta.max_prims = static_cast<uint32_t>(csres.meta.max_prims);
            fbMeta.vertex_bytes = static_cast<uint32_t>(csres.meta.vertex_bytes);
            fbMeta.max_groups = static_cast<uint32_t>(csres.meta.max_groups);
            fbMeta.idx_region = static_cast<uint32_t>(csres.meta.idx_region);
            fbMeta.draw_args_offset = kDrawArgsOffset;
            fbMeta.trash_offset = kTrashOffset;
            fbMeta.numthreads_x = static_cast<uint16_t>(msInfo.ntx);
            fbMeta.numthreads_y = static_cast<uint16_t>(msInfo.nty);
            fbMeta.numthreads_z = static_cast<uint16_t>(msInfo.ntz);
            fbMeta.index_size = 4;
            // FALLBACK siempre se compila con sanitize_nan=true: se marca
            // NAN_SANITIZED de forma incondicional y nunca NAN_FREE_FAST.
            fbMeta.flags = kVariantFlagAvailable | commonFlags | kVariantFlagNanSanitized;
            if (csres.meta.packed_attr) {
                fbMeta.flags |= kVariantFlagPackedAttr;
            }
            assert((fbMeta.flags & kVariantFlagNanFreeFast) == 0u);
            fbMeta.cs_size = static_cast<uint32_t>(fb_cs.size());
            fbMeta.vs_size = static_cast<uint32_t>(fb_vs.size());
            fbMeta.cs_crc32 = Crc32Ieee(fb_cs.data(), fb_cs.size());
            fbMeta.vs_crc32 = Crc32Ieee(fb_vs.data(), fb_vs.size());
        } catch (const std::exception& e) {
            return failWith(kHrFail, std::string("fallback: ") + e.what(), commonFlags | kVariantFlagRejected);
        }

        // -------------------------------------------------------------------
        // Hito 8B (Tier-0): Direct Pull-VS (no-fatal; solo sin AS y no-LINE).
        // -------------------------------------------------------------------
        std::vector<uint8_t> tier0_vs;
        if (!hasAs && !IsLineMsTopology(msInfo.topology_raw) && fastOk) {
            try {
                const auto elig = ir::AnalyzePullVsEligibility(ms_ll);
                if (elig.eligible) {
                    const bool sanT0 = !allowNanFree;
                    auto t0res = ir::ConvertMsToPullVs(ms_ll, sanT0);
                    std::vector<uint8_t> t0bin;
                    std::string t0err;
                    if (dxc::Assemble(t0res.ll, &t0bin, &t0err) == 0 && !t0bin.empty()) {
                        tier0_vs = std::move(t0bin);
                    }
                }
            } catch (...) {
                tier0_vs.clear();
            }
        }

        // MetaFile
        MetaFile meta{};
        meta.magic = kMetaMagic;
        meta.version = kMetaVersion;
        meta.header_size = static_cast<uint16_t>(kMetaHeaderSize);
        meta.convert_abi = mh::registry::kConvertAbiCurrent;
        meta.reserved0 = 0;
        meta.layout_hash = layout_hash;
        meta.mesh_group_id = req.mesh_group_id;
        meta.dxil_ms_hash = effMs;
        meta.dxil_ps_hash = effPs;
        meta.dxil_as_hash = effAs;
        meta.root_sig_hash = req.root_sig_hash;
        meta.fast = fastMeta;
        meta.fallback = fbMeta;
        if (hasAs) {
            meta.reserved[0] = static_cast<uint32_t>(as_cs.size());
            meta.reserved[1] = Crc32Ieee(as_cs.data(), as_cs.size());
            meta.reserved[2] = asPayloadBytes;
        } else if (!tier0_vs.empty()) {
            SetTier0VsMeta(meta, static_cast<uint32_t>(tier0_vs.size()),
                           Crc32Ieee(tier0_vs.data(), tier0_vs.size()));
        } else {
            meta.reserved[0] = meta.reserved[1] = meta.reserved[2] = 0;
        }
        meta.bundle_crc32 =
            ComputeBundleCrc(meta, fast_cs, fast_vs, fb_cs, fb_vs,
                             hasAs ? &as_cs : nullptr,
                             tier0_vs.empty() ? nullptr : &tier0_vs);

        // Persistencia atómica (M3): temporal unico por llamada dentro del
        // mismo volumen; no se borra el bundle final valido antes de tener el
        // nuevo completo. Se intenta MoveFileExW(REPLACE_EXISTING) y, si el
        // destino es un directorio existente (Windows no lo reemplaza con
        // archivos), se usa swap con backup + rollback bajo el lock por layout.
        std::wstring finalDir = BundleDir(req.cache_root, layout_hash);
        if (!req.cache_root.empty()) {
            std::wstring parent = finalDir;
            size_t slash = parent.find_last_of(L"\\/");
            if (slash != std::wstring::npos) parent.resize(slash);
            EnsureDir(parent);
            const std::wstring tmpDir = finalDir + L".tmp_" + UniqueTempTag();
            RemoveAllQuiet(tmpDir);
            EnsureDir(tmpDir);
            bool wok = true;
            auto metaBytes = PackMeta(meta, false);
            wok = wok && WriteFileAll(JoinPath(tmpDir, L"meta.bin"), metaBytes.data(), metaBytes.size());
            if (fastOk) {
                wok = wok && WriteFileAll(JoinPath(tmpDir, L"fast_cs.dxil"), fast_cs.data(), fast_cs.size());
                wok = wok && WriteFileAll(JoinPath(tmpDir, L"fast_vs.dxil"), fast_vs.data(), fast_vs.size());
            }
            wok = wok && WriteFileAll(JoinPath(tmpDir, L"fallback_cs.dxil"), fb_cs.data(), fb_cs.size());
            wok = wok && WriteFileAll(JoinPath(tmpDir, L"fallback_vs.dxil"), fb_vs.data(), fb_vs.size());
            if (hasAs) {
                wok = wok && WriteFileAll(JoinPath(tmpDir, L"as_cs.dxil"), as_cs.data(), as_cs.size());
            }
            if (!tier0_vs.empty()) {
                wok = wok && WriteFileAll(JoinPath(tmpDir, L"tier0_vs.dxil"), tier0_vs.data(), tier0_vs.size());
            }
            std::string crcText = FormatHex32(meta.bundle_crc32) + "\n";
            wok = wok && WriteFileAll(JoinPath(tmpDir, L"bundle.crc32"), crcText.data(), crcText.size());
            if (!wok) {
                RemoveAllQuiet(tmpDir);
                return failWith(kHrFail, "failed to write bundle files", commonFlags | kVariantFlagRejected);
            }
            bool published = false;
            DWORD pubErr = 0;
            if (MoveFileExW(tmpDir.c_str(), finalDir.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                published = true;
            } else {
                pubErr = GetLastError();
                std::error_code ec;
                const bool finalExists = std::filesystem::exists(std::filesystem::path(finalDir), ec);
                if (finalExists) {
                    const std::wstring backupDir = finalDir + L".old_" + UniqueTempTag();
                    RemoveAllQuiet(backupDir);
                    if (MoveFileExW(finalDir.c_str(), backupDir.c_str(), 0)) {
                        if (MoveFileExW(tmpDir.c_str(), finalDir.c_str(), 0)) {
                            published = true;
                            RemoveAllQuiet(backupDir);
                        } else {
                            pubErr = GetLastError();
                            // Rollback: restaurar el bundle anterior.
                            MoveFileExW(backupDir.c_str(), finalDir.c_str(), 0);
                        }
                    } else {
                        pubErr = GetLastError();
                    }
                }
            }
            if (!published) {
                RemoveAllQuiet(tmpDir);
                int32_t whr = static_cast<int32_t>(HRESULT_FROM_WIN32(pubErr ? pubErr : ERROR_WRITE_FAULT));
                return failWith(whr, "failed to publish bundle directory", commonFlags | kVariantFlagRejected);
            }
        }

        res.ok = true;
        res.from_cache = false;
        res.hresult = 0;
        res.meta = meta;
        res.bundle_dir = finalDir;
        res.fast_cs = std::move(fast_cs);
        res.fast_vs = std::move(fast_vs);
        res.fallback_cs = std::move(fb_cs);
        res.fallback_vs = std::move(fb_vs);
        res.as_cs = std::move(as_cs);
        res.tier0_vs = std::move(tier0_vs);
        res.artifact_crc32 = meta.bundle_crc32;
        res.flags = (meta.fast.flags | meta.fallback.flags) | req.flags_hint;
        if (fastOk) {
            res.reason = "fast+fallback";
            if (!fastLegacyNote.empty()) res.reason += " (legacy fallback: " + fastLegacyNote + ")";
        } else {
            res.reason = "fallback" + (fastWhy.empty() ? std::string() : ": " + fastWhy);
        }
        return res;
    } catch (const std::exception& e) {
        return failWith(kHrFail, std::string("exception: ") + e.what(), kVariantFlagRejected);
    } catch (...) {
        return failWith(kHrFail, "unknown exception", kVariantFlagRejected);
    }
}

std::vector<uint8_t> Lower16Bytecode(const std::vector<uint8_t>& bytecode, int32_t* hr, std::string* err) {
    if (hr) *hr = 0;
    if (err) err->clear();
    try {
        if (bytecode.empty()) {
            if (hr) *hr = kHrInvalidArg;
            if (err) *err = "empty bytecode";
            return {};
        }
        std::string ll;
        std::string derr;
        int32_t h = dxc::Disassemble(bytecode, &ll, &derr);
        if (h != 0) {
            if (hr) *hr = h;
            if (err) *err = derr;
            return {};
        }
        std::string lowered;
        try {
            lowered = ir::LowerNative16(ll);
        } catch (const std::exception& e) {
            if (hr) *hr = kHrFail;
            if (err) *err = e.what();
            return {};
        }
        std::vector<uint8_t> out;
        std::string aerr;
        h = dxc::Assemble(lowered, &out, &aerr);
        if (h != 0) {
            if (hr) *hr = h;
            if (err) *err = aerr;
            return {};
        }
        if (hr) *hr = 0;
        return out;
    } catch (const std::exception& e) {
        if (hr) *hr = kHrFail;
        if (err) *err = e.what();
        return {};
    } catch (...) {
        if (hr) *hr = kHrFail;
        if (err) *err = "unknown exception";
        return {};
    }
}

std::vector<uint8_t> NullVsBytecode() {
    // Hito 6.1: blob vs_6_0 precompilado y firmado (0 ms, sin cargar dxcompiler.dll).
    return std::vector<uint8_t>(kPrecompiledNullVs, kPrecompiledNullVs + sizeof(kPrecompiledNullVs));
}

uint32_t ConvertDumpDirectory(const std::wstring& log_dir, const std::wstring& cache_root,
                              const std::wstring& registry_path, uint32_t* out_failed) {
    uint32_t okCount = 0;
    uint32_t failCount = 0;
    try {
        if (out_failed) *out_failed = 0;
        if (log_dir.empty()) return 0;
        std::vector<uint8_t> logBytes;
        std::string rerr;
        if (!ReadFileAll(JoinPath(log_dir, L"capture.jsonl"), &logBytes, &rerr)) return 0;

        struct Rec {
            std::string msHex, psHex, asHex, rootHex;
        };
        std::map<std::string, Rec> groups;
        std::string text(reinterpret_cast<const char*>(logBytes.data()), logBytes.size());
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (nl == std::string::npos) pos = text.size() + 1;
            else pos = nl + 1;
            if (line.empty()) continue;
            std::string type;
            bool hasType = false;
            if (!JsonExtractField(line, "type", &hasType, &type) || !hasType || type != "pso") continue;
            bool hasMs = false, hasPs = false, hasAs = false, hasRoot = false;
            std::string msHex, psHex, asHex, rootHex;
            (void)JsonExtractField(line, "ms_hash", &hasMs, &msHex);
            (void)JsonExtractField(line, "ps_hash", &hasPs, &psHex);
            (void)JsonExtractField(line, "as_hash", &hasAs, &asHex);
            (void)JsonExtractField(line, "root_sig_hash", &hasRoot, &rootHex);
            if (!hasMs || msHex.empty()) continue;
            std::string key = msHex + "|" + (hasPs ? psHex : "") + "|" + (hasAs ? asHex : "") + "|" +
                              (hasRoot ? rootHex : "");
            if (groups.count(key)) continue;
            Rec rec;
            rec.msHex = msHex;
            rec.psHex = hasPs ? psHex : "";
            rec.asHex = hasAs ? asHex : "";
            rec.rootHex = hasRoot ? rootHex : "";
            groups[key] = std::move(rec);
        }

        minreg::MinRegistry reg;
        const bool haveReg = !registry_path.empty() && reg.LoadFile(registry_path);

        std::set<uint64_t> seenLayout;
        const std::wstring dumpShadersDir = JoinPath(log_dir, L"shaders");
        for (const auto& [key, rec] : groups) {
            (void)key;
            std::vector<uint8_t> msBytes;
            if (!ReadFileAll(JoinPath(dumpShadersDir, Widen(rec.msHex + ".ms.dxil")), &msBytes, nullptr))
                continue;
            std::vector<uint8_t> psBytes, asBytes;
            if (!rec.psHex.empty())
                (void)ReadFileAll(JoinPath(dumpShadersDir, Widen(rec.psHex + ".ps.dxil")), &psBytes, nullptr);
            if (!rec.asHex.empty()) {
                if (!ReadFileAll(JoinPath(dumpShadersDir, Widen(rec.asHex + ".as.dxil")), &asBytes, nullptr))
                    asBytes = {0};  // fuerza rechazo AMPLIFICATION aguas abajo
            }
            const uint64_t ms8 = Sha256Hash64(msBytes.data(), msBytes.size());
            const uint64_t ps8 = psBytes.empty() ? 0 : Sha256Hash64(psBytes.data(), psBytes.size());
            const uint64_t as8 = asBytes.empty() ? 0 : Sha256Hash64(asBytes.data(), asBytes.size());
            const uint64_t rootU64 = ParseLogHashU64(rec.rootHex);

            ir::MsInfo info;
            bool infoOk = false;
            try {
                std::string msLl;
                std::string derr;
                if (dxc::Disassemble(msBytes, &msLl, &derr) == 0) {
                    info = ir::ParseMsInfo(msLl);
                    infoOk = true;
                }
            } catch (...) {
                infoOk = false;
            }
            long long ntx = 128, nty = 1, ntz = 1, maxVerts = 64, maxPrims = 126;
            bool triangle = true;
            bool needs16 = false;
            if (infoOk) {
                ntx = info.ntx;
                nty = info.nty;
                ntz = info.ntz;
                maxVerts = info.max_verts;
                maxPrims = info.max_prims;
                triangle = info.triangle;
                needs16 = info.has_native16_types || (info.shader_flags & 0x20LL) != 0;
            }
            const uint64_t layout_hash = ComputeLayoutHash(
                mh::registry::kConvertAbiCurrent, ms8, ps8, as8, rootU64,
                static_cast<uint16_t>(std::clamp<long long>(ntx, 0, 65535)),
                static_cast<uint16_t>(std::clamp<long long>(nty, 0, 65535)),
                static_cast<uint16_t>(std::clamp<long long>(ntz, 0, 65535)),
                static_cast<uint16_t>(std::clamp<long long>(maxVerts, 0, 65535)),
                static_cast<uint16_t>(std::clamp<long long>(maxPrims, 0, 65535)),
                triangle ? 3u : 1u, needs16);

            if (seenLayout.count(layout_hash)) continue;
            seenLayout.insert(layout_hash);

            if (layout_hash != 0) {
                MetaFile m{};
                if (LoadBundle(cache_root, layout_hash, m, nullptr, nullptr, nullptr, nullptr, nullptr)) {
                    ++okCount;
                    continue;
                }
            }

            ConvertRequest req;
            req.ms_bytecode = std::move(msBytes);
            req.ps_bytecode = std::move(psBytes);
            req.as_bytecode = std::move(asBytes);
            req.layout_hash = layout_hash;
            req.dxil_ms_hash = ms8;
            req.dxil_ps_hash = ps8;
            req.root_sig_hash = rootU64;
            req.cache_root = cache_root;
            req.log_dir = log_dir;
            req.failed_dir = JoinPath(log_dir, L"failed");
            req.allow_fast = true;
            req.force_fallback = false;
            req.needs_lower16 = needs16;
            req.packed_attr = []() {
                char buf[32]{};
                DWORD n = GetEnvironmentVariableA("MESH_HYBRID_PACKED_ATTR", buf, sizeof(buf) - 1);
                if (n == 0) return true;
                std::string s(buf, n);
                for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                return !(s == "off" || s == "0" || s == "false");
            }();
            req.shader_max_verts = static_cast<uint32_t>(infoOk ? maxVerts : 0);
            req.shader_max_prims = static_cast<uint32_t>(infoOk ? maxPrims : 0);
            req.index_size = 4;
            req.uvi_size = 4;
            req.output_topology = 3;

            minreg::MinEntry me;
            if (haveReg && reg.FindByLayoutHash(layout_hash, me)) {
                req.mesh_group_id = me.mesh_group_id;
                req.shader_max_verts = me.max_verts;
                req.shader_max_prims = me.max_prims;
                req.index_size = me.index_size;
                req.uvi_size = me.uvi_size;
                req.output_topology = me.output_topology;
                req.needs_lower16 = ((me.flags & static_cast<uint32_t>(mh::registry::MregFlags::NEEDS_LOWER16)) != 0u) || needs16;
            }

            ConvertResult r = ConvertMeshShader(req);
            if (r.ok)
                ++okCount;
            else
                ++failCount;
        }
    } catch (...) {
    }
    if (out_failed) *out_failed = failCount;
    return okCount;
}

bool ValidateVariantMetaForTest(const VariantMeta& v, bool is_fast,
                                std::string* err) {
    return ValidateVariantBasic(v, is_fast, err);
}

bool CacheMetaMatchesRequestForTest(const MetaFile& meta,
                                    const ConvertRequest& req,
                                    uint64_t eff_ms, uint64_t eff_ps,
                                    uint64_t eff_as) {
    return CacheMetaMatchesRequest(meta, req, eff_ms, eff_ps, eff_as);
}

}  // namespace mh::dxil
