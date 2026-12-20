// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
#include "warmer_d3d12.h"

#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <winver.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

// Carga dinamica del d3d12.dll REAL de System32 (patron refs/SCSKiller): aunque
// el target enlaza d3d12.lib, no se referencia ningun export importado, de modo
// que si mesh_warmer.exe convive con el proxy d3d12.dll este no se carga.
namespace {

using PFN_CreateDeviceDyn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_SerializeVrsDyn =
    HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
using PFN_CreateVersionedRsDeserializerDyn = PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER;
using PFN_GetInterfaceDyn = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
using PFN_GetDebugInterfaceDyn = HRESULT(WINAPI*)(REFIID, void**);

struct D3D12RealApi {
    HMODULE mod = nullptr;
    PFN_CreateDeviceDyn createDevice = nullptr;
    PFN_SerializeVrsDyn serializeVrs = nullptr;
    PFN_CreateVersionedRsDeserializerDyn createVersionedRsDeserializer = nullptr;
    PFN_GetInterfaceDyn getInterface = nullptr;
    PFN_GetDebugInterfaceDyn getDebugInterface = nullptr;
};

const D3D12RealApi& RealD3D12() {
    static D3D12RealApi api;
    static std::once_flag once;
    std::call_once(once, []() {
        wchar_t sys[MAX_PATH] = {};
        const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring path;
        if (n > 0 && n + 12 < MAX_PATH) {
            path.assign(sys, n);
            path += L"\\d3d12.dll";
        } else {
            path = L"d3d12.dll";
        }
        HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryW(path.c_str());
        api.mod = m;
        if (!m) return;
        api.createDevice = reinterpret_cast<PFN_CreateDeviceDyn>(GetProcAddress(m, "D3D12CreateDevice"));
        api.serializeVrs = reinterpret_cast<PFN_SerializeVrsDyn>(
            GetProcAddress(m, "D3D12SerializeVersionedRootSignature"));
        api.createVersionedRsDeserializer = reinterpret_cast<PFN_CreateVersionedRsDeserializerDyn>(
            GetProcAddress(m, "D3D12CreateVersionedRootSignatureDeserializer"));
        api.getInterface = reinterpret_cast<PFN_GetInterfaceDyn>(GetProcAddress(m, "D3D12GetInterface"));
        api.getDebugInterface =
            reinterpret_cast<PFN_GetDebugInterfaceDyn>(GetProcAddress(m, "D3D12GetDebugInterface"));
    });
    return api;
}

}  // namespace

// Agility SDK cargado por el loader a partir de los exports del EXE (patron
// scripts/bench_harness.cpp). Sin Developer Mode es la via fiable: el loader
// lee D3D12SDKVersion/D3D12SDKPath y carga <exe>\D3D12\D3D12Core.dll.
extern "C" {
__declspec(dllexport) UINT D3D12SDKVersion = 618;
__declspec(dllexport) const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace mh::warmer {
namespace {
std::mutex g_agilityMu;
AgilitySdkStatus g_agilityStatus;
std::string g_agilityPathStorage;
std::string g_agilityDiagnostic;

void AppendAgilityDiagnostic(const std::string& d) noexcept {
    if (d.empty()) return;
    try {
        std::lock_guard<std::mutex> lk(g_agilityMu);
        if (!g_agilityDiagnostic.empty()) g_agilityDiagnostic += "; ";
        g_agilityDiagnostic += d;
    } catch (...) {
    }
}
}  // namespace

AgilitySdkStatus GetAgilitySdkStatus() noexcept {
    try {
        std::lock_guard<std::mutex> lk(g_agilityMu);
        AgilitySdkStatus st = g_agilityStatus;
        if (!g_agilityDiagnostic.empty()) {
            if (!st.status.empty()) st.status += "; ";
            st.status += g_agilityDiagnostic;
        }
        return st;
    } catch (...) {
        return AgilitySdkStatus{};
    }
}

void ConfigureAgilitySdkExports(const WarmerOptions& opts, const std::wstring& exeDir) noexcept {
    try {
        const bool requested = opts.sdkVersion != 0 || !opts.sdkPath.empty();
        const uint32_t ver = opts.sdkVersion != 0 ? opts.sdkVersion : 618u;
        const std::wstring relW = opts.sdkPath.empty() ? L".\\D3D12\\" : opts.sdkPath;
        std::error_code ec;
        const std::filesystem::path sdkDir = std::filesystem::path(exeDir) / std::filesystem::path(relW);
        const std::filesystem::path core = sdkDir / L"D3D12Core.dll";
        const bool corePresent = std::filesystem::is_regular_file(core, ec) && !ec;
        auto toUtf8 = [](const std::wstring& w) {
            if (w.empty()) return std::string();
            const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                              nullptr, nullptr);
            if (n <= 0) return std::string();
            std::string u(static_cast<size_t>(n), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u.data(), n, nullptr, nullptr);
            return u;
        };
        const std::string relUtf8 = toUtf8(relW);

        AgilitySdkStatus st;
        st.requested = requested;
        st.corePresent = corePresent;
        st.sdkPath = relUtf8;
        std::lock_guard<std::mutex> lk(g_agilityMu);
        g_agilityDiagnostic.clear();
        if (requested && corePresent) {
            g_agilityPathStorage = relUtf8;
            D3D12SDKVersion = ver;
            D3D12SDKPath = g_agilityPathStorage.c_str();
            st.exportsEnabled = true;
            st.status = "exports_enabled";
        } else {
            // Sin peticion explicita (o sin D3D12Core.dll) se neutralizan los
            // exports para degradar al runtime inbox sin romper la ejecucion.
            D3D12SDKVersion = 0;
            D3D12SDKPath = "";
            st.exportsEnabled = false;
            if (requested) {
                st.status = "core_missing:" + toUtf8(core.wstring());
            } else {
                st.status = "not_requested";
            }
        }
        g_agilityStatus = st;
    } catch (...) {
        try {
            D3D12SDKVersion = 0;
            D3D12SDKPath = "";
        } catch (...) {
        }
    }
}

}  // namespace mh::warmer

#include "dxc_com.h"
#include "meta_index.h"
#include "pipeline_lib_cache.h"
#include "pso_cache.h"
#include "pso_cache_identity.h"
#include "registry_loader.h"
#include "sha256.h"

namespace mh::warmer {
namespace {

// ---------------------------------------------------------------------------
// Utilidades COM / cadenas / ficheros
// ---------------------------------------------------------------------------
template <typename T>
class Com {
public:
    Com() = default;
    ~Com() { Reset(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    T* Get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    T** Put() noexcept {
        Reset();
        return &p_;
    }
    void Reset() noexcept {
        if (p_) {
            p_->Release();
            p_ = nullptr;
        }
    }
    T* Detach() noexcept {
        T* x = p_;
        p_ = nullptr;
        return x;
    }
    void Attach(T* x) noexcept {
        Reset();
        p_ = x;
    }

private:
    T* p_ = nullptr;
};

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string u;
    u.resize(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u.data(), n, nullptr, nullptr);
    return u;
}

bool WriteAllBytes(const std::wstring& path, const void* data, size_t len) {
    try {
        std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (len) out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
        return out.good();
    } catch (...) {
        return false;
    }
}

bool ReadAllBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) return false;
        in.seekg(0, std::ios::end);
        const std::streamoff sz = in.tellg();
        if (sz < 0 || sz > static_cast<std::streamoff>(64ll << 20)) return false;
        in.seekg(0, std::ios::beg);
        out.resize(static_cast<size_t>(sz));
        if (sz > 0 && !in.read(reinterpret_cast<char*>(out.data()), sz)) {
            out.clear();
            return false;
        }
        return true;
    } catch (...) {
        out.clear();
        return false;
    }
}

void EnsureDir(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);
}

std::string HrHex(HRESULT hr) {
    return "0x" + FormatHex32(static_cast<uint32_t>(hr));
}

// ---------------------------------------------------------------------------
// Runtime/version Info + Debug Layer/InfoQueue (hotfix v0.10.3)
// ---------------------------------------------------------------------------
std::string FileVersionString(const std::wstring& path) {
    if (path.empty()) return {};
    static HMODULE ver = []() -> HMODULE {
        HMODULE m = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryW(L"version.dll");
        return m;
    }();
    if (!ver) return {};
    using FnSize = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using FnGet = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using FnQuery = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    auto fnSize = reinterpret_cast<FnSize>(GetProcAddress(ver, "GetFileVersionInfoSizeW"));
    auto fnGet = reinterpret_cast<FnGet>(GetProcAddress(ver, "GetFileVersionInfoW"));
    auto fnQuery = reinterpret_cast<FnQuery>(GetProcAddress(ver, "VerQueryValueW"));
    if (!fnSize || !fnGet || !fnQuery) return {};
    const DWORD sz = fnSize(path.c_str(), nullptr);
    if (sz == 0) return {};
    try {
        std::vector<uint8_t> buf(sz);
        if (!fnGet(path.c_str(), 0, sz, buf.data())) return {};
        VS_FIXEDFILEINFO* fi = nullptr;
        UINT fiLen = 0;
        if (!fnQuery(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&fi), &fiLen) || !fi) return {};
        char out[64];
        std::snprintf(out, sizeof out, "%u.%u.%u.%u",
                      static_cast<unsigned>(HIWORD(fi->dwFileVersionMS)),
                      static_cast<unsigned>(LOWORD(fi->dwFileVersionMS)),
                      static_cast<unsigned>(HIWORD(fi->dwFileVersionLS)),
                      static_cast<unsigned>(LOWORD(fi->dwFileVersionLS)));
        return std::string(out);
    } catch (...) {
        return {};
    }
}

void QueryLoadedD3D12Core(std::string& pathOut, std::string& versionOut) noexcept {
    pathOut.clear();
    versionOut.clear();
    try {
        HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
        if (!core) return;
        wchar_t buf[32768] = {};
        const DWORD n = GetModuleFileNameW(core, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
        if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return;
        const std::wstring w(buf, n);
        pathOut = WideToUtf8(w);
        versionOut = FileVersionString(w);
    } catch (...) {
    }
}

struct DebugCapture {
    bool requested = false;
    bool layerAvailable = false;
    std::string status = "not_requested";
    Com<ID3D12Debug> debug;
    Com<ID3D12InfoQueue> infoQueue;
    std::mutex mu;
    uint64_t errors = 0;
    uint64_t warnings = 0;
    uint64_t messages = 0;
};

const char* SeverityLabel(D3D12_MESSAGE_SEVERITY s) noexcept {
    switch (static_cast<int>(s)) {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
        case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
        case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
        case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
        case D3D12_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
        default: return "UNKNOWN";
    }
}

void InitDebugLayer(const D3D12RealApi& api, const WarmerOptions& opts, DebugCapture& dbg) noexcept {
    dbg.requested = opts.d3d12Debug;
    if (!opts.d3d12Debug) {
        dbg.status = "not_requested";
        return;
    }
    if (!api.getDebugInterface) {
        dbg.status = "d3d12_get_debug_interface_unavailable";
        if (!opts.quiet)
            std::fprintf(stderr, "mesh_warmer: warning: D3D12 Debug Layer no disponible (export ausente); sin debug\n");
        return;
    }
    try {
        const HRESULT hr = api.getDebugInterface(__uuidof(ID3D12Debug),
                                                 reinterpret_cast<void**>(dbg.debug.Put()));
        if (FAILED(hr) || !dbg.debug) {
            dbg.status = "get_debug_interface_failed_" + HrHex(hr);
            if (!opts.quiet)
                std::fprintf(stderr,
                             "mesh_warmer: warning: D3D12GetDebugInterface fallo %s (Debug Layer ausente o "
                             "D3D12SDKLayers.dll incompatible); se continua sin debug\n",
                             HrHex(hr).c_str());
            return;
        }
        dbg.debug->EnableDebugLayer();
        dbg.layerAvailable = true;
        dbg.status = "enabled";
    } catch (...) {
        dbg.status = "get_debug_interface_exception";
    }
}

void AttachInfoQueue(ID3D12Device* dev, const WarmerOptions& opts, DebugCapture& dbg) noexcept {
    if (!dbg.layerAvailable || !dev) return;
    try {
        const HRESULT hr = dev->QueryInterface(__uuidof(ID3D12InfoQueue),
                                               reinterpret_cast<void**>(dbg.infoQueue.Put()));
        if (FAILED(hr) || !dbg.infoQueue) {
            dbg.layerAvailable = false;
            if (!dbg.status.empty()) dbg.status += "; ";
            dbg.status += "infoqueue_failed_" + HrHex(hr);
            if (!opts.quiet)
                std::fprintf(stderr, "mesh_warmer: warning: ID3D12InfoQueue no disponible (%s)\n",
                             HrHex(hr).c_str());
        } else if (!dbg.status.empty()) {
            dbg.status += "; infoqueue_attached";
        } else {
            dbg.status = "infoqueue_attached";
        }
    } catch (...) {
        dbg.layerAvailable = false;
        dbg.status = "infoqueue_exception";
    }
}

void CaptureDebugMessages(DebugCapture& dbg, const char* context, bool clear, std::vector<std::string>* out) {
    if (!dbg.infoQueue) return;
    std::lock_guard<std::mutex> lk(dbg.mu);
    ID3D12InfoQueue* q = dbg.infoQueue.Get();
    if (!q) return;
    const UINT64 count = q->GetNumStoredMessages();
    const UINT64 limit = count > 256ull ? 256ull : count;
    for (UINT64 i = 0; i < limit; ++i) {
        SIZE_T len = 0;
        HRESULT hr = q->GetMessage(i, nullptr, &len);
        if (FAILED(hr) || len == 0) continue;
        try {
            std::vector<uint8_t> buf(static_cast<size_t>(len));
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            hr = q->GetMessage(i, msg, &len);
            if (FAILED(hr) || !msg) continue;
            const int sev = static_cast<int>(msg->Severity);
            ++dbg.messages;
            if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
                ++dbg.errors;
            } else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
                ++dbg.warnings;
            }
            std::string desc;
            if (msg->pDescription && msg->DescriptionByteLength > 0) {
                desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
                while (!desc.empty() && (desc.back() == '\0' || desc.back() == '\n' || desc.back() == '\r')) {
                    desc.pop_back();
                }
            }
            std::string line = std::string("severity=") + SeverityLabel(msg->Severity) +
                               " id=" + std::to_string(static_cast<int>(msg->ID)) + " desc=" + desc;
            if (context && *context) line = std::string(context) + ": " + line;
            if (out) out->push_back(line);
        } catch (...) {
        }
    }
    if (clear) q->ClearStoredMessages();
}

void LogDebugMessages(const std::vector<std::string>& msgs) {
    for (const std::string& m : msgs) {
        std::fprintf(stderr, "mesh_warmer[d3d12-debug] %s\n", m.c_str());
    }
}

// Mapeo JobStage -> stage del contrato pso_cache.bin (0..5).
uint32_t PsoStageForJob(JobStage s) noexcept {
    switch (s) {
        case JobStage::CsFast: return static_cast<uint32_t>(mh::pso_cache::PsoStage::CsFast);
        case JobStage::CsFallback: return static_cast<uint32_t>(mh::pso_cache::PsoStage::CsFallback);
        case JobStage::VsFast: return static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxFast);
        case JobStage::VsFallback: return static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxFallback);
        case JobStage::AsCs: return static_cast<uint32_t>(mh::pso_cache::PsoStage::AsCs);
        case JobStage::VsTier0: return static_cast<uint32_t>(mh::pso_cache::PsoStage::GfxTier0);
    }
    return static_cast<uint32_t>(mh::pso_cache::PsoStage::CsFast);
}

// ---------------------------------------------------------------------------
// Serializacion de root signatures
// ---------------------------------------------------------------------------
D3D12_ROOT_PARAMETER1 MakeCbv(UINT reg, UINT space, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
    p.ShaderVisibility = vis;
    return p;
}

D3D12_ROOT_PARAMETER1 MakeRootConstants(UINT reg, UINT space, UINT num, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants = {reg, space, num};
    p.ShaderVisibility = vis;
    return p;
}

D3D12_ROOT_PARAMETER1 MakeSrv(UINT reg, UINT space, D3D12_SHADER_VISIBILITY vis,
                              D3D12_ROOT_DESCRIPTOR_FLAGS flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p.Descriptor = {reg, space, flags};
    p.ShaderVisibility = vis;
    return p;
}

D3D12_ROOT_PARAMETER1 MakeUav(UINT reg, UINT space, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    p.ShaderVisibility = vis;
    return p;
}

void AppendEmuParams(std::vector<D3D12_ROOT_PARAMETER1>& params) {
    constexpr UINT kEmuSpace = 999;
    params.push_back(MakeUav(0, kEmuSpace, D3D12_SHADER_VISIBILITY_ALL));
    params.push_back(MakeSrv(0, kEmuSpace, D3D12_SHADER_VISIBILITY_ALL));
    params.push_back(MakeSrv(1, kEmuSpace, D3D12_SHADER_VISIBILITY_ALL));
    params.push_back(MakeRootConstants(0, kEmuSpace, 6, D3D12_SHADER_VISIBILITY_ALL));
}

std::vector<D3D12_ROOT_PARAMETER1> MakeSampleBaseParams() {
    std::vector<D3D12_ROOT_PARAMETER1> p;
    p.reserve(6);
    p.push_back(MakeCbv(0, 0, D3D12_SHADER_VISIBILITY_ALL));
    p.push_back(MakeRootConstants(1, 0, 2, D3D12_SHADER_VISIBILITY_ALL));
    // La root signature original del sample (embebida en MeshletMS.cso por DXC)
    // usa SRV sin DATA_VOLATILE; debe coincidir byte a byte con lo que el
    // proxy serializa desde el CSO para que root_sig_hash/layout_hash encajen.
    p.push_back(MakeSrv(0, 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_DESCRIPTOR_FLAG_NONE));
    p.push_back(MakeSrv(1, 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_DESCRIPTOR_FLAG_NONE));
    p.push_back(MakeSrv(2, 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_DESCRIPTOR_FLAG_NONE));
    p.push_back(MakeSrv(3, 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_DESCRIPTOR_FLAG_NONE));
    return p;
}

bool SerializeRs(const std::vector<D3D12_ROOT_PARAMETER1>& params, D3D12_ROOT_SIGNATURE_FLAGS flags,
                 std::vector<uint8_t>& out, std::string& err) {
    out.clear();
    D3D12_ROOT_SIGNATURE_DESC1 d{};
    d.NumParameters = static_cast<UINT>(params.size());
    d.pParameters = params.empty() ? nullptr : params.data();
    d.NumStaticSamplers = 0;
    d.pStaticSamplers = nullptr;
    d.Flags = flags;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d;
    Com<ID3DBlob> blob;
    Com<ID3DBlob> eblob;
    const D3D12RealApi& api = RealD3D12();
    if (!api.serializeVrs) {
        err = "D3D12SerializeVersionedRootSignature unavailable (System32 d3d12.dll)";
        return false;
    }
    const HRESULT hr = api.serializeVrs(&vd, blob.Put(), eblob.Put());
    if (FAILED(hr) || !blob) {
        err = "D3D12SerializeVersionedRootSignature failed hr=" + HrHex(hr);
        if (eblob && eblob->GetBufferPointer())
            err += " " + std::string(static_cast<const char*>(eblob->GetBufferPointer()));
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    out.assign(p, p + blob->GetBufferSize());
    return !out.empty();
}

bool SerializeMinimalRs(std::vector<uint8_t>& out, std::string& err) {
    std::vector<D3D12_ROOT_PARAMETER1> params;
    AppendEmuParams(params);
    return SerializeRs(params, D3D12_ROOT_SIGNATURE_FLAG_NONE, out, err);
}

// ---------------------------------------------------------------------------
// Stream de PSO grafico (patron SubObj alineado a 8, igual que proxy)
// ---------------------------------------------------------------------------
// Verificacion de constantes contra d3d12.h (SDK 10.0.26100): ids usados por
// GfxStreamSubobjectOrder/SanitizeGfxStateFlagsBytes y flags de root sig.
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) == 0u,
              "subobj ROOT_SIGNATURE == 0");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) == 1u, "subobj VS == 1");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) == 2u, "subobj PS == 2");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) == 8u, "subobj BLEND == 8");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK) == 9u,
              "subobj SAMPLE_MASK == 9");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) == 10u,
              "subobj RASTERIZER == 10");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) == 11u,
              "subobj DEPTH_STENCIL == 11");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) == 12u,
              "subobj INPUT_LAYOUT == 12");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE) == 13u,
              "subobj IB_STRIP_CUT_VALUE == 13");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) == 14u,
              "subobj PRIMITIVE_TOPOLOGY == 14");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) == 15u,
              "subobj RT_FORMATS == 15");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) == 16u,
              "subobj DEPTH_STENCIL_FORMAT == 16");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) == 17u,
              "subobj SAMPLE_DESC == 17");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK) == 18u,
              "subobj NODE_MASK == 18");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) == 20u, "subobj FLAGS == 20");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) == 21u,
              "subobj DEPTH_STENCIL1 == 21");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) == 22u,
              "subobj VIEW_INSTANCING == 22");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) == 26u,
              "subobj DEPTH_STENCIL2 == 26");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) == 27u,
              "subobj RASTERIZER1 == 27");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) == 28u,
              "subobj RASTERIZER2 == 28");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) == 0x1u,
              "ALLOW_IA == 0x1");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT) == 0x40u,
              "ALLOW_STREAM_OUTPUT == 0x40");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) == 0x400u,
              "CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED == 0x400");
static_assert(static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) == 0x800u,
              "SAMPLER_HEAP_DIRECTLY_INDEXED == 0x800");

template <typename T>
struct SubObj {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};

template <typename T>
constexpr size_t SubObjSize() {
    static_assert(alignof(T) <= 8, "SubObj soporta alineacion <= 8");
    return (sizeof(SubObj<T>) + 7u) & ~size_t(7u);
}

template <typename T>
void AppendSubobj(std::vector<char>& buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const T& v) {
    const size_t sz = SubObjSize<T>();
    const size_t base = buf.size();
    buf.resize(base + sz, 0);
    SubObj<T> s{};
    s.type = t;
    s.inner = v;
    const size_t copy = sizeof(s) < sz ? sizeof(s) : sz;
    std::memcpy(buf.data() + base, &s, copy);
}

D3D12_RASTERIZER_DESC DefaultRasterizer() {
    D3D12_RASTERIZER_DESC d{};
    d.FillMode = D3D12_FILL_MODE_SOLID;
    d.CullMode = D3D12_CULL_MODE_BACK;
    d.FrontCounterClockwise = FALSE;
    d.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    d.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    d.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    d.DepthClipEnable = TRUE;
    d.MultisampleEnable = FALSE;
    d.AntialiasedLineEnable = FALSE;
    d.ForcedSampleCount = 0;
    d.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    return d;
}

D3D12_BLEND_DESC DefaultBlend() {
    D3D12_BLEND_DESC d{};
    d.AlphaToCoverageEnable = FALSE;
    d.IndependentBlendEnable = FALSE;
    for (UINT i = 0; i < 8; ++i) {
        D3D12_RENDER_TARGET_BLEND_DESC& rt = d.RenderTarget[i];
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = (i == 0) ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
    }
    return d;
}

D3D12_DEPTH_STENCIL_DESC DefaultDepthStencil() {
    D3D12_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = TRUE;
    d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    d.StencilEnable = FALSE;
    d.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    d.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    d.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.BackFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    d.BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d.BackFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    d.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    return d;
}

D3D12_PIPELINE_STATE_STREAM_DESC MakeStreamDesc(std::vector<char>& buf) {
    D3D12_PIPELINE_STATE_STREAM_DESC d{};
    d.SizeInBytes = buf.size();
    d.pPipelineStateSubobjectStream = buf.empty() ? nullptr : buf.data();
    return d;
}

void AppendEmptyInputLayout(std::vector<char>& buf) {
    char raw[24] = {};
    const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT;
    std::memcpy(raw, &t, sizeof t);
    buf.insert(buf.end(), raw, raw + sizeof raw);
}

void BuildGfxStream(std::vector<char>& buf, ID3D12RootSignature* rs, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>* ps, bool minimal) {
    buf.clear();
    // v0.10.6 (paridad Rust build_gfx_stream): estado no-mesh, INPUT_LAYOUT
    // vacio, ROOT_SIGNATURE, PS, VS, TOPOLOGY.
    const std::vector<uint32_t> order = GfxStreamSubobjectOrder(minimal);
    for (const uint32_t t : order) {
        switch (static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(t)) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthStencil());
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
            D3D12_RT_FORMAT_ARRAY rtv{};
            rtv.NumRenderTargets = 1;
            rtv.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtv);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: {
            const DXGI_SAMPLE_DESC sample{1, 0};
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sample);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            AppendEmptyInputLayout(buf);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
            if (ps && !ps->empty()) {
                D3D12_SHADER_BYTECODE psDesc{};
                psDesc.pShaderBytecode = ps->data();
                psDesc.BytecodeLength = ps->size();
                AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psDesc);
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: {
            D3D12_SHADER_BYTECODE vsDesc{};
            vsDesc.pShaderBytecode = vs.empty() ? nullptr : vs.data();
            vsDesc.BytecodeLength = vs.size();
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsDesc);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            AppendSubobj(buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                         D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
            break;
        default:
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Device / adapter
// ---------------------------------------------------------------------------
struct DeviceInfo {
    Com<ID3D12Device> dev;
    Com<ID3D12Device2> dev2;
    Com<ID3D12Device6> dev6;
    std::string adapter = "unknown";
};

std::string AdapterName(ID3D12Device* dev) {
    try {
        if (!dev) return "unknown";
        Com<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.Put()))) || !factory) return "unknown";
        Com<IDXGIAdapter1> adapter;
        const LUID luid = dev->GetAdapterLuid();
        if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.Put()))) || !adapter) return "unknown";
        DXGI_ADAPTER_DESC desc{};
        if (FAILED(adapter->GetDesc(&desc))) return "unknown";
        std::string name = WideToUtf8(desc.Description);
        return name.empty() ? std::string("unknown") : name;
    } catch (...) {
        return "unknown";
    }
}

bool CreateHiddenDevice(const WarmerOptions& opts, DeviceInfo& out, DebugCapture& dbg, std::string& err) {
    const D3D12RealApi& api = RealD3D12();
    if (!api.createDevice) {
        err = "D3D12CreateDevice unavailable (System32 d3d12.dll)";
        return false;
    }
    // Agility SDK: primario via exports del EXE (ConfigureAgilitySdkExports).
    // SetSDKVersion se mantiene solo como override/diagnostico y se comprueba HRESULT.
    if (opts.sdkVersion != 0 || !opts.sdkPath.empty()) {
        try {
            Com<ID3D12SDKConfiguration> cfg;
            if (api.getInterface &&
                SUCCEEDED(api.getInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(cfg.Put()))) && cfg) {
                std::string path = WideToUtf8(opts.sdkPath);
                if (path.empty()) path = ".\\D3D12\\";
                const UINT ver = opts.sdkVersion != 0 ? opts.sdkVersion : 618u;
                const HRESULT shr = cfg->SetSDKVersion(ver, path.c_str());
                if (SUCCEEDED(shr)) {
                    AppendAgilityDiagnostic("SetSDKVersion=ok");
                } else {
                    AppendAgilityDiagnostic("SetSDKVersion=" + HrHex(shr));
                    if (!opts.quiet)
                        std::fprintf(stderr,
                                     "mesh_warmer: warning: SetSDKVersion hr=%s; se usa el export "
                                     "D3D12SDKVersion/Path del exe\n",
                                     HrHex(shr).c_str());
                }
            } else {
                AppendAgilityDiagnostic("SetSDKVersion=get_interface_failed");
            }
        } catch (...) {
            AppendAgilityDiagnostic("SetSDKVersion=exception");
        }
    }
    InitDebugLayer(api, opts, dbg);
    // Reintento descendente 12_2 -> 12_1 -> 12_0 (docs/HITO4_CONTRACT.md §3.1).
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0};
    HRESULT last = E_FAIL;
    for (const D3D_FEATURE_LEVEL fl : levels) {
        ID3D12Device* raw = nullptr;
        const HRESULT hr = api.createDevice(nullptr, fl, IID_PPV_ARGS(&raw));
        if (SUCCEEDED(hr) && raw) {
            out.dev.Attach(raw);
            break;
        }
        if (raw) raw->Release();
        last = hr;
    }
    if (!out.dev) {
        err = "D3D12CreateDevice failed (tried 12_2/12_1/12_0), last hr=" + HrHex(last);
        return false;
    }
    AttachInfoQueue(out.dev.Get(), opts, dbg);
    out.dev2.Attach([&]() -> ID3D12Device2* {
        ID3D12Device2* p = nullptr;
        if (FAILED(out.dev->QueryInterface(IID_PPV_ARGS(&p)))) return nullptr;
        return p;
    }());
    out.adapter = AdapterName(out.dev.Get());
    {
        ID3D12Device6* p = nullptr;
        if (SUCCEEDED(out.dev->QueryInterface(IID_PPV_ARGS(&p)))) out.dev6.Attach(p);
    }
    if (out.dev6) {
        try {
            BOOL further = FALSE;
            (void)out.dev6->SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE_ALLOWED,
                                                        D3D12_MEASUREMENTS_ACTION_KEEP_ALL, nullptr, &further);
        } catch (...) {
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Sidecars PS / root signatures
// ---------------------------------------------------------------------------
std::vector<std::wstring> DedupDirs(const std::vector<std::wstring>& dirs) {
    std::vector<std::wstring> out;
    for (const std::wstring& d : dirs) {
        if (d.empty()) continue;
        bool dup = false;
        for (const std::wstring& e : out) {
            if (_wcsicmp(e.c_str(), d.c_str()) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(d);
    }
    return out;
}

std::map<uint64_t, std::vector<uint8_t>> IndexShaderSidecarsBySuffix(
    const std::vector<std::wstring>& dirs, const std::vector<std::wstring>& suffixes) {
    std::map<uint64_t, std::vector<uint8_t>> map;
    try {
        for (const std::wstring& dir : DedupDirs(dirs)) {
            std::error_code ec;
            std::filesystem::path base(dir);
            if (!std::filesystem::is_directory(base, ec) || ec) continue;
            std::vector<std::filesystem::path> files;
            for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code sec;
                if (!it->is_regular_file(sec) || sec) continue;
                std::wstring lower = it->path().filename().wstring();
                for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
                bool match = false;
                for (const std::wstring& suf : suffixes) {
                    if (lower.size() >= suf.size() &&
                        lower.compare(lower.size() - suf.size(), suf.size(), suf) == 0) {
                        match = true;
                        break;
                    }
                }
                if (!match) continue;
                files.push_back(it->path());
            }
            std::sort(files.begin(), files.end());
            for (const auto& f : files) {
                std::vector<uint8_t> bytes;
                if (!ReadAllBytes(f.wstring(), bytes) || bytes.empty()) continue;
                const uint64_t h = mh::Sha256First8Le(bytes.data(), bytes.size());
                if (h != 0 && !map.count(h)) map.emplace(h, std::move(bytes));
            }
        }
    } catch (...) {
    }
    return map;
}

std::map<uint64_t, std::vector<uint8_t>> IndexPsSidecars(const std::vector<std::wstring>& dirs) {
    return IndexShaderSidecarsBySuffix(dirs, {L".ps.dxil", L".ps.cso"});
}

bool DxbcNeedsNative16Sfi0(const void* bytecode, size_t len) noexcept {
    if (!bytecode || len < 32u) return false;
    const uint8_t* p = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t parts = 0;
    std::memcpy(&parts, p + 28, sizeof parts);
    if (parts > 64u) return false;
    for (uint32_t i = 0; i < parts; ++i) {
        const size_t offSlot = 32u + static_cast<size_t>(i) * 4u;
        if (offSlot + 4u > len) break;
        uint32_t off = 0;
        std::memcpy(&off, p + offSlot, sizeof off);
        if (static_cast<size_t>(off) + 16u > len) continue;
        if (std::memcmp(p + off, "SFI0", 4) == 0) {
            uint64_t flags = 0;
            std::memcpy(&flags, p + off + 8, sizeof flags);
            return (flags & 0x40000ull) != 0ull;
        }
    }
    return false;
}

bool WriteMetaIndexForWarm(const std::wstring& pipelineLibPath, uint64_t adapterLuid, uint64_t driverVersion,
                           const std::wstring& registryPath, const std::vector<BundleArtifacts>& artifacts,
                           const std::vector<std::wstring>& shaderDirs, const std::vector<std::wstring>& psDirs,
                           std::wstring& outPath, uint32_t& outEntries, uint32_t& outBlobs,
                           uint64_t& outBytes, std::string& outErr) {
    outEntries = 0;
    outBlobs = 0;
    outBytes = 0;
    outErr.clear();
    outPath = mh::meta_index::DefaultMetaIndexPath(pipelineLibPath);

    mh::registry::RegistryTable table;
    const bool hasReg = !registryPath.empty() && table.LoadFromFile(registryPath.c_str());

    const auto msMap = IndexShaderSidecarsBySuffix(shaderDirs, {L".ms.dxil", L".ms.cso"});
    const auto asMap = IndexShaderSidecarsBySuffix(shaderDirs, {L".as.dxil", L".as.cso"});
    const auto psMap = IndexPsSidecars(psDirs);

    mh::meta_index::MetaIndexBuilder builder;
    for (const BundleArtifacts& a : artifacts) {
        if (a.meta.layout_hash == 0 || a.dir.empty()) continue;
        std::vector<uint8_t> gfxState;
        if (!ReadAllBytes(JoinPathW(a.dir, L"gfx_state.bin"), gfxState)) continue;
        if (gfxState.empty() || (gfxState.size() & 7u) != 0u) continue;

        auto msIt = msMap.find(a.meta.dxil_ms_hash);
        if (msIt == msMap.end() || msIt->second.empty()) continue;
        const std::vector<uint8_t>& msBytes = msIt->second;

        const std::vector<uint8_t>* psPtr = nullptr;
        if (a.meta.dxil_ps_hash != 0) {
            auto psIt = psMap.find(a.meta.dxil_ps_hash);
            if (psIt == psMap.end() || psIt->second.empty()) continue;
            psPtr = &psIt->second;
        }
        const std::vector<uint8_t>* asPtr = nullptr;
        if (a.meta.dxil_as_hash != 0) {
            auto asIt = asMap.find(a.meta.dxil_as_hash);
            if (asIt == asMap.end() || asIt->second.empty()) continue;
            asPtr = &asIt->second;
        }

        const uint64_t msFast = mh::meta_index::FastHash64(msBytes.data(), msBytes.size());
        const uint64_t psFast = psPtr ? mh::meta_index::FastHash64(psPtr->data(), psPtr->size()) : 0ull;
        const uint64_t asFast = asPtr ? mh::meta_index::FastHash64(asPtr->data(), asPtr->size()) : 0ull;
        const uint64_t gfxStateFast = mh::meta_index::FastHash64(gfxState.data(), gfxState.size());
        const uint64_t streamHash64 = mh::meta_index::ComputeStreamFastHash(
            asFast, msFast, psFast, a.meta.root_sig_hash, gfxStateFast, 0u);
        const uint64_t gfxAuxHash = mh::pso_cache::ComputeGfxAuxHash(
            gfxState.data(), gfxState.size(), psPtr ? psPtr->data() : nullptr, psPtr ? psPtr->size() : 0u);

        mh::meta_index::MetaIndexEntry entry{};
        entry.stream_hash64 = streamHash64;
        entry.ms_fast_hash = msFast;
        entry.ps_fast_hash = psFast;
        entry.as_fast_hash = asFast;
        entry.gfx_state_fast_hash = gfxStateFast;
        entry.root_sig_hash64 = a.meta.root_sig_hash;
        entry.ms_len = static_cast<uint32_t>(msBytes.size());
        entry.ps_len = psPtr ? static_cast<uint32_t>(psPtr->size()) : 0u;
        entry.as_len = asPtr ? static_cast<uint32_t>(asPtr->size()) : 0u;
        entry.gfx_state_len = static_cast<uint32_t>(gfxState.size());
        entry.layout_hash = a.meta.layout_hash;
        entry.mesh_group_id = a.meta.mesh_group_id;
        entry.ms_hash64 = a.meta.dxil_ms_hash;
        entry.ps_hash64 = a.meta.dxil_ps_hash;
        entry.as_hash64 = a.meta.dxil_as_hash;
        entry.gfx_aux_hash = gfxAuxHash;
        entry.bundle_crc32 = a.meta.bundle_crc32;
        entry.output_topology = 3u;

        if (hasReg) {
            const mh::registry::Resolution r = table.Resolve(a.meta.layout_hash);
            if (r.rejected) continue;
            if (r.found && r.entry) {
                entry.flags |= mh::meta_index::entry_flags::kHasRegistryEntry;
                if (r.useFastPath) entry.flags |= mh::meta_index::entry_flags::kUseFastPath;
                entry.entry_index_size = r.entry->geometry.index_size;
                entry.entry_uvi_size = r.entry->geometry.unique_vertex_index_size;
                entry.output_topology = r.entry->geometry.output_topology;
                entry.mesh_group_id = r.entry->identity.mesh_group_id;
            }
        }
        if (asPtr) entry.flags |= mh::meta_index::entry_flags::kHasAs;
        if (entry.output_topology == 2u) entry.flags |= mh::meta_index::entry_flags::kIsLine;
        if (DxbcNeedsNative16Sfi0(msBytes.data(), msBytes.size())) {
            entry.flags |= mh::meta_index::entry_flags::kMsNeedsLower16;
        }
        if (psPtr && DxbcNeedsNative16Sfi0(psPtr->data(), psPtr->size())) {
            entry.flags |= mh::meta_index::entry_flags::kPsNeedsNative16;
        }

        const bool fastAvail = (a.meta.fast.flags & mh::dxil::kVariantFlagAvailable) != 0u &&
                               !a.fastCs.empty() && !a.fastVs.empty();
        if (fastAvail) {
            entry.flags |= mh::meta_index::entry_flags::kFastAvailable;
            if ((a.meta.fast.flags & mh::dxil::kVariantFlagCompacted) != 0u) {
                entry.flags |= mh::meta_index::entry_flags::kFastCompacted;
            }
            if ((a.meta.fast.flags & mh::dxil::kVariantFlagIndexR16) != 0u) {
                entry.flags |= mh::meta_index::entry_flags::kFastIndexR16;
            }
            if (!builder.InternBlob(a.fastCs.data(), a.fastCs.size(), entry.fast_cs_blob_idx,
                                    entry.fast_cs_crc32, &outErr) ||
                !builder.InternBlob(a.fastVs.data(), a.fastVs.size(), entry.fast_vs_blob_idx,
                                    entry.fast_vs_crc32, &outErr)) {
                return false;
            }
        }
        if (!a.asCs.empty()) {
            if (!builder.InternBlob(a.asCs.data(), a.asCs.size(), entry.as_cs_blob_idx,
                                    entry.as_cs_crc32, &outErr)) {
                return false;
            }
        }
        const bool fbAvail = (a.meta.fallback.flags & mh::dxil::kVariantFlagAvailable) != 0u &&
                             !a.fallbackCs.empty() && !a.fallbackVs.empty();
        if (fbAvail) entry.flags |= mh::meta_index::entry_flags::kFallbackAvailable;
        if ((a.meta.fallback.flags & mh::dxil::kVariantFlagPackedAttr) != 0u) {
            entry.flags |= mh::meta_index::entry_flags::kFallbackPackedAttr;
        }
        if (mh::dxil::Tier0VsMeta(a.meta) && !a.tier0Vs.empty()) {
            if (!builder.InternBlob(a.tier0Vs.data(), a.tier0Vs.size(), entry.tier0_vs_blob_idx,
                                    entry.tier0_vs_crc32, &outErr)) {
                return false;
            }
            entry.flags |= mh::meta_index::entry_flags::kTier0Available;
        }
        entry.fast_max_prims = a.meta.fast.max_prims;
        entry.fast_max_groups = a.meta.fast.max_groups;
        entry.fast_idx_region = a.meta.fast.idx_region;
        entry.fb_max_prims = a.meta.fallback.max_prims;
        entry.fb_max_groups = a.meta.fallback.max_groups;
        entry.fb_idx_region = a.meta.fallback.idx_region;
        entry.fb_max_verts = a.meta.fallback.max_verts;
        entry.fb_vertex_bytes = a.meta.fallback.vertex_bytes;
        entry.reserved_tail = 0u;

        if (!builder.PushEntry(entry, &outErr)) return false;
    }

    if (builder.EntryCount() == 0) {
        outErr = "no indexable entries (missing shader sidecars or gfx_state.bin)";
        return false;
    }
    size_t writtenBytes = 0;
    if (!builder.SaveFile(outPath, adapterLuid, driverVersion, mh::registry::kConvertAbiCurrent,
                          &writtenBytes, &outErr)) {
        return false;
    }
    outEntries = static_cast<uint32_t>(builder.EntryCount());
    outBlobs = static_cast<uint32_t>(builder.BlobCount());
    outBytes = static_cast<uint64_t>(writtenBytes);
    return true;
}

std::vector<std::wstring> RsSearchDirs(const WarmerOptions& opts, const std::wstring& registryPath,
                                       const std::wstring& logDir, const std::wstring& cacheRoot,
                                       const std::wstring& exeDir, const std::wstring& cwd) {
    std::vector<std::wstring> explicitDirs;
    if (!opts.rsDir.empty()) explicitDirs.push_back(opts.rsDir);
    return DedupDirs(BuildSidecarDirCandidates(SidecarDirKind::RootSignature, explicitDirs, registryPath,
                                               cacheRoot, logDir, exeDir, cwd));
}

bool LoadRsSidecar(const std::vector<std::wstring>& dirs, const std::string& hash16, const wchar_t* suffix,
                   std::vector<uint8_t>& out) {
    const std::wstring name = std::wstring(hash16.begin(), hash16.end()) + L"." + suffix + L".bin";
    for (const std::wstring& dir : dirs) {
        if (ReadAllBytes(JoinPathW(dir, name), out) && !out.empty()) return true;
        // Tolerar que --rs-dir apunte al workspace que contiene rs\.
        if (ReadAllBytes(JoinPathW(JoinPathW(dir, L"rs"), name), out) && !out.empty()) return true;
    }
    out.clear();
    return false;
}

struct BundleRs {
    ID3D12RootSignature* gfx = nullptr;
    ID3D12RootSignature* compute = nullptr;
    std::string gfxSource = "minimal";
    std::string computeSource = "minimal";
};

// ---------------------------------------------------------------------------
// Commit de cache del driver (patron warm.cpp)
// ---------------------------------------------------------------------------
std::string CommitDriverCache(ID3D12Device6* dev6, int timeoutMs) {
    if (!dev6) return "unsupported";
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done) return "event_failed";
    BOOL further = FALSE;
    HRESULT hr = E_FAIL;
    try {
        hr = dev6->SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE_ALLOWED,
                                               D3D12_MEASUREMENTS_ACTION_COMMIT_RESULTS, done, &further);
    } catch (...) {
        hr = E_FAIL;
    }
    std::string status;
    if (FAILED(hr)) {
        status = "failed";
    } else {
        const DWORD w = WaitForSingleObject(done, timeoutMs < 0 ? 0u : static_cast<DWORD>(timeoutMs));
        if (w == WAIT_OBJECT_0) status = "ok";
        else if (w == WAIT_TIMEOUT) status = "timeout";
        else status = "wait_failed";
    }
    CloseHandle(done);
    return status;
}

}  // namespace

// ---------------------------------------------------------------------------
// Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): normalizacion de flags de
// root signature mediante el deserializador/serializador reales de D3D12.
// ---------------------------------------------------------------------------
std::optional<std::vector<uint8_t>> RewriteRootSignatureFlags(
    const std::vector<uint8_t>& blob, const std::function<uint32_t(uint32_t)>& mapFlags, std::string& err) {
    err.clear();
    if (blob.size() < 16) {
        err = "root signature blob too small";
        return std::nullopt;
    }
    if (!mapFlags) {
        err = "map_flags empty";
        return std::nullopt;
    }
    const D3D12RealApi& api = RealD3D12();
    if (!api.createVersionedRsDeserializer) {
        err = "D3D12CreateVersionedRootSignatureDeserializer unavailable";
        return std::nullopt;
    }
    if (!api.serializeVrs) {
        err = "D3D12SerializeVersionedRootSignature unavailable";
        return std::nullopt;
    }
    Com<ID3D12VersionedRootSignatureDeserializer> des;
    const HRESULT dhr = api.createVersionedRsDeserializer(
        blob.data(), blob.size(), __uuidof(ID3D12VersionedRootSignatureDeserializer),
        reinterpret_cast<void**>(des.Put()));
    if (FAILED(dhr) || !des) {
        err = "D3D12CreateVersionedRootSignatureDeserializer failed hr=" + HrHex(dhr);
        return std::nullopt;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
    const HRESULT ghr = des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
    if (FAILED(ghr) || !vd) {
        err = "GetRootSignatureDescAtVersion failed hr=" + HrHex(ghr);
        return std::nullopt;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC outVd{};
    outVd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    outVd.Desc_1_1 = d;
    outVd.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(mapFlags(static_cast<uint32_t>(d.Flags)));
    Com<ID3DBlob> outBlob;
    Com<ID3DBlob> errBlob;
    const HRESULT shr =
        api.serializeVrs(&outVd, outBlob.Put(), errBlob.Put());
    std::string errText;
    if (errBlob && errBlob->GetBufferPointer() && errBlob->GetBufferSize() > 0) {
        const char* p = static_cast<const char*>(errBlob->GetBufferPointer());
        errText.assign(p, static_cast<size_t>(errBlob->GetBufferSize()));
        while (!errText.empty() && errText.back() == '\0') errText.pop_back();
    }
    if (FAILED(shr) || !outBlob) {
        err = "D3D12SerializeVersionedRootSignature(rewrite flags) hr=" + HrHex(shr);
        if (!errText.empty()) {
            err += ' ';
            err += errText;
        }
        return std::nullopt;
    }
    const uint8_t* p = static_cast<const uint8_t*>(outBlob->GetBufferPointer());
    const SIZE_T n = outBlob->GetBufferSize();
    if (!p || n == 0) {
        err = "rewritten root signature blob is empty";
        return std::nullopt;
    }
    return std::vector<uint8_t>(p, p + n);
}

std::optional<std::vector<uint8_t>> NormalizeGfxRootSignatureBlob(const std::vector<uint8_t>& blob,
                                                                   std::string& err) {
    return RewriteRootSignatureFlags(
        blob, [](uint32_t f) { return GfxRootSignatureFlags(f); }, err);
}

// ===========================================================================
// --emit-sample-rs
// ===========================================================================
bool EmitSampleRootSignatures(const std::wstring& dir, std::string& outJson, std::string& err) {
    try {
        err.clear();
        std::vector<D3D12_ROOT_PARAMETER1> origParams = MakeSampleBaseParams();
        std::vector<uint8_t> origBlob, gfxBlob, computeBlob;
        const uint32_t origFlags = 0u;
        if (!SerializeRs(origParams, static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(origFlags), origBlob, err))
            return false;
        std::vector<D3D12_ROOT_PARAMETER1> variantParams = origParams;
        AppendEmuParams(variantParams);
        // v0.10.6 Bloque 3: gfx limpia DENY_* y fuerza ALLOW_INPUT_ASSEMBLER
        // (orig NONE -> 0x1); compute conserva solo heap flags (0).
        const uint32_t gfxFlags = GfxRootSignatureFlags(origFlags);
        const uint32_t compFlags = 0u;
        if (!SerializeRs(variantParams, static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(gfxFlags), gfxBlob, err))
            return false;
        if (!SerializeRs(variantParams, static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(compFlags), computeBlob, err))
            return false;

        const uint64_t hash64 = mh::Sha256First8Le(origBlob.data(), origBlob.size());
        const std::string hash16 = FormatHex16(hash64);
        const std::string hashFull = mh::Sha256Hex(origBlob.data(), origBlob.size());
        const std::wstring rsDir = JoinPathW(dir, L"rs");
        EnsureDir(rsDir);
        const std::wstring origPath = JoinPathW(rsDir, std::wstring(hash16.begin(), hash16.end()) + L".orig.bin");
        const std::wstring gfxPath = JoinPathW(rsDir, std::wstring(hash16.begin(), hash16.end()) + L".gfx.bin");
        const std::wstring compPath = JoinPathW(rsDir, std::wstring(hash16.begin(), hash16.end()) + L".compute.bin");
        if (!WriteAllBytes(origPath, origBlob.data(), origBlob.size()) ||
            !WriteAllBytes(gfxPath, gfxBlob.data(), gfxBlob.size()) ||
            !WriteAllBytes(compPath, computeBlob.data(), computeBlob.size())) {
            err = "failed to write root signature sidecar files";
            return false;
        }
        outJson.clear();
        outJson += "{\"event\":\"emit_sample_rs\",\"dir\":";
        outJson += JsonEscape(WideToUtf8(dir));
        outJson += ",\"rs_dir\":";
        outJson += JsonEscape(WideToUtf8(rsDir));
        outJson += ",\"root_sig_hash\":";
        outJson += JsonEscape(hashFull);
        outJson += ",\"root_sig_hash16\":";
        outJson += JsonEscape(hash16);
        outJson += ",\"orig\":";
        outJson += JsonEscape(WideToUtf8(origPath));
        outJson += ",\"gfx\":";
        outJson += JsonEscape(WideToUtf8(gfxPath));
        outJson += ",\"compute\":";
        outJson += JsonEscape(WideToUtf8(compPath));
        outJson += ",\"orig_size\":" + std::to_string(origBlob.size());
        outJson += ",\"gfx_size\":" + std::to_string(gfxBlob.size());
        outJson += ",\"compute_size\":" + std::to_string(computeBlob.size());
        outJson += "}\n";
        return true;
    } catch (...) {
        err = "exception in EmitSampleRootSignatures";
        return false;
    }
}

// ===========================================================================
// Warm D3D12
// ===========================================================================
D3DWarmResult RunD3D12Warm(const WarmerOptions& opts, const std::wstring& registryPath,
                           const std::wstring& logDir, const std::wstring& cacheRoot, const std::wstring& exeDir,
                           const std::wstring& cwd, const std::vector<PlannedJob>& jobs,
                           const std::vector<BundleArtifacts>& artifacts, int threads) {
    D3DWarmResult res;
    res.adapter = "unknown";
    res.commitStatus = "not_run";
    // Orden de liberacion seguro: PSOs -> RS -> device. DeviceInfo se declara
    // fuera del try para que una excepcion no destruya el device antes de que
    // el catch libere PSOs/RS; cada retencion en los vectores es exception-safe
    // (si push_back lanza se libera el objeto local).
    DeviceInfo devInfo;
    std::vector<ID3D12PipelineState*> createdPsos;
    std::mutex createdMu;
    std::vector<ID3D12RootSignature*> createdRs;
    Com<ID3D12PipelineLibrary1> pipeLib;
    std::mutex pipeLibMu;
    uint32_t pipeLibStored = 0;
    auto releaseAll = [&]() noexcept {
        pipeLib.Reset();
        for (ID3D12PipelineState* p : createdPsos) {
            if (p) p->Release();
        }
        createdPsos.clear();
        for (ID3D12RootSignature* r : createdRs) {
            if (r) r->Release();
        }
        createdRs.clear();
        devInfo.dev6.Reset();
        devInfo.dev2.Reset();
        devInfo.dev.Reset();
    };
    try {
        DebugCapture debug;
        std::mutex debugMsgsMu;
        std::string derr;
        if (!CreateHiddenDevice(opts, devInfo, debug, derr)) {
            res.fatal = true;
            res.fatalError = derr;
            res.sdkStatus = GetAgilitySdkStatus().status;
            QueryLoadedD3D12Core(res.d3d12CorePath, res.d3d12CoreVersion);
            res.debugRequested = debug.requested;
            res.debugLayerAvailable = debug.layerAvailable;
            res.debugStatus = debug.status;
            return res;
        }
        res.adapter = devInfo.adapter;
        res.sdkStatus = GetAgilitySdkStatus().status;
        QueryLoadedD3D12Core(res.d3d12CorePath, res.d3d12CoreVersion);
        res.debugRequested = debug.requested;
        res.debugLayerAvailable = debug.layerAvailable;
        res.debugStatus = debug.status;

        auto recordFailureDebug = [&](const std::string& context) {
            try {
                std::vector<std::string> msgs;
                CaptureDebugMessages(debug, context.c_str(), true, &msgs);
                if (msgs.empty()) return;
                LogDebugMessages(msgs);
                std::lock_guard<std::mutex> lk(debugMsgsMu);
                res.debugMessages.insert(res.debugMessages.end(), msgs.begin(), msgs.end());
            } catch (...) {
            }
        };

        // Identidad para pso_cache.bin (adapter_luid + driver_version). No fatal
        // si falla: el warm continua sin cache de blobs.
        {
            std::string idErr;
            res.identityOk = mh::pso_cache::QueryPsoCacheIdentity(
                devInfo.dev.Get(), res.adapterLuid, res.driverVersion, &idErr);
            res.identityError = res.identityOk ? std::string() : idErr;
        }
        // Hito 7 Fase 2: crear ID3D12PipelineLibrary1 vacia para serializar
        // cache/pipeline_lib.bin (fallback limpio a pso_cache.bin v2 si falla).
        if (res.identityOk) {
            Com<ID3D12Device1> dev1;
            if (SUCCEEDED(devInfo.dev->QueryInterface(IID_PPV_ARGS(dev1.Put()))) && dev1) {
                const HRESULT lhr = dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(pipeLib.Put()));
                if (FAILED(lhr)) {
                    pipeLib.Reset();
                    res.pipelineLibError = "create_pipeline_library_failed_" + HrHex(lhr);
                }
            } else {
                res.pipelineLibError = "no_id3d12device1";
            }
        }

        // Root signatures minimas (4 params emu space999).
        std::vector<uint8_t> minimalBlob;
        std::string rerr;
        if (!SerializeMinimalRs(minimalBlob, rerr)) {
            res.fatal = true;
            res.fatalError = "minimal root signature: " + rerr;
            devInfo.dev6.Reset();
            devInfo.dev2.Reset();
            devInfo.dev.Reset();
            return res;
        }
        ID3D12RootSignature* minimalRs = nullptr;
        HRESULT mhr = devInfo.dev->CreateRootSignature(0, minimalBlob.data(), minimalBlob.size(),
                                                       IID_PPV_ARGS(&minimalRs));
        if (FAILED(mhr) || !minimalRs) {
            if (minimalRs) minimalRs->Release();
            res.fatal = true;
            res.fatalError = "CreateRootSignature(minimal) failed hr=" + HrHex(mhr);
            devInfo.dev6.Reset();
            devInfo.dev2.Reset();
            devInfo.dev.Reset();
            return res;
        }
        try {
            createdRs.push_back(minimalRs);
        } catch (...) {
            minimalRs->Release();
            res.fatal = true;
            res.fatalError = "out of memory retaining minimal root signature";
            devInfo.dev6.Reset();
            devInfo.dev2.Reset();
            devInfo.dev.Reset();
            return res;
        }

        const std::vector<std::wstring> rsDirs = RsSearchDirs(opts, registryPath, logDir, cacheRoot, exeDir, cwd);
        std::vector<BundleRs> bundleRs(artifacts.size());
        for (size_t i = 0; i < artifacts.size(); ++i) {
            const uint64_t rh = artifacts[i].meta.root_sig_hash;
            if (rh != 0) {
                const std::string hash16 = FormatHex16(rh);
                std::vector<uint8_t> blob;
                if (LoadRsSidecar(rsDirs, hash16, L"compute", blob)) {
                    ID3D12RootSignature* rs = nullptr;
                    const HRESULT hr = devInfo.dev->CreateRootSignature(0, blob.data(), blob.size(),
                                                                       IID_PPV_ARGS(&rs));
                    if (SUCCEEDED(hr) && rs) {
                        try {
                            createdRs.push_back(rs);
                            bundleRs[i].compute = rs;
                            bundleRs[i].computeSource = "sidecar";
                        } catch (...) {
                            rs->Release();
                        }
                    } else if (rs) {
                        rs->Release();
                    }
                }
                blob.clear();
                if (LoadRsSidecar(rsDirs, hash16, L"gfx", blob)) {
                    std::string nerr;
                    auto normalized = NormalizeGfxRootSignatureBlob(blob, nerr);
                    std::vector<uint8_t> normalizedBlob;
                    const std::vector<uint8_t>* blobToUse = &blob;
                    std::string source = "sidecar";
                    if (normalized && !normalized->empty()) {
                        normalizedBlob = std::move(*normalized);
                        blobToUse = &normalizedBlob;
                        source = "sidecar_flags_normalized";
                    }
                    ID3D12RootSignature* rs = nullptr;
                    HRESULT hr = devInfo.dev->CreateRootSignature(0, blobToUse->data(), blobToUse->size(),
                                                                  IID_PPV_ARGS(&rs));
                    if (FAILED(hr) || !rs) {
                        if (rs) {
                            rs->Release();
                            rs = nullptr;
                        }
                        if (source != "sidecar") {
                            // Fallback al sidecar raw si la variante normalizada
                            // es rechazada por el driver.
                            hr = devInfo.dev->CreateRootSignature(0, blob.data(), blob.size(),
                                                                  IID_PPV_ARGS(&rs));
                            if (SUCCEEDED(hr) && rs) {
                                source = "sidecar";
                            } else if (rs) {
                                rs->Release();
                                rs = nullptr;
                            }
                        }
                    }
                    if (SUCCEEDED(hr) && rs) {
                        try {
                            createdRs.push_back(rs);
                            bundleRs[i].gfx = rs;
                            bundleRs[i].gfxSource = source;
                        } catch (...) {
                            rs->Release();
                        }
                    }
                }
            }
            if (!bundleRs[i].compute) bundleRs[i].compute = minimalRs;
            if (!bundleRs[i].gfx) bundleRs[i].gfx = minimalRs;
        }

        // Indice de PS sidecars (matching por SHA-256[:8] LE = dxil_ps_hash).
        std::vector<std::wstring> explicitPsDirs;
        if (!opts.psDir.empty()) explicitPsDirs.push_back(opts.psDir);
        if (!opts.shadersDir.empty()) explicitPsDirs.push_back(opts.shadersDir);
        const std::vector<std::wstring> psDirs = BuildSidecarDirCandidates(
            SidecarDirKind::Shaders, explicitPsDirs, registryPath, cacheRoot, logDir, exeDir, cwd);
        const auto psMap = IndexPsSidecars(psDirs);

        std::mutex cachedMu;
        std::vector<CachedPsoBlobResult> cached;
        auto collectBlob = [&](ID3D12PipelineState* pso, uint32_t stage, uint64_t layoutHash,
                               uint32_t bundleCrc32, uint64_t auxHash) {
            try {
                if (!pso) return;
                if (pipeLib) {
                    const std::wstring key =
                        mh::pipeline_lib::MakePipelineKey(layoutHash, stage, bundleCrc32, auxHash);
                    std::lock_guard<std::mutex> plk(pipeLibMu);
                    if (SUCCEEDED(pipeLib->StorePipeline(key.c_str(), pso))) {
                        ++pipeLibStored;
                    }
                }
                Com<ID3DBlob> cb;
                const HRESULT ghr = pso->GetCachedBlob(cb.Put());
                if (FAILED(ghr) || !cb) return;
                const SIZE_T sz = cb->GetBufferSize();
                const void* ptr = cb->GetBufferPointer();
                if (sz == 0 || !ptr) return;
                CachedPsoBlobResult r;
                r.stage = stage;
                r.layoutHash = layoutHash;
                r.bundleCrc32 = bundleCrc32;
                r.auxHash = auxHash;
                const uint8_t* b = static_cast<const uint8_t*>(ptr);
                r.blob.assign(b, b + static_cast<size_t>(sz));
                std::lock_guard<std::mutex> lk(cachedMu);
                cached.push_back(std::move(r));
            } catch (...) {
                // La recogida de blobs nunca debe tumbar el warm.
            }
        };

        res.outcomes = RunJobsParallel(
            jobs, threads,
            [&](const PlannedJob& job) -> JobOutcome {
                JobOutcome o;
                o.psSource = "none";
                o.rootSigSource = "minimal";
                if (job.bundleIndex >= artifacts.size()) {
                    o.ok = false;
                    o.hresult = static_cast<int32_t>(E_INVALIDARG);
                    o.reason = "bad_bundle_index";
                    return o;
                }
                const BundleArtifacts& a = artifacts[job.bundleIndex];
                const BundleRs& brs = bundleRs[job.bundleIndex];
                const std::vector<uint8_t>* bytecode = nullptr;
                switch (job.stage) {
                    case JobStage::CsFast: bytecode = &a.fastCs; break;
                    case JobStage::CsFallback: bytecode = &a.fallbackCs; break;
                    case JobStage::VsFast: bytecode = &a.fastVs; break;
                    case JobStage::VsFallback: bytecode = &a.fallbackVs; break;
                    case JobStage::AsCs: bytecode = &a.asCs; break;
                    case JobStage::VsTier0: bytecode = &a.tier0Vs; break;
                }
                if (!bytecode || bytecode->empty()) {
                    o.ok = false;
                    o.hresult = static_cast<int32_t>(E_INVALIDARG);
                    o.reason = "missing_artifact";
                    return o;
                }
                if (IsGraphicsStage(job.stage)) {
                    o.rootSigSource = brs.gfxSource;
                    ID3D12RootSignature* rs = brs.gfx;
                    const std::vector<uint8_t>* ps = nullptr;
                    if (a.meta.dxil_ps_hash != 0) {
                        auto it = psMap.find(a.meta.dxil_ps_hash);
                        if (it != psMap.end() && !it->second.empty()) {
                            ps = &it->second;
                            o.psSource = "sidecar";
                        }
                    }
                    if (!devInfo.dev2) {
                        o.ok = false;
                        o.hresult = static_cast<int32_t>(E_NOINTERFACE);
                        o.reason = "no_id3d12device2";
                        return o;
                    }
                    ID3D12PipelineState* pso = nullptr;
                    bool usedExactGfxState = false;
                    uint64_t gfxAuxHash = 0;
                    if (!a.dir.empty()) {
                        std::vector<uint8_t> gfxState;
                        const std::wstring statePath = JoinPathW(a.dir, L"gfx_state.bin");
                        const bool psReady = (a.meta.dxil_ps_hash == 0) || (ps != nullptr && !ps->empty());
                        if (psReady && ReadAllBytes(statePath, gfxState) && !gfxState.empty() &&
                            (gfxState.size() & 7u) == 0u) {
                            // v0.10.6 (paridad Rust): mismo stream saneado/orden
                            // que los PSO gfx convertidos de mh-emu; gfxAuxHash
                            // se sigue calculando sobre el gfx_state raw.
                            std::vector<uint8_t> sanitizedState;
                            const std::vector<uint8_t>* stateBytes = &gfxState;
                            if (auto s = SanitizeGfxStateFlagsBytes(gfxState);
                                s && !s->empty() && (s->size() & 7u) == 0u) {
                                sanitizedState = std::move(*s);
                                stateBytes = &sanitizedState;
                            }
                            std::vector<char> exactStream(
                                reinterpret_cast<const char*>(stateBytes->data()),
                                reinterpret_cast<const char*>(stateBytes->data()) + stateBytes->size());
                            AppendEmptyInputLayout(exactStream);
                            AppendSubobj(exactStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
                            if (ps && !ps->empty()) {
                                D3D12_SHADER_BYTECODE psDesc{};
                                psDesc.pShaderBytecode = ps->data();
                                psDesc.BytecodeLength = ps->size();
                                AppendSubobj(exactStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psDesc);
                            }
                            D3D12_SHADER_BYTECODE vsDesc{};
                            vsDesc.pShaderBytecode = bytecode->data();
                            vsDesc.BytecodeLength = bytecode->size();
                            AppendSubobj(exactStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsDesc);
                            AppendSubobj(exactStream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                                         D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
                            D3D12_PIPELINE_STATE_STREAM_DESC esd = MakeStreamDesc(exactStream);
                            const HRESULT ehr = devInfo.dev2->CreatePipelineState(&esd, IID_PPV_ARGS(&pso));
                            if (SUCCEEDED(ehr) && pso) {
                                usedExactGfxState = true;
                                gfxAuxHash = mh::pso_cache::ComputeGfxAuxHash(
                                    gfxState.data(), gfxState.size(),
                                    ps && !ps->empty() ? ps->data() : nullptr,
                                    ps && !ps->empty() ? ps->size() : 0);
                                o.ok = true;
                                o.hresult = 0;
                                o.reason = "ok_gfx_state";
                            } else if (pso) {
                                pso->Release();
                                pso = nullptr;
                            }
                        }
                    }
                    if (!usedExactGfxState) {
                        std::vector<char> stream;
                        BuildGfxStream(stream, rs, *bytecode, ps, /*minimal=*/false);
                        D3D12_PIPELINE_STATE_STREAM_DESC sd = MakeStreamDesc(stream);
                        HRESULT hr = devInfo.dev2->CreatePipelineState(&sd, IID_PPV_ARGS(&pso));
                        if (SUCCEEDED(hr) && pso) {
                            o.ok = true;
                            o.hresult = 0;
                            o.reason = "ok";
                        } else {
                            if (pso) {
                                pso->Release();
                                pso = nullptr;
                            }
                            HRESULT hrRetry = E_FAIL;
                            if (hr == E_INVALIDARG) {
                                std::vector<char> minimalStream;
                                // El stream minimo es VS + ROOT_SIGNATURE + PRIMITIVE_TOPOLOGY
                                // SIN PS: el reporte/fallo debe reflejar ps_source="none".
                                BuildGfxStream(minimalStream, rs, *bytecode, nullptr, /*minimal=*/true);
                                D3D12_PIPELINE_STATE_STREAM_DESC msd = MakeStreamDesc(minimalStream);
                                hrRetry = devInfo.dev2->CreatePipelineState(&msd, IID_PPV_ARGS(&pso));
                                o.minimalRetry = true;
                                o.psSource = "none";
                                if (SUCCEEDED(hrRetry) && pso) {
                                    o.ok = true;
                                    o.hresult = 0;
                                    o.reason = "ok_minimal_stream";
                                } else {
                                    if (pso) {
                                        pso->Release();
                                        pso = nullptr;
                                    }
                                    o.ok = false;
                                    o.hresult = static_cast<int32_t>(hrRetry);
                                    o.reason = "create_gfx_pso_failed_minimal_retry";
                                }
                            } else {
                                o.ok = false;
                                o.hresult = static_cast<int32_t>(hr);
                                o.reason = "create_gfx_pso_failed";
                            }
                        }
                    }
                    if (o.ok && pso) {
                        bool retained = false;
                        try {
                            {
                                std::lock_guard<std::mutex> lk(createdMu);
                                createdPsos.push_back(pso);
                            }
                            retained = true;
                        } catch (...) {
                            pso->Release();
                            pso = nullptr;
                            o.ok = false;
                            o.hresult = static_cast<int32_t>(E_OUTOFMEMORY);
                            o.reason = "retain_pso_failed";
                        }
                        // Hito 6.1: solo persistir blobs GFX cuando se reprodujo
                        // el gfx_state.bin exacto del juego/proxy; el stream
                        // sintetico/minimo no se persiste para evitar rechazos.
                        if (retained && usedExactGfxState) {
                            collectBlob(pso, PsoStageForJob(job.stage), job.layoutHash, a.meta.bundle_crc32,
                                        gfxAuxHash);
                        }
                    }
                    if (!o.ok) {
                        recordFailureDebug(std::string("stage=") + StageName(job.stage) + " reason=" + o.reason);
                    }
                    return o;
                }
                // Compute PSO.
                o.rootSigSource = brs.computeSource;
                ID3D12PipelineState* pso = nullptr;
                D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                cd.pRootSignature = brs.compute;
                cd.CS.pShaderBytecode = bytecode->data();
                cd.CS.BytecodeLength = bytecode->size();
                const HRESULT hr = devInfo.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
                if (SUCCEEDED(hr) && pso) {
                    o.ok = true;
                    o.hresult = 0;
                    o.reason = "ok";
                    bool retained = false;
                    try {
                        {
                            std::lock_guard<std::mutex> lk(createdMu);
                            createdPsos.push_back(pso);
                        }
                        retained = true;
                    } catch (...) {
                        pso->Release();
                        pso = nullptr;
                        o.ok = false;
                        o.hresult = static_cast<int32_t>(E_OUTOFMEMORY);
                        o.reason = "retain_pso_failed";
                    }
                    if (retained) {
                        // Solo jobs COMPUTE: CsFast -> stage 0, CsFallback -> stage 1,
                        // aux_hash = 0 para CS.
                        collectBlob(pso, PsoStageForJob(job.stage), job.layoutHash, a.meta.bundle_crc32, 0);
                    }
                } else {
                    if (pso) pso->Release();
                    o.ok = false;
                    o.hresult = static_cast<int32_t>(hr);
                    o.reason = "create_compute_pso_failed";
                    recordFailureDebug(std::string("stage=") + StageName(job.stage) + " reason=" + o.reason +
                                       " hr=" + HrHex(hr));
                }
                return o;
            },
            &res.schedulerTimeMs);

        {
            std::vector<std::string> remaining;
            if (debug.infoQueue) CaptureDebugMessages(debug, nullptr, false, &remaining);
            if (!remaining.empty()) {
                std::lock_guard<std::mutex> lk(debugMsgsMu);
                res.debugMessages.insert(res.debugMessages.end(), remaining.begin(), remaining.end());
            }
            res.debugRequested = debug.requested;
            res.debugLayerAvailable = debug.layerAvailable;
            res.debugStatus = debug.status;
            res.infoQueueErrors = debug.errors;
            res.infoQueueWarnings = debug.warnings;
            res.infoQueueMessages = debug.messages;
        }

        res.commitStatus = CommitDriverCache(devInfo.dev6.Get(), opts.commitTimeoutMs);

        // Persistencia pso_cache.bin: solo si identityOk y hay blobs COMPUTE
        // (CsFast/CsFallback; 2 entradas por bundle FAST+FALLBACK).
        const std::wstring psoCachePath =
            opts.psoCache.empty() ? mh::pso_cache::DefaultPsoCachePath(cacheRoot) : opts.psoCache;
        res.psoCachePath = psoCachePath;
        res.cachedBlobs = std::move(cached);
        if (!res.identityOk) {
            res.psoCacheWritten = false;
            res.psoCacheEntries = 0;
            res.psoCacheError =
                res.identityError.empty() ? std::string("identity_unavailable") : res.identityError;
        } else if (!res.cachedBlobs.empty()) {
            try {
                // Orden determinista antes de fusionar (ultimo gana por clave).
                std::sort(res.cachedBlobs.begin(), res.cachedBlobs.end(),
                          [](const CachedPsoBlobResult& a, const CachedPsoBlobResult& b) {
                              if (a.layoutHash != b.layoutHash) return a.layoutHash < b.layoutHash;
                              if (a.stage != b.stage) return a.stage < b.stage;
                              if (a.bundleCrc32 != b.bundleCrc32) return a.bundleCrc32 < b.bundleCrc32;
                              return a.auxHash < b.auxHash;
                          });
                using EntryKey = std::tuple<uint64_t, uint32_t, uint32_t, uint64_t>;  // layout,stage,bundle,aux
                using LayoutStageKey = std::tuple<uint64_t, uint32_t>;                 // layout,stage
                std::map<EntryKey, mh::pso_cache::PsoCacheEntry> byKey;
                // Pares (layout_hash, stage) que esta pasada regenera: cualquier
                // entrada previa del mismo par se descarta aunque tenga otro
                // bundle_crc32/aux_hash (p.ej. bundle sanitizado reconvertido a
                // NanFree o gfx_state actualizado). Hito 6.1: persistir CS y GFX (0..3).
                std::set<LayoutStageKey> incomingLayoutStages;
                for (const CachedPsoBlobResult& cb : res.cachedBlobs) {
                    if (!mh::pso_cache::IsValidStage(cb.stage)) continue;
                    incomingLayoutStages.emplace(cb.layoutHash, cb.stage);
                }
                uint64_t oldLuid = 0;
                uint64_t oldDv = 0;
                std::vector<mh::pso_cache::PsoCacheEntry> existing;
                std::string lerr;
                if (mh::pso_cache::LoadPsoCache(psoCachePath, oldLuid, oldDv, existing, &lerr)) {
                    if (oldLuid == res.adapterLuid && oldDv == res.driverVersion) {
                        for (mh::pso_cache::PsoCacheEntry& e : existing) {
                            if (!mh::pso_cache::IsValidStage(e.stage)) continue;
                            // Reemplazo por (layout_hash, stage) regenerado.
                            if (incomingLayoutStages.count(LayoutStageKey{e.layout_hash, e.stage}) != 0) continue;
                            EntryKey k{e.layout_hash, e.stage, e.bundle_crc32, e.aux_hash};
                            byKey.insert_or_assign(k, std::move(e));
                        }
                    }
                }
                for (const CachedPsoBlobResult& cb : res.cachedBlobs) {
                    if (!mh::pso_cache::IsValidStage(cb.stage)) continue;
                    mh::pso_cache::PsoCacheEntry pe;
                    pe.layout_hash = cb.layoutHash;
                    pe.bundle_crc32 = cb.bundleCrc32;
                    pe.stage = cb.stage;
                    pe.aux_hash = cb.auxHash;
                    pe.blob = cb.blob;  // copia: cachedBlobs se conserva en el resultado
                    EntryKey k{pe.layout_hash, pe.stage, pe.bundle_crc32, pe.aux_hash};
                    byKey.insert_or_assign(k, std::move(pe));
                }
                std::vector<mh::pso_cache::PsoCacheEntry> merged;
                merged.reserve(byKey.size());
                for (auto& kv : byKey) merged.push_back(std::move(kv.second));
                const uint32_t entryCount = static_cast<uint32_t>(merged.size());
                std::string serr;
                const bool saved = mh::pso_cache::SavePsoCache(psoCachePath, res.adapterLuid,
                                                               res.driverVersion, std::move(merged), &serr);
                res.psoCacheWritten = saved;
                res.psoCacheEntries = saved ? entryCount : 0u;
                res.psoCacheError = saved ? std::string() : (serr.empty() ? std::string("save_failed") : serr);
            } catch (...) {
                res.psoCacheWritten = false;
                res.psoCacheEntries = 0;
                res.psoCacheError = "exception";
            }
        } else {
            res.psoCacheWritten = false;
            res.psoCacheEntries = 0;
            res.psoCacheError.clear();
        }

        // Hito 7 Fase 2: serializar ID3D12PipelineLibrary1 en pipeline_lib.bin.
        const std::wstring pipeLibPath =
            opts.pipelineLib.empty() ? mh::pipeline_lib::DefaultPipelineLibPath(cacheRoot) : opts.pipelineLib;
        res.pipelineLibPath = pipeLibPath;
        if (res.identityOk && pipeLib && pipeLibStored > 0) {
            try {
                const SIZE_T sz = pipeLib->GetSerializedSize();
                if (sz > 0 && static_cast<uint64_t>(sz) <= mh::pipeline_lib::kMaxBlobBytes) {
                    std::vector<uint8_t> libBlob(static_cast<size_t>(sz));
                    const HRESULT shr = pipeLib->Serialize(libBlob.data(), sz);
                    if (SUCCEEDED(shr)) {
                        std::string serr;
                        const bool saved = mh::pipeline_lib::SavePipelineLibrary(
                            pipeLibPath, res.adapterLuid, res.driverVersion,
                            mh::registry::kConvertAbiCurrent, pipeLibStored,
                            libBlob.data(), libBlob.size(), &serr);
                        res.pipelineLibWritten = saved;
                        res.pipelineLibEntries = saved ? pipeLibStored : 0u;
                        res.pipelineLibBytes = saved ? static_cast<uint64_t>(libBlob.size()) : 0ull;
                        res.pipelineLibError = saved ? std::string() : serr;
                    } else {
                        res.pipelineLibError = "serialize_failed_" + HrHex(shr);
                    }
                } else {
                    res.pipelineLibError = (sz == 0) ? "serialized_size_zero" : "serialized_size_too_large";
                }
            } catch (...) {
                res.pipelineLibError = "exception";
            }
        }

        // Hito 8A: emitir meta_index.bin (MHMI v1) junto a pipeline_lib.bin.
        if (res.identityOk && res.pipelineLibWritten) {
            try {
                std::vector<std::wstring> miShaderDirsIn;
                if (!opts.shadersDir.empty()) miShaderDirsIn.push_back(opts.shadersDir);
                const std::vector<std::wstring> miShaderDirs = BuildSidecarDirCandidates(
                    SidecarDirKind::Shaders, miShaderDirsIn, registryPath, cacheRoot, logDir, exeDir, cwd);
                std::vector<std::wstring> miPsDirsIn;
                if (!opts.psDir.empty()) miPsDirsIn.push_back(opts.psDir);
                if (!opts.shadersDir.empty()) miPsDirsIn.push_back(opts.shadersDir);
                const std::vector<std::wstring> miPsDirs = BuildSidecarDirCandidates(
                    SidecarDirKind::Shaders, miPsDirsIn, registryPath, cacheRoot, logDir, exeDir, cwd);
                res.metaIndexWritten = WriteMetaIndexForWarm(
                    pipeLibPath, res.adapterLuid, res.driverVersion, registryPath, artifacts,
                    miShaderDirs, miPsDirs, res.metaIndexPath, res.metaIndexEntries, res.metaIndexBlobs,
                    res.metaIndexBytes, res.metaIndexError);
            } catch (...) {
                res.metaIndexWritten = false;
                res.metaIndexError = "exception";
            }
        }

        releaseAll();
        return res;
    } catch (...) {
        res.fatal = true;
        res.fatalError = "exception in RunD3D12Warm";
        try {
            // Hito 7 Fase 2: serializar ID3D12PipelineLibrary1 en pipeline_lib.bin.
        const std::wstring pipeLibPath =
            opts.pipelineLib.empty() ? mh::pipeline_lib::DefaultPipelineLibPath(cacheRoot) : opts.pipelineLib;
        res.pipelineLibPath = pipeLibPath;
        if (res.identityOk && pipeLib && pipeLibStored > 0) {
            try {
                const SIZE_T sz = pipeLib->GetSerializedSize();
                if (sz > 0 && static_cast<uint64_t>(sz) <= mh::pipeline_lib::kMaxBlobBytes) {
                    std::vector<uint8_t> libBlob(static_cast<size_t>(sz));
                    const HRESULT shr = pipeLib->Serialize(libBlob.data(), sz);
                    if (SUCCEEDED(shr)) {
                        std::string serr;
                        const bool saved = mh::pipeline_lib::SavePipelineLibrary(
                            pipeLibPath, res.adapterLuid, res.driverVersion,
                            mh::registry::kConvertAbiCurrent, pipeLibStored,
                            libBlob.data(), libBlob.size(), &serr);
                        res.pipelineLibWritten = saved;
                        res.pipelineLibEntries = saved ? pipeLibStored : 0u;
                        res.pipelineLibBytes = saved ? static_cast<uint64_t>(libBlob.size()) : 0ull;
                        res.pipelineLibError = saved ? std::string() : serr;
                    } else {
                        res.pipelineLibError = "serialize_failed_" + HrHex(shr);
                    }
                } else {
                    res.pipelineLibError = (sz == 0) ? "serialized_size_zero" : "serialized_size_too_large";
                }
            } catch (...) {
                res.pipelineLibError = "exception";
            }
        }

        releaseAll();
        } catch (...) {
        }
        return res;
    }
}

bool RunD3D12DebugSmoke(const WarmerOptions& opts, const std::wstring& exeDir, D3DSmokeResult& out) noexcept {
    (void)exeDir;
    out = D3DSmokeResult{};
    try {
        out.sdkStatus = GetAgilitySdkStatus().status;
        if (GetAgilitySdkStatus().requested && !GetAgilitySdkStatus().corePresent) {
            out.skipped = true;
            out.skipReason = "agility_core_missing";
            return true;
        }
        DeviceInfo devInfo;
        DebugCapture debug;
        std::string derr;
        if (!CreateHiddenDevice(opts, devInfo, debug, derr)) {
            out.skipped = true;
            out.skipReason = "device_unavailable: " + derr;
            out.sdkStatus = GetAgilitySdkStatus().status;
            QueryLoadedD3D12Core(out.corePath, out.coreVersion);
            out.debugRequested = debug.requested;
            out.debugLayerAvailable = debug.layerAvailable;
            out.debugStatus = debug.status;
            return true;
        }
        out.adapter = devInfo.adapter;
        out.sdkStatus = GetAgilitySdkStatus().status;
        QueryLoadedD3D12Core(out.corePath, out.coreVersion);
        out.debugRequested = debug.requested;
        out.debugLayerAvailable = debug.layerAvailable;
        out.debugStatus = debug.status;

        auto finishDebug = [&]() {
            std::vector<std::string> remaining;
            if (debug.infoQueue) CaptureDebugMessages(debug, nullptr, false, &remaining);
            if (!remaining.empty()) {
                out.debugMessages.insert(out.debugMessages.end(), remaining.begin(), remaining.end());
            }
            out.debugRequested = debug.requested;
            out.debugLayerAvailable = debug.layerAvailable;
            out.debugStatus = debug.status;
            out.infoQueueErrors = debug.errors;
            out.infoQueueWarnings = debug.warnings;
            out.infoQueueMessages = debug.messages;
        };

        if (opts.d3d12Debug && !debug.layerAvailable) {
            out.skipped = true;
            out.skipReason = "debug_layer_unavailable: " + debug.status;
            finishDebug();
            return true;
        }

        std::vector<uint8_t> cs;
        std::string cerr;
#ifdef MESH_HYBRID_WITH_DXC
        const std::int32_t chr = mh::dxil::dxc::CompileHlsl(
            "[numthreads(1,1,1)]\nvoid main() {}\n", L"cs_6_0", &cs, &cerr);
#else
        const std::int32_t chr = static_cast<std::int32_t>(0x80004005u);
        cerr = "mesh_warmer sin DXC";
#endif
        if (chr != 0 || cs.empty()) {
            out.skipped = true;
            out.skipReason = "dxc_unavailable: " + cerr;
            finishDebug();
            return true;
        }

        std::vector<uint8_t> minimalBlob;
        std::string rerr;
        if (!SerializeMinimalRs(minimalBlob, rerr)) {
            out.error = "minimal_root_signature_failed: " + rerr;
            finishDebug();
            return false;
        }
        ID3D12RootSignature* rs = nullptr;
        HRESULT hr = devInfo.dev->CreateRootSignature(0, minimalBlob.data(), minimalBlob.size(), IID_PPV_ARGS(&rs));
        if (FAILED(hr) || !rs) {
            out.error = "create_root_signature_failed_" + HrHex(hr);
            if (rs) rs->Release();
            finishDebug();
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS.pShaderBytecode = cs.data();
        cd.CS.BytecodeLength = cs.size();
        ID3D12PipelineState* pso = nullptr;
        hr = devInfo.dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
        if (FAILED(hr) || !pso) {
            out.error = "create_compute_pso_failed_" + HrHex(hr);
            if (pso) pso->Release();
            pso = nullptr;
        } else {
            out.ok = true;
            pso->Release();
        }
        rs->Release();
        finishDebug();
        if (debug.infoQueue && out.infoQueueErrors > 0) {
            out.ok = false;
            if (out.error.empty()) out.error = "infoqueue_errors";
        }
        if (!out.ok && !out.debugMessages.empty()) LogDebugMessages(out.debugMessages);
        return out.ok;
    } catch (...) {
        out.error = "exception";
        return false;
    }
}

}  // namespace mh::warmer
