// free signals: https://194-242-56-10.sslip.io/m/gh
// scripts/bench_harness.cpp — reproducible single-workload D3D12 mesh benchmark harness.
//
// Renders the MeshEmu test scene (9x9 mesh groups, 256x256 RGBA8 target) directly with
// DispatchMesh in one command list, N times in a row, and measures GPU time per dispatch
// with D3D12 timestamp queries (StartQuery-equivalent EndQuery before the loop, EndQuery
// after). Also reports CPU recording time, CPU wall time (execute+wait), FNV-1a 64 pixel
// hash, covered pixels and the final raw RGBA image.
//
// Usage:
//   bench_harness.exe <d3d12.dll> <gpu|warp> <direct|cold|caps> <frames> <out.rgba>
//
// * <direct> renders the scene N=<frames> times inside one command list (warmup 20
//   dispatches before the timestamp query, outside the measurement).
// * <cold> renders exactly 1 frame without warmup (HARNESS_WARMUP ignored) and reports
//   pso_create_ms, record_ms, first_frame_ms and first_dispatch_gpu_ms.
// * <caps> only creates the device and prints adapter/capability JSON (no pipeline/PSO),
//   useful to record the real GPU MeshShaderTier with System32\d3d12.dll.
//
// Scene size can be overridden with HARNESS_GRID_X / HARNESS_GRID_Y (default 9, 9;
// valid range 1..64). The transform is scaled so the scene fills the 256x256 target.
//
// Shaders are loaded from disk in the current directory:
//   ms_simple.dxil / ms_game.dxil (when HARNESS_MS_GAME is set and not "0") / ps_simple.dxil
//   (+ ps_simple_<i>.dxil for i=1..N-1 when HARNESS_PSO_COUNT=N)
// HARNESS_PSO_COUNT (1..32, default 1) creates N PSOs (same mesh stream + root signature,
// different PS bytecode); only PSO[0] (ps_simple.dxil) is used to draw, so the pixel hash
// is unchanged. pso_create_ms is the TOTAL across the N creations.
// HARNESS_INDEX_SIZE (0..16, default 4) overrides the b1[0] index_size/UVI root
// constant (direct and indirect prefix records); e.g. 3 removes the FAST ABI11
// index_size=2 evidence to exercise degradation to FALLBACK with FAST already built.
// Loaded D3D12 entry points come from the <d3d12.dll> argument (proxy or System32).
// Linked only against d3d12.lib (for types/imports not used at runtime) and dxgi.lib.
//
// Agility SDK: by default the executable exports D3D12SDKVersion/D3D12SDKPath and expects
// <exe dir>\D3D12\D3D12Core.dll (Agility SDK 1.618.3). run_benchmark.ps1 copies it next to
// every harness copy. This exposes SM 6.7 on the test GPU (inbox Windows 10 runtime caps at
// SM 6.5, which rejects MeshEmu v0.3.1's SM 6.6 converted shaders). Compile with
// /DBENCH_NO_AGILITY to omit the exports and use only the inbox runtime.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// Opt into the DirectX 12 Agility SDK that the benchmark places in <exe dir>\D3D12\D3D12Core.dll.
// This mirrors the game/sample (and MeshEmu's own design, which needs SM 6.6 ops on the real
// device): without it the inbox Windows 10 runtime caps this GPU at SM 6.5 and rejects the
// SM 6.6 converted compute shaders emitted by MeshEmu v0.3.1.
#ifndef BENCH_NO_AGILITY
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 618;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}
#endif

namespace {

constexpr UINT kW = 256;
constexpr UINT kH = 256;
constexpr UINT kDefaultGX = 9;
constexpr UINT kDefaultGY = 9;
constexpr UINT kMinGrid = 1;
constexpr UINT kMaxGrid = 64;
constexpr UINT kDefaultWarmup = 20;

std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(c));
                o += b;
            } else {
                o += static_cast<char>(c);
            }
        }
    }
    return o;
}

std::string WideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string s(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), need - 1, nullptr, nullptr);
    return s;
}

bool ReadAllBytes(const char* path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    const long n = ftell(f);
    if (n <= 0) { fclose(f); return false; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    out.resize(static_cast<size_t>(n));
    const size_t got = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return got == out.size();
}

uint64_t Fnv1a64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ull;  // 0xcbf29ce484222325
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;  // 0x00000100000001B3
    }
    return h;
}

bool ParseU32(const char* s, UINT& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (!end || *end != '\0' || v > 0x7FFFFFFFul) return false;
    out = static_cast<UINT>(v);
    return true;
}

bool ParseU64(const char* s, UINT64& out) {
    if (!s || !*s || s[0] == '-') return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (!end || *end != '\0') return false;
    out = static_cast<UINT64>(v);
    return true;
}

ComPtr<ID3D12Resource> CreateBufferResource(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 bytes,
                                            D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc = {1, 0};
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                                    IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        std::fprintf(stderr, "ERROR: CreateCommittedResource(heap=%d, bytes=%llu) failed hr=0x%08X\n",
                     static_cast<int>(heap), static_cast<unsigned long long>(bytes), static_cast<unsigned>(hr));
        return nullptr;
    }
    return r;
}

bool MapWriteBytes(ID3D12Resource* res, UINT64 offset, const void* data, size_t len) {
    if (!res || !data || len == 0) return false;
    D3D12_RANGE none = {0, 0};
    void* p = nullptr;
    if (FAILED(res->Map(0, &none, &p)) || !p) return false;
    std::memcpy(static_cast<uint8_t*>(p) + offset, data, len);
    res->Unmap(0, nullptr);
    return true;
}

// D3D12 exige que cada subobjeto del stream este alineado a 8 bytes; los
// subobjetos pequenos (UINT/DXGI_SAMPLE_DESC) reciben padding intencional.
#pragma warning(push)
#pragma warning(disable : 4324)
template <typename T>
struct alignas(void*) SubObj {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};
#pragma warning(pop)

struct MeshStream {
    SubObj<ID3D12RootSignature*> rs;
    SubObj<D3D12_SHADER_BYTECODE> ms;
    SubObj<D3D12_SHADER_BYTECODE> ps;
    SubObj<D3D12_RASTERIZER_DESC> rast;
    SubObj<D3D12_BLEND_DESC> blend;
    SubObj<D3D12_DEPTH_STENCIL_DESC> ds;
    SubObj<D3D12_RT_FORMAT_ARRAY> rtv;
    SubObj<DXGI_SAMPLE_DESC> sample;
    SubObj<UINT> mask;
};

struct MeshStreamAs {
    SubObj<ID3D12RootSignature*> rs;
    SubObj<D3D12_SHADER_BYTECODE> as;
    SubObj<D3D12_SHADER_BYTECODE> ms;
    SubObj<D3D12_SHADER_BYTECODE> ps;
    SubObj<D3D12_RASTERIZER_DESC> rast;
    SubObj<D3D12_BLEND_DESC> blend;
    SubObj<D3D12_DEPTH_STENCIL_DESC> ds;
    SubObj<D3D12_RT_FORMAT_ARRAY> rtv;
    SubObj<DXGI_SAMPLE_DESC> sample;
    SubObj<UINT> mask;
};

// ---------------------------------------------------------------------------
// Hotfix v0.10.4: diagnostico de device removed + DRED + Debug Layer opt-in
//   MESH_HYBRID_DRED=1           habilita DRED antes de D3D12CreateDevice
//   MESH_HYBRID_D3D12_DEBUG=1    habilita Debug Layer + ID3D12InfoQueue
// ---------------------------------------------------------------------------
ID3D12Device* g_devForDiag = nullptr;
ComPtr<ID3D12InfoQueue> g_infoQueue;
bool g_debugRequested = false;
bool g_debugLayerEnabled = false;
bool g_dredRequested = false;
bool g_dredEnabled = false;

const char* HrSymbolicName(HRESULT hr) noexcept {
    switch (static_cast<uint32_t>(hr)) {
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_REMOVED): return "DXGI_ERROR_DEVICE_REMOVED";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_HUNG): return "DXGI_ERROR_DEVICE_HUNG";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_RESET): return "DXGI_ERROR_DEVICE_RESET";
    case static_cast<uint32_t>(DXGI_ERROR_DRIVER_INTERNAL_ERROR): return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case static_cast<uint32_t>(DXGI_ERROR_INVALID_CALL): return "DXGI_ERROR_INVALID_CALL";
    case static_cast<uint32_t>(DXGI_ERROR_UNSUPPORTED): return "DXGI_ERROR_UNSUPPORTED";
    case static_cast<uint32_t>(DXGI_ERROR_NOT_FOUND): return "DXGI_ERROR_NOT_FOUND";
    case static_cast<uint32_t>(E_INVALIDARG): return "E_INVALIDARG";
    case static_cast<uint32_t>(E_OUTOFMEMORY): return "E_OUTOFMEMORY";
    case static_cast<uint32_t>(E_FAIL): return "E_FAIL";
    case static_cast<uint32_t>(D3D12_ERROR_ADAPTER_NOT_FOUND): return "D3D12_ERROR_ADAPTER_NOT_FOUND";
    case static_cast<uint32_t>(D3D12_ERROR_DRIVER_VERSION_MISMATCH): return "D3D12_ERROR_DRIVER_VERSION_MISMATCH";
    default: return "UNKNOWN";
    }
}

const char* RemovedReasonName(HRESULT hr) noexcept {
    if (hr == S_OK) return "S_OK";
    switch (static_cast<uint32_t>(hr)) {
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_HUNG): return "DXGI_ERROR_DEVICE_HUNG";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_REMOVED): return "DXGI_ERROR_DEVICE_REMOVED";
    case static_cast<uint32_t>(DXGI_ERROR_DEVICE_RESET): return "DXGI_ERROR_DEVICE_RESET";
    case static_cast<uint32_t>(DXGI_ERROR_DRIVER_INTERNAL_ERROR): return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case static_cast<uint32_t>(DXGI_ERROR_INVALID_CALL): return "DXGI_ERROR_INVALID_CALL";
    case static_cast<uint32_t>(E_OUTOFMEMORY): return "E_OUTOFMEMORY";
    case static_cast<uint32_t>(E_INVALIDARG): return "E_INVALIDARG";
    default: return "UNKNOWN";
    }
}

std::string NodeNameUtf8(const char* a, const wchar_t* w) {
    if (w && *w) return WideToUtf8(w);
    if (a && *a) return std::string(a);
    return std::string();
}

void DumpDred(ID3D12Device* dev) noexcept {
    if (!dev) return;
    try {
        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dred))) || !dred) {
            std::fprintf(stderr, "[d3d12-dred] ID3D12DeviceRemovedExtendedData no disponible\n");
            return;
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        const HRESULT bhr = dred->GetAutoBreadcrumbsOutput(&bc);
        if (SUCCEEDED(bhr) && bc.pHeadAutoBreadcrumbNode) {
            const D3D12_AUTO_BREADCRUMB_NODE* node = bc.pHeadAutoBreadcrumbNode;
            int idx = 0;
            while (node && idx < 8) {
                UINT last = 0;
                if (node->pLastBreadcrumbValue) last = *node->pLastBreadcrumbValue;
                const std::string clName = NodeNameUtf8(node->pCommandListDebugNameA, node->pCommandListDebugNameW);
                const std::string qName = NodeNameUtf8(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW);
                std::fprintf(stderr,
                             "[d3d12-dred] breadcrumb[%d] count=%u last=%u cl=\"%s\" queue=\"%s\"\n", idx,
                             static_cast<unsigned>(node->BreadcrumbCount), static_cast<unsigned>(last),
                             clName.c_str(), qName.c_str());
                node = node->pNext;
                ++idx;
            }
        } else {
            std::fprintf(stderr, "[d3d12-dred] breadcrumbs=none hr=0x%08X\n", static_cast<unsigned>(bhr));
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        const HRESULT phr = dred->GetPageFaultAllocationOutput(&pf);
        if (SUCCEEDED(phr)) {
            std::fprintf(stderr, "[d3d12-dred] page_fault_va=0x%016llX\n",
                         static_cast<unsigned long long>(pf.PageFaultVA));
            auto dumpAllocList = [](const char* kind, const D3D12_DRED_ALLOCATION_NODE* node) {
                int idx = 0;
                while (node && idx < 8) {
                    const std::string name = NodeNameUtf8(node->ObjectNameA, node->ObjectNameW);
                    std::fprintf(stderr, "[d3d12-dred] alloc[%s][%d] type=%d name=\"%s\"\n", kind, idx,
                                 static_cast<int>(node->AllocationType), name.c_str());
                    node = node->pNext;
                    ++idx;
                }
            };
            dumpAllocList("existing", pf.pHeadExistingAllocationNode);
            dumpAllocList("freed", pf.pHeadRecentFreedAllocationNode);
        } else {
            std::fprintf(stderr, "[d3d12-dred] page_fault_output=none hr=0x%08X\n", static_cast<unsigned>(phr));
        }
    } catch (...) {
    }
}

void DiagDeviceRemoved(ID3D12Device* dev, HRESULT hr, const char* where) noexcept {
    if (!dev) return;
    HRESULT rr = S_OK;
    try {
        rr = dev->GetDeviceRemovedReason();
    } catch (...) {
        return;
    }
    const bool deviceRemoved = (hr == DXGI_ERROR_DEVICE_REMOVED) || FAILED(rr);
    if (!deviceRemoved) return;
    std::fprintf(stderr, "[d3d12-diag] where=%s hr=0x%08X (%s) removed_reason=0x%08X (%s)\n",
                 where ? where : "?", static_cast<unsigned>(hr), HrSymbolicName(hr), static_cast<unsigned>(rr),
                 RemovedReasonName(rr));
    std::fflush(stderr);
    if (g_dredEnabled) DumpDred(dev);
}

void EnableDebugAndDred(HMODULE d3d) noexcept {
    const char* envDebug = std::getenv("MESH_HYBRID_D3D12_DEBUG");
    g_debugRequested = envDebug && *envDebug && std::strcmp(envDebug, "0") != 0;
    const char* envDred = std::getenv("MESH_HYBRID_DRED");
    g_dredRequested = envDred && *envDred && std::strcmp(envDred, "0") != 0;
    auto getDebugInterface =
        reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(reinterpret_cast<void*>(
            GetProcAddress(d3d, "D3D12GetDebugInterface")));
    if (g_dredRequested) {
        if (!getDebugInterface) {
            std::fprintf(stderr, "WARNING: DRED solicitado pero D3D12GetDebugInterface no disponible\n");
        } else {
            HRESULT hr = E_NOINTERFACE;
            bool ok = false;
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
            hr = getDebugInterface(IID_PPV_ARGS(&settings));
            if (SUCCEEDED(hr) && settings) {
                settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                settings->SetWatsonDumpEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                ok = true;
            } else {
                ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings1;
                hr = getDebugInterface(IID_PPV_ARGS(&settings1));
                if (SUCCEEDED(hr) && settings1) {
                    settings1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    settings1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    settings1->SetWatsonDumpEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    ok = true;
                }
            }
            if (ok) {
                g_dredEnabled = true;
                std::fprintf(stderr, "[d3d12-dred] enabled\n");
            } else {
                std::fprintf(stderr, "WARNING: DRED no disponible hr=0x%08X\n", static_cast<unsigned>(hr));
            }
        }
    }
    if (g_debugRequested) {
        if (!getDebugInterface) {
            std::fprintf(stderr, "WARNING: Debug Layer solicitada pero D3D12GetDebugInterface no disponible\n");
        } else {
            ComPtr<ID3D12Debug> debug;
            const HRESULT hr = getDebugInterface(IID_PPV_ARGS(&debug));
            if (SUCCEEDED(hr) && debug) {
                debug->EnableDebugLayer();
                g_debugLayerEnabled = true;
                std::fprintf(stderr, "[d3d12-debug] debug_layer_enabled=1\n");
            } else {
                std::fprintf(stderr,
                             "WARNING: Debug Layer no disponible hr=0x%08X (D3D12SDKLayers.dll ausente?)\n",
                             static_cast<unsigned>(hr));
            }
        }
    }
}

void AttachInfoQueue(ID3D12Device* dev) noexcept {
    if (!dev || !g_debugLayerEnabled) return;
    try {
        ComPtr<ID3D12InfoQueue> iq;
        const HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&iq));
        if (SUCCEEDED(hr) && iq) {
            g_infoQueue = iq;
            std::fprintf(stderr, "[d3d12-debug] infoqueue_attached=1\n");
        } else {
            std::fprintf(stderr, "WARNING: ID3D12InfoQueue no disponible hr=0x%08X\n", static_cast<unsigned>(hr));
        }
    } catch (...) {
    }
}

void CollectInfoQueue(bool printMessages, unsigned& errors, unsigned& warnings) noexcept {
    errors = 0;
    warnings = 0;
    if (!g_infoQueue) return;
    UINT64 total = 0;
    try {
        total = g_infoQueue->GetNumStoredMessages();
    } catch (...) {
        return;
    }
    const UINT64 limit = total > 2048ull ? 2048ull : total;
    for (UINT64 i = 0; i < limit; ++i) {
        SIZE_T len = 0;
        HRESULT hr = E_FAIL;
        try {
            hr = g_infoQueue->GetMessage(i, nullptr, &len);
        } catch (...) {
            continue;
        }
        if (FAILED(hr) || len == 0) continue;
        ::D3D12_MESSAGE* msg = nullptr;
        try {
            std::vector<uint8_t> buf(static_cast<size_t>(len));
            msg = reinterpret_cast<::D3D12_MESSAGE*>(buf.data());
            hr = g_infoQueue->GetMessage(i, msg, &len);
            if (FAILED(hr) || !msg) continue;
            const int sev = static_cast<int>(msg->Severity);
            if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
                ++errors;
            } else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
                ++warnings;
            }
            if (printMessages && sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
                std::string desc;
                if (msg->pDescription && msg->DescriptionByteLength > 0) {
                    desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
                    while (!desc.empty() && (desc.back() == '\0' || desc.back() == '\n' || desc.back() == '\r'))
                        desc.pop_back();
                }
                const char* sevName = sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_CORRUPTION)
                                          ? "CORRUPTION"
                                          : (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)
                                                 ? "ERROR"
                                                 : (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)
                                                        ? "WARNING"
                                                        : "OTHER"));
                std::fprintf(stderr, "[d3d12-debug-msg] severity=%s id=%d desc=%s\n", sevName,
                             static_cast<int>(msg->ID), desc.c_str());
            }
        } catch (...) {
        }
    }
    if (total > limit) {
        std::fprintf(stderr, "[d3d12-debug] messages truncated: showing %llu of %llu\n",
                     static_cast<unsigned long long>(limit), static_cast<unsigned long long>(total));
    }
}

#define CHECK_HR(expr)                                                                 \
    do {                                                                               \
        HRESULT _hr = (expr);                                                          \
        if (FAILED(_hr)) {                                                             \
            std::fprintf(stderr, "ERROR: %s failed hr=0x%08X (line %d)\n", #expr,      \
                         static_cast<unsigned>(_hr), __LINE__);                        \
            DiagDeviceRemoved(g_devForDiag, _hr, #expr);                               \
            std::fflush(stderr);                                                       \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

#define CHECK_TRUE(cond, msg)                                                          \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "ERROR: %s (line %d)\n", (msg), __LINE__);            \
            std::fflush(stderr);                                                       \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

}  // namespace

static int RunHarness(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "usage: bench_harness <d3d12.dll> <gpu|warp> <direct|cold|caps> <frames> <out.rgba>\n");
        return 2;
    }
    const std::string d3dPath = argv[1];
    const std::string adapterMode = argv[2];
    const std::string mode = argv[3];
    UINT frames = 0;
    if (!ParseU32(argv[4], frames)) {
        std::fprintf(stderr, "ERROR: invalid frames argument '%s'\n", argv[4]);
        return 2;
    }
    const std::string outPath = (argc >= 6) ? argv[5] : std::string();
    if (adapterMode != "gpu" && adapterMode != "warp") {
        std::fprintf(stderr, "ERROR: adapter must be 'gpu' or 'warp' (got '%s')\n", adapterMode.c_str());
        return 2;
    }
    const bool capsOnly = (mode == "caps");
    const bool coldMode = (mode == "cold");
    if (!capsOnly && !coldMode && mode != "direct") {
        std::fprintf(stderr, "ERROR: mode must be 'direct', 'cold' or 'caps' (got '%s')\n", mode.c_str());
        return 2;
    }
    if (!capsOnly && (frames == 0 || outPath.empty())) {
        std::fprintf(stderr, "ERROR: %s mode requires frames > 0 and an output path\n", mode.c_str());
        return 2;
    }
    const bool warp = (adapterMode == "warp");
    const char* envGame = std::getenv("HARNESS_MS_GAME");
    const bool gameMs = envGame && *envGame && std::strcmp(envGame, "0") != 0;
    auto parseGridEnv = [](const char* name, UINT def, UINT& out) -> bool {
        const char* raw = std::getenv(name);
        if (!raw || !*raw) {
            out = def;
            return true;
        }
        UINT v = 0;
        if (!ParseU32(raw, v) || v < kMinGrid || v > kMaxGrid) {
            std::fprintf(stderr, "ERROR: %s must be an integer in %u..%u (got '%s')\n", name, kMinGrid,
                         kMaxGrid, raw);
            return false;
        }
        out = v;
        return true;
    };
    UINT GX = kDefaultGX;
    UINT GY = kDefaultGY;
    if (!parseGridEnv("HARNESS_GRID_X", kDefaultGX, GX)) return 2;
    if (!parseGridEnv("HARNESS_GRID_Y", kDefaultGY, GY)) return 2;
    const char* envWarm = std::getenv("HARNESS_WARMUP");
    UINT warmup = kDefaultWarmup;
    if (envWarm && *envWarm) {
        UINT v = 0;
        if (ParseU32(envWarm, v)) warmup = v;
    }
    if (coldMode) warmup = 0;  // cold mode measures the very first frame only

    // Hito 6: modo indirecto ExecuteIndirect(DISPATCH_MESH) reproducible con la
    // misma escena/root signature/shaders (mismo pixel hash que direct).
    //   HARNESS_DISPATCH_MODE=direct|indirect (defecto direct)
    //   HARNESS_INDIRECT_MAX_COUNT=0..4096 (defecto 1; 0 valida el no-op)
    //   HARNESS_INDIRECT_COUNT_BUFFER=0|1 (defecto 0)
    //   HARNESS_INDIRECT_COUNT=<u32> (defecto max_count; valor en el count buffer)
    //   HARNESS_INDIRECT_ARGS_OFFSET=<bytes 4-aligned> (defecto 0)
    //   HARNESS_INDIRECT_COUNT_OFFSET=<bytes 4-aligned> (defecto 0)
    //   HARNESS_INDIRECT_COUNT_HEAP=upload|default (defecto upload)
    //   HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT=0|1 (defecto 0; firma con prefijo
    //     ROOT_CONSTANT b1[0]=4 + DISPATCH_MESH, stride 16)
    std::string dispatchMode = "direct";
    if (const char* raw = std::getenv("HARNESS_DISPATCH_MODE"); raw && *raw) dispatchMode = raw;
    if (dispatchMode != "direct" && dispatchMode != "indirect") {
        std::fprintf(stderr, "ERROR: HARNESS_DISPATCH_MODE must be 'direct' or 'indirect' (got '%s')\n",
                     dispatchMode.c_str());
        return 2;
    }
    const bool indirectMode = (dispatchMode == "indirect");
    auto parseU32EnvRange = [](const char* name, UINT def, UINT minV, UINT maxV, UINT& out) -> bool {
        out = def;
        const char* raw = std::getenv(name);
        if (!raw || !*raw) return true;
        UINT v = 0;
        if (!ParseU32(raw, v) || v < minV || v > maxV) {
            std::fprintf(stderr, "ERROR: %s must be an integer in %u..%u (got '%s')\n", name, minV, maxV, raw);
            return false;
        }
        out = v;
        return true;
    };
    auto parseOffsetEnv = [](const char* name, UINT64& out) -> bool {
        out = 0;
        const char* raw = std::getenv(name);
        if (!raw || !*raw) return true;
        UINT64 v = 0;
        if (!ParseU64(raw, v) || v > (1ull << 20) || (v & 3ull) != 0) {
            std::fprintf(stderr, "ERROR: %s must be a 4-byte aligned offset <= 1 MiB (got '%s')\n", name, raw);
            return false;
        }
        out = v;
        return true;
    };
    UINT indirectMaxCount = 1;
    UINT indirectCountBufferFlag = 0;
    UINT indirectCountValue = 1;
    UINT64 indirectArgsOffset = 0;
    UINT64 indirectCountOffset = 0;
    std::string indirectCountHeap = "upload";
    UINT indirectPrefixFlag = 0;
    if (!parseU32EnvRange("HARNESS_INDIRECT_MAX_COUNT", 1, 0, 4096, indirectMaxCount)) return 2;
    if (!parseU32EnvRange("HARNESS_INDIRECT_COUNT_BUFFER", 0, 0, 1, indirectCountBufferFlag)) return 2;
    if (!parseU32EnvRange("HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT", 0, 0, 1, indirectPrefixFlag)) return 2;
    const bool indirectCountBuffer = indirectCountBufferFlag != 0;
    const bool indirectPrefixRootConst = indirectPrefixFlag != 0;
    {
        const char* raw = std::getenv("HARNESS_INDIRECT_COUNT");
        if (raw && *raw) {
            if (!ParseU32(raw, indirectCountValue)) {
                std::fprintf(stderr, "ERROR: invalid HARNESS_INDIRECT_COUNT '%s'\n", raw);
                return 2;
            }
        } else {
            indirectCountValue = indirectMaxCount;
        }
    }
    if (!parseOffsetEnv("HARNESS_INDIRECT_ARGS_OFFSET", indirectArgsOffset)) return 2;
    if (!parseOffsetEnv("HARNESS_INDIRECT_COUNT_OFFSET", indirectCountOffset)) return 2;
    {
        const char* raw = std::getenv("HARNESS_INDIRECT_COUNT_HEAP");
        if (raw && *raw) indirectCountHeap = raw;
        if (indirectCountHeap != "upload" && indirectCountHeap != "default") {
            std::fprintf(stderr, "ERROR: HARNESS_INDIRECT_COUNT_HEAP must be 'upload' or 'default' (got '%s')\n",
                         indirectCountHeap.c_str());
            return 2;
        }
    }
    // Hito 6: multi-PSO. HARNESS_PSO_COUNT=1..32 (defecto 1): crea N PSOs con el mismo
    // mesh stream/root signature y distinto bytecode PS (ps_simple.dxil para i=0,
    // ps_simple_<i>.dxil para i>=1). Solo se dibuja con el [0]; el pixel hash no cambia.
    UINT psoCount = 1;
    if (!parseU32EnvRange("HARNESS_PSO_COUNT", 1, 1, 32, psoCount)) return 2;
    // HARNESS_RS_VIS_ALL=1: root signature con ShaderVisibility ALL y sin flags
    // DENY_* (valida con D3D12 Debug Layer en GPUs sin mesh nativo; el emulador
    // reescribe las variantes igual que con visibilidad MESH).
    const char* envRsVisAll = std::getenv("HARNESS_RS_VIS_ALL");
    const char* envHybridDebug = std::getenv("MESH_HYBRID_D3D12_DEBUG");
    const bool hybridDebugOn =
        envHybridDebug && *envHybridDebug && std::strcmp(envHybridDebug, "0") != 0;
    const bool rsVisAll = envRsVisAll && *envRsVisAll ? std::strcmp(envRsVisAll, "0") != 0 : hybridDebugOn;
    // HARNESS_INDEX_SIZE=0..16 (defecto 4): valor b1[0] index_size/UVI (directo y
    // prefijo indirecto); p.ej. 3 elimina la evidencia index_size=2 del FAST ABI11.
    UINT indexSize = 4;
    if (!parseU32EnvRange("HARNESS_INDEX_SIZE", 4, 0, 16, indexSize)) return 2;

    HMODULE d3d = LoadLibraryA(d3dPath.c_str());
    if (!d3d) {
        std::fprintf(stderr, "ERROR: cannot load d3d12 dll '%s' (GetLastError=%lu)\n", d3dPath.c_str(),
                     static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    auto createDevice =
        reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d, "D3D12CreateDevice")));
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(d3d, "D3D12SerializeVersionedRootSignature")));
    if (!createDevice || !serialize) {
        std::fprintf(stderr, "ERROR: required D3D12 exports missing from '%s'\n", d3dPath.c_str());
        return 1;
    }
    EnableDebugAndDred(d3d);

    ComPtr<IDXGIFactory6> fac;
    CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)));
    ComPtr<IDXGIAdapter1> adapter;
    if (warp) {
        CHECK_HR(fac->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    } else {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            const HRESULT hr = fac->EnumAdapters1(i, &a);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            CHECK_HR(hr);
            DXGI_ADAPTER_DESC1 d{};
            CHECK_HR(a->GetDesc1(&d));
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                adapter = a;
                break;
            }
        }
        if (!adapter) {
            std::fprintf(stderr, "ERROR: no hardware adapter found\n");
            return 1;
        }
    }
    DXGI_ADAPTER_DESC1 adesc{};
    CHECK_HR(adapter->GetDesc1(&adesc));
    const std::string adapterName = WideToUtf8(adesc.Description);

    ComPtr<ID3D12Device2> dev;
    // WARP exposes native mesh shaders only at feature level 12_2 (MESH visibility root
    // signatures are rejected at 12_0). Hardware runs through the proxies at 12_0, matching
    // MeshEmu's harness.
    const D3D_FEATURE_LEVEL firstFl = warp ? D3D_FEATURE_LEVEL_12_2 : D3D_FEATURE_LEVEL_12_0;
    const D3D_FEATURE_LEVEL secondFl = warp ? D3D_FEATURE_LEVEL_12_0 : D3D_FEATURE_LEVEL_12_2;
    HRESULT hrDev = createDevice(adapter.Get(), firstFl, IID_PPV_ARGS(&dev));
    if (FAILED(hrDev)) {
        std::fprintf(stderr, "WARNING: D3D12CreateDevice(0x%x) failed hr=0x%08X, retrying 0x%x\n",
                     static_cast<unsigned>(firstFl), static_cast<unsigned>(hrDev),
                     static_cast<unsigned>(secondFl));
        dev.Reset();
        hrDev = createDevice(adapter.Get(), secondFl, IID_PPV_ARGS(&dev));
    }
    CHECK_HR(hrDev);
    g_devForDiag = dev.Get();
    AttachInfoQueue(dev.Get());

    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
    const HRESULT hrO7 = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));
    const unsigned meshTier = SUCCEEDED(hrO7) ? static_cast<unsigned>(o7.MeshShaderTier) : 0u;
    D3D12_FEATURE_DATA_SHADER_MODEL smData{};
    smData.HighestShaderModel = D3D_SHADER_MODEL_6_8;
    const HRESULT hrSm = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &smData, sizeof(smData));
    const unsigned highestSm = SUCCEEDED(hrSm) ? static_cast<unsigned>(smData.HighestShaderModel) : 0u;

    if (capsOnly) {
        std::printf(
            "{\"mode\":\"caps\",\"adapter\":\"%s\",\"adapter_name\":\"%s\","
            "\"MeshShaderTier\":%u,\"HighestShaderModel\":\"0x%x\",\"options7_hr\":\"0x%08X\","
            "\"shader_model_hr\":\"0x%08X\",\"d3d12_dll\":\"%s\",\"grid_x\":%u,\"grid_y\":%u}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm,
            static_cast<unsigned>(hrO7), static_cast<unsigned>(hrSm), JsonEscape(d3dPath).c_str(), GX, GY);
        std::fflush(stdout);
        return 0;
    }

    // Load shaders from disk (cwd). Optional HARNESS_AS_SHADER / HARNESS_MS_SHADER
    // enable the Hito 7 AsMs benchmark path with real AS culling.
    const char* envMsShader = std::getenv("HARNESS_MS_SHADER");
    const char* envAsShader = std::getenv("HARNESS_AS_SHADER");
    const bool hasAsShader = envAsShader && *envAsShader;
    const char* msFile = (envMsShader && *envMsShader) ? envMsShader : (gameMs ? "ms_game.dxil" : "ms_simple.dxil");
    std::vector<uint8_t> msBytes;
    if (!ReadAllBytes(msFile, msBytes)) {
        std::fprintf(stderr, "ERROR: cannot read shader '%s' from current directory\n", msFile);
        return 1;
    }
    std::vector<uint8_t> asBytes;
    if (hasAsShader) {
        if (!ReadAllBytes(envAsShader, asBytes)) {
            std::fprintf(stderr, "ERROR: cannot read AS shader '%s' from current directory\n", envAsShader);
            return 1;
        }
    }
    std::vector<std::string> psFiles;
    std::vector<std::vector<uint8_t>> psBytesList;
    psFiles.reserve(psoCount);
    psBytesList.reserve(psoCount);
    for (UINT i = 0; i < psoCount; ++i) {
        std::string pf = (i == 0) ? std::string("ps_simple.dxil")
                                  : ("ps_simple_" + std::to_string(i) + ".dxil");
        std::vector<uint8_t> bytes;
        if (!ReadAllBytes(pf.c_str(), bytes)) {
            std::fprintf(stderr, "ERROR: cannot read shader '%s' from current directory\n", pf.c_str());
            return 1;
        }
        psFiles.push_back(std::move(pf));
        psBytesList.push_back(std::move(bytes));
    }
    const std::string& psFile = psFiles[0];

    // Root signature: b0 (5 dwords, xform+groupsX) and b1 (1 dword index_size=4).
    // Both visibility MESH with DENY_* flags like MeshEmu's harness. b1[0]=4 is the
    // per-draw index_size/UVI evidence required by mesh-hybrid to promote to FAST.
    D3D12_ROOT_PARAMETER1 params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 5};
    params[0].ShaderVisibility =
        rsVisAll ? D3D12_SHADER_VISIBILITY_ALL
                 : (hasAsShader ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_MESH);
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {1, 0, 1};
    params[1].ShaderVisibility =
        rsVisAll ? D3D12_SHADER_VISIBILITY_ALL
                 : (hasAsShader ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_MESH);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd = {};
    rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rsd.Desc_1_1.NumParameters = 2;
    rsd.Desc_1_1.pParameters = params;
    rsd.Desc_1_1.NumStaticSamplers = 0;
    rsd.Desc_1_1.pStaticSamplers = nullptr;
    rsd.Desc_1_1.Flags =
        rsVisAll ? D3D12_ROOT_SIGNATURE_FLAG_NONE
                 : (D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                    (hasAsShader ? D3D12_ROOT_SIGNATURE_FLAG_NONE
                                 : D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS));
    ComPtr<ID3DBlob> rsBlob, rsErr;
    CHECK_HR(serialize(&rsd, &rsBlob, &rsErr));
    ComPtr<ID3D12RootSignature> rs;
    CHECK_HR(dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs)));

    MeshStream s = {};
    s.rs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs.Get()};
    s.ms = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, {msBytes.data(), msBytes.size()}};
    s.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {psBytesList[0].data(), psBytesList[0].size()}};
    s.rast.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    s.rast.inner = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0.f, 0.f, TRUE, FALSE, FALSE, 0,
                    D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    s.blend.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND;
    s.blend.inner.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    s.ds.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL;
    s.rtv.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    s.rtv.inner.NumRenderTargets = 1;
    s.rtv.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    s.sample = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, {1, 0}};
    s.mask = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, 0xffffffffu};
    MeshStreamAs sas = {};
    sas.rs = s.rs;
    sas.as = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, {asBytes.data(), asBytes.size()}};
    sas.ms = s.ms;
    sas.ps = s.ps;
    sas.rast = s.rast;
    sas.blend = s.blend;
    sas.ds = s.ds;
    sas.rtv = s.rtv;
    sas.sample = s.sample;
    sas.mask = s.mask;
    D3D12_PIPELINE_STATE_STREAM_DESC sd = hasAsShader ? D3D12_PIPELINE_STATE_STREAM_DESC{sizeof(sas), &sas}
                                                      : D3D12_PIPELINE_STATE_STREAM_DESC{sizeof(s), &s};
    std::vector<ComPtr<ID3D12PipelineState>> psos;
    psos.reserve(psoCount);
    std::vector<double> psoCreateEachMs;
    psoCreateEachMs.reserve(psoCount);
    const auto tpso0 = std::chrono::steady_clock::now();
    for (UINT i = 0; i < psoCount; ++i) {
        s.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {psBytesList[i].data(), psBytesList[i].size()}};
        sas.ps = s.ps;
        ComPtr<ID3D12PipelineState> psoI;
        const auto ti0 = std::chrono::steady_clock::now();
        CHECK_HR(dev->CreatePipelineState(&sd, IID_PPV_ARGS(&psoI)));
        const auto ti1 = std::chrono::steady_clock::now();
        psoCreateEachMs.push_back(std::chrono::duration<double, std::milli>(ti1 - ti0).count());
        {
            const HRESULT dr = dev->GetDeviceRemovedReason();
            if (FAILED(dr)) {
                std::fprintf(stderr,
                             "ERROR: device removed after CreatePipelineState[%u] reason=0x%08X (%s)\n", i,
                             static_cast<unsigned>(dr), RemovedReasonName(dr));
                DiagDeviceRemoved(dev.Get(), DXGI_ERROR_DEVICE_REMOVED, "CreatePipelineState(post-check)");
                return 1;
            }
        }
        psos.push_back(std::move(psoI));
    }
    const auto tpso1 = std::chrono::steady_clock::now();
    // pso_create_ms is the TOTAL for the N PSOs (N=1 identical to the single-PSO timing).
    const double psoCreateMs = std::chrono::duration<double, std::milli>(tpso1 - tpso0).count();
    const double psoCreateMsPerPso = psoCreateMs / static_cast<double>(psoCount);
    std::string psoCreateEachJson;
    psoCreateEachJson.reserve(static_cast<size_t>(psoCount) * 12u);
    for (UINT i = 0; i < psoCount; ++i) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "%s%.6f", i ? "," : "", psoCreateEachMs[i]);
        psoCreateEachJson += buf;
    }

    // Render target + readback.
    D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                              0,
                              kW,
                              kH,
                              1,
                              1,
                              DXGI_FORMAT_R8G8B8A8_UNORM,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_CLEAR_VALUE cv = {DXGI_FORMAT_R8G8B8A8_UNORM, {0, 0, 0, 1}};
    ComPtr<ID3D12Resource> rt, readback, queryReadback;
    CHECK_HR(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                          IID_PPV_ARGS(&rt)));
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER,
                              0,
                              static_cast<UINT64>(kW) * kH * 4,
                              1,
                              1,
                              1,
                              DXGI_FORMAT_UNKNOWN,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                              D3D12_RESOURCE_FLAG_NONE};
    CHECK_HR(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&readback)));
    D3D12_RESOURCE_DESC qbd = bd;
    qbd.Width = 64;
    CHECK_HR(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &qbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&queryReadback)));

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    CHECK_HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    D3D12_QUERY_HEAP_DESC qhd = {};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = 2;
    qhd.NodeMask = 0;
    ComPtr<ID3D12QueryHeap> queryHeap;
    CHECK_HR(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queryHeap)));

    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> q;
    CHECK_HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    UINT64 tsFreq = 0;
    const HRESULT hrFreq = q->GetTimestampFrequency(&tsFreq);
    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
    ComPtr<ID3D12GraphicsCommandList6> cl;
    CHECK_HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    CHECK_TRUE(ev != nullptr, "CreateEvent failed");

    // Hito 6: recursos del modo indirecto ExecuteIndirect(DISPATCH_MESH).
    ComPtr<ID3D12CommandSignature> indirectSig;
    ComPtr<ID3D12Resource> indirectArgsBuf, indirectCountBuf, indirectCountUpload;
    if (indirectMode) {
        D3D12_INDIRECT_ARGUMENT_DESC iargs[2] = {};
        UINT numIArgs = 0;
        if (indirectPrefixRootConst) {
            iargs[numIArgs].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
            iargs[numIArgs].Constant.RootParameterIndex = 1;
            iargs[numIArgs].Constant.DestOffsetIn32BitValues = 0;
            iargs[numIArgs].Constant.Num32BitValuesToSet = 1;
            ++numIArgs;
        }
        iargs[numIArgs].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
        ++numIArgs;
        const UINT indirectStride = indirectPrefixRootConst ? 16u : 12u;
        D3D12_COMMAND_SIGNATURE_DESC isd = {};
        isd.ByteStride = indirectStride;
        isd.NumArgumentDescs = numIArgs;
        isd.pArgumentDescs = iargs;
        isd.NodeMask = 0;
        CHECK_HR(dev->CreateCommandSignature(&isd, indirectPrefixRootConst ? rs.Get() : nullptr,
                                             IID_PPV_ARGS(&indirectSig)));

        struct Record {
            UINT x, y, z;
        };
        const UINT64 argsBytes =
            indirectArgsOffset + static_cast<UINT64>(indirectMaxCount) * indirectStride + 64ull;
        indirectArgsBuf = CreateBufferResource(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, argsBytes,
                                               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        CHECK_TRUE(indirectArgsBuf != nullptr, "indirect args buffer creation failed");
        for (UINT k = 0; k < indirectMaxCount; ++k) {
            const UINT64 recOff = indirectArgsOffset + static_cast<UINT64>(k) * indirectStride;
            if (indirectPrefixRootConst) {
                const UINT prefixConst = indexSize;  // b1[0] = index_size/UVI
                CHECK_TRUE(MapWriteBytes(indirectArgsBuf.Get(), recOff, &prefixConst, sizeof(prefixConst)),
                           "indirect prefix MapWriteBytes failed");
            }
            const Record rec = {GX, GY, 1};
            CHECK_TRUE(MapWriteBytes(indirectArgsBuf.Get(), recOff + (indirectPrefixRootConst ? 4ull : 0ull),
                                     &rec, sizeof(rec)),
                       "indirect args MapWriteBytes failed");
        }
        if (indirectCountBuffer) {
            const UINT64 countBytes = indirectCountOffset + 4ull + 64ull;
            indirectCountUpload = CreateBufferResource(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, countBytes,
                                                       D3D12_RESOURCE_FLAG_NONE,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ);
            CHECK_TRUE(indirectCountUpload != nullptr, "indirect count upload buffer creation failed");
            CHECK_TRUE(MapWriteBytes(indirectCountUpload.Get(), indirectCountOffset, &indirectCountValue,
                                     sizeof(indirectCountValue)),
                       "indirect count MapWriteBytes failed");
            if (indirectCountHeap == "upload") {
                indirectCountBuf = indirectCountUpload;
            } else {
                indirectCountBuf = CreateBufferResource(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, countBytes,
                                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
                CHECK_TRUE(indirectCountBuf != nullptr, "indirect count default buffer creation failed");
                D3D12_RESOURCE_BARRIER tb = {};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource = indirectCountBuf.Get();
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                tb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                cl->ResourceBarrier(1, &tb);
                cl->CopyBufferRegion(indirectCountBuf.Get(), 0, indirectCountUpload.Get(), 0, countBytes);
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                cl->ResourceBarrier(1, &tb);
            }
        }
    }
    auto EmitDraw = [&]() {
        if (indirectMode) {
            cl->ExecuteIndirect(indirectSig.Get(), indirectMaxCount, indirectArgsBuf.Get(), indirectArgsOffset,
                                indirectCountBuffer ? indirectCountBuf.Get() : nullptr,
                                indirectCountBuffer ? indirectCountOffset : 0);
        } else {
            cl->DispatchMesh(GX, GY, 1);
        }
    };

    // Recording starts with the first command of the frame (cold mode reports this as record_ms).
    const auto trec0 = std::chrono::steady_clock::now();
    float clear[4] = {0, 0, 0, 1};
    cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
    D3D12_RECT sc = {0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetGraphicsRootSignature(rs.Get());
    cl->SetPipelineState(psos[0].Get());
    struct {
        float xform[4];
        UINT groupsX;
    } cb = {{1.8f / (7.0f * static_cast<float>(GX)), -1.8f / (7.0f * static_cast<float>(GY)), -0.9f, 0.9f},
            GX};
    cl->SetGraphicsRoot32BitConstants(0, 5, &cb, 0);
    cl->SetGraphicsRoot32BitConstants(1, 1, &indexSize, 0);

    const UINT measuredFrames = coldMode ? 1u : frames;
    auto t0 = std::chrono::steady_clock::now();
    auto t1 = t0;
    if (coldMode) {
        // Timestamp window around the single DispatchMesh/ExecuteIndirect of the first frame.
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        t0 = std::chrono::steady_clock::now();
        EmitDraw();
        t1 = std::chrono::steady_clock::now();
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    } else {
        // Warmup dispatches outside the timestamp window.
        for (UINT i = 0; i < warmup; ++i) EmitDraw();

        // D3D12 StartQuery equivalent is EndQuery(TIMESTAMP, 0).
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        t0 = std::chrono::steady_clock::now();
        for (UINT i = 0; i < frames; ++i) EmitDraw();
        t1 = std::chrono::steady_clock::now();
        cl->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    }

    cl->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, queryReadback.Get(), 0);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, 1, kW * 4}};
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = rt.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    CHECK_HR(cl->Close());
    const auto trec1 = std::chrono::steady_clock::now();
    const double recordMs = std::chrono::duration<double, std::milli>(trec1 - trec0).count();

    const auto tw0 = std::chrono::steady_clock::now();
    ID3D12CommandList* lists[] = {cl.Get()};
    q->ExecuteCommandLists(1, lists);
    DiagDeviceRemoved(dev.Get(), S_OK, "ExecuteCommandLists");
    CHECK_HR(q->Signal(fence.Get(), 1));
    CHECK_HR(fence->SetEventOnCompletion(1, ev));
    const DWORD wait = WaitForSingleObject(ev, 120000);
    if (wait != WAIT_OBJECT_0) {
        std::fprintf(stderr, "ERROR: GPU wait failed (wait=%lu, lastError=%lu)\n", static_cast<unsigned long>(wait),
                     static_cast<unsigned long>(GetLastError()));
        DiagDeviceRemoved(dev.Get(), S_OK, "WaitForSingleObject(fence)");
        CloseHandle(ev);
        return 1;
    }
    const auto tw1 = std::chrono::steady_clock::now();
    CloseHandle(ev);

    const HRESULT dr = dev->GetDeviceRemovedReason();
    if (FAILED(dr)) {
        std::fprintf(stderr, "ERROR: device removed hr=0x%08X (%s)\n", static_cast<unsigned>(dr),
                     RemovedReasonName(dr));
        DiagDeviceRemoved(dev.Get(), S_OK, "GetDeviceRemovedReason(post-wait)");
        return 1;
    }

    void* qpx = nullptr;
    CHECK_HR(queryReadback->Map(0, nullptr, &qpx));
    const uint64_t tq0 = static_cast<const uint64_t*>(qpx)[0];
    const uint64_t tq1 = static_cast<const uint64_t*>(qpx)[1];
    queryReadback->Unmap(0, nullptr);

    void* px = nullptr;
    CHECK_HR(readback->Map(0, nullptr, &px));
    const size_t kPixels = static_cast<size_t>(kW) * kH;
    const size_t kBytes = kPixels * 4;
    const uint64_t pixelHash = Fnv1a64(static_cast<const uint8_t*>(px), kBytes);
    UINT covered = 0;
    const UINT* px32 = static_cast<const UINT*>(px);
    for (size_t i = 0; i < kPixels; ++i) covered += (px32[i] != 0xff000000u);

    if (!outPath.empty()) {
        FILE* f = nullptr;
        if (fopen_s(&f, outPath.c_str(), "wb") != 0 || !f) {
            std::fprintf(stderr, "ERROR: cannot open output '%s'\n", outPath.c_str());
            readback->Unmap(0, nullptr);
            return 1;
        }
        const size_t wr = fwrite(px, 1, kBytes, f);
        fclose(f);
        readback->Unmap(0, nullptr);
        if (wr != kBytes) {
            std::fprintf(stderr, "ERROR: short write to '%s'\n", outPath.c_str());
            return 1;
        }
    } else {
        readback->Unmap(0, nullptr);
    }

    const double gpuMsTotal = (SUCCEEDED(hrFreq) && tsFreq != 0)
                                  ? static_cast<double>(tq1 - tq0) * 1000.0 / static_cast<double>(tsFreq)
                                  : 0.0;
    const double gpuUsPerDispatch = measuredFrames ? gpuMsTotal * 1000.0 / static_cast<double>(measuredFrames) : 0.0;
    const double cpuMsTotal = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double cpuUsPerDispatch = measuredFrames ? cpuMsTotal * 1000.0 / static_cast<double>(measuredFrames) : 0.0;
    const double wallMsTotal = std::chrono::duration<double, std::milli>(tw1 - tw0).count();

    unsigned iqErrors = 0;
    unsigned iqWarnings = 0;
    CollectInfoQueue(false, iqErrors, iqWarnings);

    if (coldMode) {
        const double firstDispatchGpuMs = gpuMsTotal;
        std::printf(
            "{\"mode\":\"cold\",\"adapter\":\"%s\",\"adapter_name\":\"%s\",\"MeshShaderTier\":%u,"
            "\"HighestShaderModel\":\"0x%x\",\"grid_x\":%u,\"grid_y\":%u,"
            "\"d3d12_dll\":\"%s\",\"shader\":\"%s\",\"ps_shader\":\"%s\","
            "\"dispatch_mode\":\"%s\",\"indirect_max_count\":%u,\"indirect_count_buffer\":%s,"
            "\"indirect_prefix_root_constant\":%s,"
            "\"indirect_count_value\":%u,\"indirect_args_offset\":%llu,\"indirect_count_offset\":%llu,"
            "\"indirect_count_heap\":\"%s\",\"dispatches\":%u,\"warmup\":%u,"
            "\"timestamp_freq\":%llu,\"timestamp_start\":%llu,\"timestamp_end\":%llu,"
            "\"pso_count\":%u,"
            "\"pso_create_ms\":%.6f,\"pso_create_ms_per_pso\":%.6f,\"pso_create_ms_each\":[%s],"
            "\"record_ms\":%.6f,\"first_frame_ms\":%.6f,"
            "\"first_dispatch_gpu_ms\":%.6f,"
            "\"gpu_ms_total\":%.6f,\"gpu_us_per_dispatch\":%.6f,\"gpu_ms_per_dispatch\":%.6f,"
            "\"cpu_ms_total\":%.6f,\"cpu_us_per_dispatch\":%.6f,\"wall_ms_total\":%.6f,"
            "\"pixel_hash\":\"0x%016llx\",\"covered_pixels\":%u,\"pixels_total\":%zu,"
            "\"d3d12_debug_layer\":%s,\"d3d12_infoqueue_errors\":%u,\"d3d12_infoqueue_warnings\":%u,"
            "\"out\":\"%s\"}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm, GX, GY,
            JsonEscape(d3dPath).c_str(), JsonEscape(msFile).c_str(), JsonEscape(psFile).c_str(),
            JsonEscape(dispatchMode).c_str(), indirectMaxCount, indirectCountBuffer ? "true" : "false",
            indirectPrefixRootConst ? "true" : "false", indirectCountValue,
            static_cast<unsigned long long>(indirectArgsOffset),
            static_cast<unsigned long long>(indirectCountOffset), JsonEscape(indirectCountHeap).c_str(),
            measuredFrames,
            warmup, static_cast<unsigned long long>(tsFreq), static_cast<unsigned long long>(tq0),
            static_cast<unsigned long long>(tq1), psoCount, psoCreateMs, psoCreateMsPerPso,
            psoCreateEachJson.c_str(), recordMs, wallMsTotal, firstDispatchGpuMs,
            gpuMsTotal, gpuUsPerDispatch, gpuUsPerDispatch / 1000.0, cpuMsTotal, cpuUsPerDispatch, wallMsTotal,
            static_cast<unsigned long long>(pixelHash), covered, kPixels,
            g_debugLayerEnabled ? "true" : "false", iqErrors, iqWarnings, JsonEscape(outPath).c_str());
    } else {
        std::printf(
            "{\"mode\":\"direct\",\"adapter\":\"%s\",\"adapter_name\":\"%s\",\"MeshShaderTier\":%u,"
            "\"HighestShaderModel\":\"0x%x\",\"grid_x\":%u,\"grid_y\":%u,"
            "\"d3d12_dll\":\"%s\",\"shader\":\"%s\",\"ps_shader\":\"%s\","
            "\"dispatch_mode\":\"%s\",\"indirect_max_count\":%u,\"indirect_count_buffer\":%s,"
            "\"indirect_prefix_root_constant\":%s,"
            "\"indirect_count_value\":%u,\"indirect_args_offset\":%llu,\"indirect_count_offset\":%llu,"
            "\"indirect_count_heap\":\"%s\",\"dispatches\":%u,\"warmup\":%u,"
            "\"timestamp_freq\":%llu,\"timestamp_start\":%llu,\"timestamp_end\":%llu,"
            "\"gpu_ms_total\":%.6f,\"gpu_us_per_dispatch\":%.6f,\"gpu_ms_per_dispatch\":%.6f,"
            "\"cpu_ms_total\":%.6f,\"cpu_us_per_dispatch\":%.6f,\"wall_ms_total\":%.6f,"
            "\"pixel_hash\":\"0x%016llx\",\"covered_pixels\":%u,\"pixels_total\":%zu,"
            "\"d3d12_debug_layer\":%s,\"d3d12_infoqueue_errors\":%u,\"d3d12_infoqueue_warnings\":%u,"
            "\"out\":\"%s\"}\n",
            JsonEscape(adapterMode).c_str(), JsonEscape(adapterName).c_str(), meshTier, highestSm, GX, GY,
            JsonEscape(d3dPath).c_str(), JsonEscape(msFile).c_str(), JsonEscape(psFile).c_str(),
            JsonEscape(dispatchMode).c_str(), indirectMaxCount, indirectCountBuffer ? "true" : "false",
            indirectPrefixRootConst ? "true" : "false", indirectCountValue,
            static_cast<unsigned long long>(indirectArgsOffset),
            static_cast<unsigned long long>(indirectCountOffset), JsonEscape(indirectCountHeap).c_str(), frames,
            warmup,
            static_cast<unsigned long long>(tsFreq), static_cast<unsigned long long>(tq0),
            static_cast<unsigned long long>(tq1), gpuMsTotal, gpuUsPerDispatch, gpuUsPerDispatch / 1000.0,
            cpuMsTotal, cpuUsPerDispatch, wallMsTotal, static_cast<unsigned long long>(pixelHash), covered,
            kPixels, g_debugLayerEnabled ? "true" : "false", iqErrors, iqWarnings, JsonEscape(outPath).c_str());
    }
    std::fflush(stdout);
    return 0;
}

int main(int argc, char** argv) {
    const int rc = RunHarness(argc, argv);
    unsigned errors = 0;
    unsigned warnings = 0;
    CollectInfoQueue(true, errors, warnings);
    if (g_debugRequested || g_debugLayerEnabled || g_infoQueue) {
        std::fprintf(stderr,
                     "[d3d12-debug] debug_layer=%d dred=%d errors=%u warnings=%u "
                     "d3d12_infoqueue_errors=%u d3d12_infoqueue_warnings=%u\n",
                     g_debugLayerEnabled ? 1 : 0, g_dredEnabled ? 1 : 0, errors, warnings, errors, warnings);
        std::fflush(stderr);
    }
    if (rc == 0 && errors > 0) return 3;
    return rc;
}
