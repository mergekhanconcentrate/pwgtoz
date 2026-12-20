// Test GPU real con Debug Layer para hotfix v0.10.5 (Bloque 2, paridad Rust
// v0.10.6 `gpu_block2_topo_debug_layer`):
//  (a) CL normal VS+PS con FUSION+TOPO on y ciclos Reset/Close repetidos:
//      Close()==S_OK (sin 0x80004005) y hooks validos en cada vtable.
//  (b) TopologyCache miss/compact con el caso forense v0.10.5 (x=130,
//      max_prims=128, bytes=100608, compact=true), presupuesto 1 MiB, 6 misses
//      consecutivos con invalidacion + retencion deferred, fail-safe Enhanced
//      Barriers y hit con promocion de pendingRb; evictions sin hang.
//  (c) PSO convertido con root signature con todos los DENY_* (Bloque 3):
//      se prepara; si el Bloque 3 no esta portado se registra nota y se omite
//      sin fallar.
// ID3D12InfoQueue 0 errores / 0 warnings. Sin D3D12/Debug Layer/DXC: SKIP exit 0.
#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/stream.h"
#include "../../src/proxy/topo_cache.h"
#include "../../src/proxy/track.h"
#include "../../src/dxil/dxc_com.h"

namespace mh::proxy_test {
void HookCommandList(void* obj);
bool ClCoreHooksInstalled(void* obj);
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0105_topo_debug_layer: %s\n", what);
        ++g_failures;
    }
}

// ---------------------------------------------------------------------------
// Wrappers reales COM -> EmuDeviceOps / EmuClOps (patron Rust)
// ---------------------------------------------------------------------------
HRESULT WrapCreateComputePso(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid, void** out) {
    if (!dev || !d || !out) return E_POINTER;
    return dev->CreateComputePipelineState(d, riid, out);
}

HRESULT WrapCreateGfxPso(ID3D12Device2* dev2, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID riid, void** out) {
    if (!dev2 || !d || !out) return E_POINTER;
    return dev2->CreatePipelineState(d, riid, out);
}

HRESULT WrapCreateBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
                         D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
    if (!dev || !out) return E_POINTER;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(out));
}

HRESULT WrapCreateRootSignature(ID3D12Device* dev, UINT nodeMask, const void* blob, SIZE_T len, REFIID riid,
                                void** out) {
    if (!dev || !blob || !out) return E_POINTER;
    return dev->CreateRootSignature(nodeMask, blob, len, riid, out);
}

HRESULT WrapCreateCommandSignature(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                   ID3D12RootSignature* rootSig, REFIID riid, void** out) {
    if (!dev || !desc || !out) return E_POINTER;
    return dev->CreateCommandSignature(desc, rootSig, riid, out);
}

void STDMETHODCALLTYPE WrapResourceBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    cl->ResourceBarrier(n, b);
}
void STDMETHODCALLTYPE WrapSetPipelineState(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    cl->SetPipelineState(pso);
}
void STDMETHODCALLTYPE WrapSetComputeRs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    cl->SetComputeRootSignature(rs);
}
void STDMETHODCALLTYPE WrapSetGraphicsRs(ID3D12GraphicsCommandList* cl, ID3D12RootSignature* rs) {
    cl->SetGraphicsRootSignature(rs);
}
void STDMETHODCALLTYPE WrapSetComputeTable(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetComputeRootDescriptorTable(idx, h);
}
void STDMETHODCALLTYPE WrapSetGraphicsTable(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    cl->SetGraphicsRootDescriptorTable(idx, h);
}
void STDMETHODCALLTYPE WrapSetComputeConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num, const void* data,
                                            UINT off) {
    cl->SetComputeRoot32BitConstants(idx, num, data, off);
}
void STDMETHODCALLTYPE WrapSetGraphicsConsts(ID3D12GraphicsCommandList* cl, UINT idx, UINT num, const void* data,
                                             UINT off) {
    cl->SetGraphicsRoot32BitConstants(idx, num, data, off);
}
void STDMETHODCALLTYPE WrapSetComputeCbv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootConstantBufferView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsCbv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootConstantBufferView(idx, va);
}
void STDMETHODCALLTYPE WrapSetComputeSrv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootShaderResourceView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsSrv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootShaderResourceView(idx, va);
}
void STDMETHODCALLTYPE WrapSetComputeUav(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetComputeRootUnorderedAccessView(idx, va);
}
void STDMETHODCALLTYPE WrapSetGraphicsUav(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    cl->SetGraphicsRootUnorderedAccessView(idx, va);
}
void STDMETHODCALLTYPE WrapIaIndexBuffer(ID3D12GraphicsCommandList* cl, const D3D12_INDEX_BUFFER_VIEW* v) {
    cl->IASetIndexBuffer(v);
}
void STDMETHODCALLTYPE WrapIaTopology(ID3D12GraphicsCommandList* cl, D3D12_PRIMITIVE_TOPOLOGY topo) {
    cl->IASetPrimitiveTopology(topo);
}
void STDMETHODCALLTYPE WrapDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z) { cl->Dispatch(x, y, z); }
void STDMETHODCALLTYPE WrapDrawInstanced(ID3D12GraphicsCommandList* cl, UINT v, UINT i, UINT sv, UINT si) {
    cl->DrawInstanced(v, i, sv, si);
}
void STDMETHODCALLTYPE WrapDrawIndexedInstanced(ID3D12GraphicsCommandList* cl, UINT ic, UINT ii, UINT si, INT bv,
                                                UINT sinst) {
    cl->DrawIndexedInstanced(ic, ii, si, bv, sinst);
}
void STDMETHODCALLTYPE WrapExecuteIndirect(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT maxCount,
                                           ID3D12Resource* args, UINT64 argsOff, ID3D12Resource* cnt, UINT64 cntOff) {
    cl->ExecuteIndirect(sig, maxCount, args, argsOff, cnt, cntOff);
}
void STDMETHODCALLTYPE WrapCopyBufferRegion(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT64 dstOff,
                                            ID3D12Resource* src, UINT64 srcOff, UINT64 n) {
    cl->CopyBufferRegion(dst, dstOff, src, srcOff, n);
}

mh::emu::EmuDeviceOps DeviceOps() {
    mh::emu::EmuDeviceOps o{};
    o.createComputePso = &WrapCreateComputePso;
    o.createGfxPso = &WrapCreateGfxPso;
    o.createBuffer = &WrapCreateBuffer;
    o.createRootSignature = &WrapCreateRootSignature;
    o.createCommandSignature = &WrapCreateCommandSignature;
    return o;
}

mh::emu::EmuClOps ClOps() {
    mh::emu::EmuClOps o{};
    o.resourceBarrier = &WrapResourceBarrier;
    o.setPipelineState = &WrapSetPipelineState;
    o.setComputeRootSignature = &WrapSetComputeRs;
    o.setGraphicsRootSignature = &WrapSetGraphicsRs;
    o.setComputeRootDescriptorTable = &WrapSetComputeTable;
    o.setGraphicsRootDescriptorTable = &WrapSetGraphicsTable;
    o.setComputeRoot32BitConstants = &WrapSetComputeConsts;
    o.setGraphicsRoot32BitConstants = &WrapSetGraphicsConsts;
    o.setComputeRootConstantBufferView = &WrapSetComputeCbv;
    o.setGraphicsRootConstantBufferView = &WrapSetGraphicsCbv;
    o.setComputeRootShaderResourceView = &WrapSetComputeSrv;
    o.setGraphicsRootShaderResourceView = &WrapSetGraphicsSrv;
    o.setComputeRootUnorderedAccessView = &WrapSetComputeUav;
    o.setGraphicsRootUnorderedAccessView = &WrapSetGraphicsUav;
    o.iasetIndexBuffer = &WrapIaIndexBuffer;
    o.iasetPrimitiveTopology = &WrapIaTopology;
    o.dispatch = &WrapDispatch;
    o.drawInstanced = &WrapDrawInstanced;
    o.drawIndexedInstanced = &WrapDrawIndexedInstanced;
    o.executeIndirect = &WrapExecuteIndirect;
    o.copyBufferRegion = &WrapCopyBufferRegion;
    o.createBuffer = &WrapCreateBuffer;
    o.createCommandSignature = &WrapCreateCommandSignature;
    o.createComputePso = &WrapCreateComputePso;
    o.createGfxPso = &WrapCreateGfxPso;
    o.createRootSignature = &WrapCreateRootSignature;
    return o;
}

template <typename T>
void AppendSub(std::vector<char>& out, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& val) {
    const size_t total = mh::SubObjSizeOf<T>();
    const size_t base = out.size();
    out.resize(base + total, 0);
    mh::SubObj<T> s{};
    s.type = type;
    s.inner = val;
    static_assert(sizeof(s) <= mh::SubObjSizeOf<T>(), "SubObj cabe en su tamano alineado");
    std::memcpy(out.data() + base, &s, sizeof(s));
}

D3D12_RASTERIZER_DESC DefaultRasterizer() {
    D3D12_RASTERIZER_DESC r{};
    r.FillMode = D3D12_FILL_MODE_SOLID;
    r.CullMode = D3D12_CULL_MODE_BACK;
    r.FrontCounterClockwise = FALSE;
    r.DepthBias = 0;
    r.DepthBiasClamp = 0.0f;
    r.SlopeScaledDepthBias = 0.0f;
    r.DepthClipEnable = TRUE;
    r.MultisampleEnable = FALSE;
    r.AntialiasedLineEnable = FALSE;
    r.ForcedSampleCount = 0;
    r.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    return r;
}

D3D12_BLEND_DESC DefaultBlend() {
    D3D12_BLEND_DESC b{};
    b.AlphaToCoverageEnable = FALSE;
    b.IndependentBlendEnable = FALSE;
    for (auto& rt : b.RenderTarget) {
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = 0;
    }
    b.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return b;
}

D3D12_DEPTH_STENCIL_DESC DefaultDepthDisabled() {
    D3D12_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = FALSE;
    d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    d.StencilEnable = FALSE;
    d.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    d.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    for (auto* face : {&d.FrontFace, &d.BackFace}) {
        face->StencilFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        face->StencilPassOp = D3D12_STENCIL_OP_KEEP;
        face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return d;
}

D3D12_RT_FORMAT_ARRAY DefaultRtFormats() {
    D3D12_RT_FORMAT_ARRAY rtf{};
    rtf.NumRenderTargets = 1;
    rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    return rtf;
}

template <typename FnSerialize>
std::vector<uint8_t> SerializeRs(FnSerialize serialize, const D3D12_ROOT_PARAMETER1* params, UINT nParams,
                                 D3D12_ROOT_SIGNATURE_FLAGS flags) {
    std::vector<uint8_t> out;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1.NumParameters = nParams;
    vd.Desc_1_1.pParameters = params;
    vd.Desc_1_1.NumStaticSamplers = 0;
    vd.Desc_1_1.pStaticSamplers = nullptr;
    vd.Desc_1_1.Flags = flags;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = serialize(&vd, &blob, &err);
    if (SUCCEEDED(hr) && blob) {
        const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
        out.assign(p, p + blob->GetBufferSize());
    } else if (err && err->GetBufferPointer()) {
        std::fprintf(stderr, "[v0105-gpu-topo-debug] SerializeRs err: %s\n",
                     static_cast<const char*>(err->GetBufferPointer()));
    }
    if (blob) blob->Release();
    if (err) err->Release();
    return out;
}

std::string ReadAllFile(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void CheckInfoQueue(ID3D12InfoQueue* iq, const char* label) {
    if (!iq) return;
    unsigned errors = 0;
    unsigned warnings = 0;
    const UINT64 total = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < total; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) continue;
        std::vector<uint8_t> buf(static_cast<size_t>(len));
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)) || !msg) continue;
        const int sev = static_cast<int>(msg->Severity);
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) ++errors;
        else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) ++warnings;
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            std::string desc;
            if (msg->pDescription && msg->DescriptionByteLength > 0) {
                desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
            }
            std::fprintf(stderr, "[v0105-gpu-topo-debug] %s severity=%d id=%d desc=%s\n", label, sev,
                         static_cast<int>(msg->ID), desc.c_str());
        }
    }
    char what[160];
    std::snprintf(what, sizeof what, "GPU (%s): ID3D12InfoQueue 0 errores", label);
    Check(errors == 0, what);
    std::snprintf(what, sizeof what, "GPU (%s): ID3D12InfoQueue 0 warnings", label);
    Check(warnings == 0, what);
    iq->ClearStoredMessages();
}

bool WaitFence(ID3D12Fence* fence, uint64_t value) {
    if (!fence) return false;
    const ULONGLONG deadline = GetTickCount64() + 20000ull;
    for (;;) {
        if (fence->GetCompletedValue() >= value) return true;
        if (GetTickCount64() > deadline) return false;
        Sleep(1);
    }
}

const char* kNormalVs = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    o.pos = float4(0.0, 0.0, 0.0, 1.0);
    return o;
}
)";

const char* kNormalPs = R"(
struct PSIn { float4 pos : SV_Position; };
float4 main(PSIn i) : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }
)";

const char* kTopoMs = R"(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(64, 126);
    if (gtid < 64) {
        VSOut v;
        v.pos = float4(gtid * 0.01, gid * 0.01, 0.5, 1.0);
        v.nrm = float3(0, 0, 1);
        verts[gtid] = v;
    }
    if (gtid < 126) {
        tris[gtid] = uint3(gtid % 64, (gtid + 1) % 64, (gtid + 2) % 64);
    }
}
)";

const char* kTopoPs = R"(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target { return float4(i.nrm * 0.5 + 0.5, 1.0); }
)";

}  // namespace

int test_v0105_gpu_topo_debug_layer_main() {
#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
    std::printf("test_v0105_gpu_topo_debug_layer: SKIP (built sin DXIL/DXC)\n");
    return 0;
#else
    g_failures = 0;
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (SystemDirectory)\n");
        return 0;
    }
    std::wstring d3dPath(sys);
    d3dPath += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(d3dPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(d3dPath.c_str());
    if (!mod) {
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (System32\\d3d12.dll no cargable)\n");
        return 0;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using FnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    using FnSerializeVrs = PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE;
    using FnCreateDeser = PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER;
    auto createDevice = reinterpret_cast<FnCreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateDevice")));
    auto getDebugInterface = reinterpret_cast<FnGetDebugInterface>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetDebugInterface")));
    auto serializeVrs = reinterpret_cast<FnSerializeVrs>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12SerializeVersionedRootSignature")));
    auto createDeser = reinterpret_cast<FnCreateDeser>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    if (!createDevice || !getDebugInterface || !serializeVrs || !createDeser) {
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (exports D3D12 incompletos)\n");
        return 0;
    }

    ID3D12Debug* debug = nullptr;
    HRESULT hr = getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
    if (FAILED(hr) || !debug) {
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (Debug Layer no disponible hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    debug->EnableDebugLayer();
    debug->Release();

    // Compilar shaders antes de crear dispositivo (SKIP limpio si no hay DXC).
    std::vector<uint8_t> vsNormal, psNormal, msTopo, psTopo;
    std::string dxcErr;
    if (mh::dxil::dxc::CompileHlsl(kNormalVs, L"vs_6_0", &vsNormal, &dxcErr) != 0 ||
        mh::dxil::dxc::CompileHlsl(kNormalPs, L"ps_6_0", &psNormal, &dxcErr) != 0 ||
        mh::dxil::dxc::CompileHlsl(kTopoMs, L"ms_6_5", &msTopo, &dxcErr) != 0 ||
        mh::dxil::dxc::CompileHlsl(kTopoPs, L"ps_6_5", &psTopo, &dxcErr) != 0) {
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (DXC no disponible: %s)\n", dxcErr.c_str());
        return 0;
    }

    // Entorno del motor antes de cualquier llamada (statics leen una vez).
    wchar_t tempBase[MAX_PATH] = {};
    const DWORD tn = GetTempPathW(MAX_PATH, tempBase);
    if (!tn || tn + 32 >= MAX_PATH) {
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (GetTempPathW)\n");
        return 0;
    }
    std::filesystem::path tempRoot =
        std::filesystem::path(tempBase) / (L"mh_gpu_topo_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);
    if (ec) {
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (temp dir)\n");
        return 0;
    }
    const std::wstring logDir = tempRoot.wstring();
    const std::wstring cacheDir = (tempRoot / L"cache" / L"translated").wstring();
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", cacheDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", L"auto");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", nullptr);

    mh::emu::SetRootSigApi(serializeVrs, createDeser);
    (void)mh::LogInit(logDir, false, false, std::wstring(), true);
    mh::emu::Init(logDir, logDir, logDir);

    ID3D12Device* dev = nullptr;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev));
        if (SUCCEEDED(hr) && dev) break;
    }
    if (FAILED(hr) || !dev) {
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (sin dispositivo D3D12 hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    ID3D12InfoQueue* iq = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&iq))) || !iq) {
        dev->Release();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (ID3D12InfoQueue no disponible)\n");
        return 0;
    }
    mh::emu::SetDeviceNative16(dev, true);
    ID3D12Device2* dev2 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev2))) || !dev2) {
        iq->Release();
        dev->Release();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("test_v0105_gpu_topo_debug_layer: SKIP (sin ID3D12Device2)\n");
        return 0;
    }

    // -----------------------------------------------------------------------
    // (a) PSO normal VS+PS + ciclos Reset/Close con hooks del proxy
    // -----------------------------------------------------------------------
    {
        const std::vector<uint8_t> rsBlob =
            SerializeRs(serializeVrs, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
        Check(!rsBlob.empty(), "GPU (a): serializar root signature normal");
        ID3D12RootSignature* normalRs = nullptr;
        if (!rsBlob.empty()) {
            hr = dev->CreateRootSignature(0, rsBlob.data(), rsBlob.size(), IID_PPV_ARGS(&normalRs));
            Check(SUCCEEDED(hr) && normalRs, "GPU (a): CreateRootSignature normal");
        }
        std::vector<char> stream;
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
        D3D12_INPUT_LAYOUT_DESC inputLayout{};
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, inputLayout);
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, normalRs);
        D3D12_SHADER_BYTECODE vsBc{vsNormal.data(), vsNormal.size()};
        D3D12_SHADER_BYTECODE psBc{psNormal.data(), psNormal.size()};
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsBc);
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                  D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        D3D12_PIPELINE_STATE_STREAM_DESC sd{};
        sd.SizeInBytes = stream.size();
        sd.pPipelineStateSubobjectStream = stream.data();
        ID3D12PipelineState* normalPso = nullptr;
        hr = dev2->CreatePipelineState(&sd, IID_PPV_ARGS(&normalPso));
        Check(SUCCEEDED(hr) && normalPso, "GPU (a): CreatePipelineState normal VS+PS");
        if (normalRs && normalPso) {
            ID3D12CommandAllocator* alloc = nullptr;
            hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
            Check(SUCCEEDED(hr) && alloc, "GPU (a): CreateCommandAllocator");
            ID3D12GraphicsCommandList* cl = nullptr;
            if (alloc) {
                hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl));
            }
            Check(SUCCEEDED(hr) && cl, "GPU (a): CreateCommandList");
            if (alloc && cl) {
                // Hook real del proxy (clona vtable de imagen a copia privada).
                mh::proxy_test::HookCommandList(cl);
                Check(mh::proxy_test::ClCoreHooksInstalled(cl), "GPU (a): hooks core instalados");
                for (int iter = 0; iter < 4; ++iter) {
                    mh::track::OnCmdReset(cl, nullptr);
                    mh::track::OnCmdSetPso(cl, normalPso);
                    mh::track::OnCmdSetRootSignature(cl, true, normalRs);
                    const HRESULT chr = cl->Close();
                    char what[96];
                    std::snprintf(what, sizeof what, "GPU (a): iter=%d Close()==S_OK (sin 0x80004005)", iter);
                    Check(chr == S_OK, what);
                    mh::track::OnCmdClose(cl);
                    Check(mh::proxy_test::ClCoreHooksInstalled(cl),
                          "GPU (a): hooks validos tras Close (vtable re-hookeada)");
                    if (iter < 3) {
                        Check(SUCCEEDED(alloc->Reset()), "GPU (a): allocator Reset");
                        Check(SUCCEEDED(cl->Reset(alloc, normalPso)), "GPU (a): CL Reset");
                        Check(mh::proxy_test::ClCoreHooksInstalled(cl),
                              "GPU (a): hooks validos tras Reset");
                    }
                }
                cl->Release();
            }
            if (alloc) alloc->Release();
        }
        if (normalPso) normalPso->Release();
        if (normalRs) normalRs->Release();
        CheckInfoQueue(iq, "a");
    }

    // -----------------------------------------------------------------------
    // (b) TopologyCache forense x=130 / max_prims=128 / bytes=100608 / compact
    // -----------------------------------------------------------------------
    // Hotfix v0.10.5 (Bloque 3): root signature del juego con TODOS los DENY_*.
    const D3D12_ROOT_SIGNATURE_FLAGS allDenyRootFlags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS);
    Check(static_cast<uint32_t>(allDenyRootFlags) == 0x33Eu, "GPU (b): DENY_* == 0x33e");
    {
        D3D12_ROOT_PARAMETER1 param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 1;
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 4;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const std::vector<uint8_t> gameBlob = SerializeRs(serializeVrs, &param, 1, allDenyRootFlags);
        Check(!gameBlob.empty(), "GPU (b): serializar root signature juego con DENY_*");
        mh::emu::RootSigRewrite rw;
        Check(!gameBlob.empty() &&
                  mh::emu::BuildRootSignatureVariants(gameBlob.data(), gameBlob.size(), rw, false) &&
                  rw.rewriteGfx && !rw.gfxBlob.empty() && !rw.computeBlob.empty(),
              "GPU (b): BuildRootSignatureVariants");
        Check(rw.origFlags == 0x33Eu, "GPU (b): origFlags DENY_* preservados");
        Check(rw.gfxFlags == 0x1u, "GPU (b): gfxFlags limpia DENY_* y anade ALLOW_IA");
        // compute solo conserva heap flags (0 para esta RS).
        Check(rw.computeFlags == 0u, "GPU (b): computeFlags sin DENY_*/ALLOW_IA");
        ID3D12RootSignature* gameRs = nullptr;
        if (!gameBlob.empty()) {
            hr = dev->CreateRootSignature(0, gameBlob.data(), gameBlob.size(), IID_PPV_ARGS(&gameRs));
            Check(SUCCEEDED(hr) && gameRs, "GPU (b): CreateRootSignature juego");
        }
        ID3D12RootSignature* gfxAux = nullptr;
        ID3D12RootSignature* computeAux = nullptr;
        if (gameRs && rw.rewriteGfx) {
            hr = dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(), IID_PPV_ARGS(&gfxAux));
            Check(SUCCEEDED(hr) && gfxAux, "GPU (b): CreateRootSignature gfx aux");
            hr = dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                          IID_PPV_ARGS(&computeAux));
            Check(SUCCEEDED(hr) && computeAux, "GPU (b): CreateRootSignature compute aux");
        }
        if (gameRs) {
            mh::emu::RegisterRootSignatureExt(gameRs, 0, gameBlob.data(), gameBlob.size(), rw, gfxAux, computeAux);
            // RegisterRootSignatureExt adopta las refs de los aux.
            gfxAux = nullptr;
            computeAux = nullptr;
        }
        if (gfxAux) gfxAux->Release();
        if (computeAux) computeAux->Release();

        // Stream mesh plausible (MS + PS + RS con estado POD por defecto).
        std::vector<char> stream;
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
        D3D12_SHADER_BYTECODE msBc{msTopo.data(), msTopo.size()};
        D3D12_SHADER_BYTECODE psBc{psTopo.data(), psTopo.size()};
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
        AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, gameRs);
        D3D12_PIPELINE_STATE_STREAM_DESC sd{};
        sd.SizeInBytes = stream.size();
        sd.pPipelineStateSubobjectStream = stream.data();
        mh::StreamView sv(&sd);
        Check(sv.ok, "GPU (b): StreamView mesh parsea");

        const mh::emu::EmuDeviceOps devOps = DeviceOps();
        const mh::emu::EmuClOps clOps = ClOps();
        void* outPso = nullptr;
        hr = mh::emu::HandleCreateMeshPipelineState(dev2, sv, &sd, __uuidof(ID3D12PipelineState), &outPso, devOps);
        Check(SUCCEEDED(hr) && outPso != nullptr, "GPU (b): HandleCreateMeshPipelineState (auto-FAST)");

        ID3D12CommandQueue* queue = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qd.NodeMask = 0;
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        Check(SUCCEEDED(hr) && queue, "GPU (b): CreateCommandQueue");
        ID3D12CommandAllocator* alloc = nullptr;
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        Check(SUCCEEDED(hr) && alloc, "GPU (b): CreateCommandAllocator");
        ID3D12GraphicsCommandList6* cl = nullptr;
        if (alloc) {
            hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                        __uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&cl));
        }
        Check(SUCCEEDED(hr) && cl, "GPU (b): CreateCommandList6");
        ID3D12Fence* waitFence = nullptr;
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&waitFence));
        Check(SUCCEEDED(hr) && waitFence, "GPU (b): CreateFence(wait)");

        if (gameRs && outPso && queue && alloc && cl && waitFence) {
            auto clBase = static_cast<ID3D12GraphicsCommandList*>(cl);
            // Slot 10 de ID3D12CommandQueueVtbl = ExecuteCommandLists (paridad Rust).
            void** qvt = *reinterpret_cast<void***>(queue);
            auto origExec = reinterpret_cast<mh::emu::PFN_QueueExecuteCommandLists>(qvt[10]);

            auto resetTracking = [&]() {
                mh::track::OnCmdReset(cl, nullptr);
                mh::track::OnCmdSetPso(cl, outPso);
                mh::track::OnCmdSetRootSignature(cl, true, gameRs);
                UINT val = 4u;
                mh::track::OnCmdRootConstN(cl, true, 0, 1, &val, 0);
            };
            auto submitAndWait = [&](uint64_t value, const char* label) {
                char what[128];
                std::snprintf(what, sizeof what, "GPU (b): %s Close()==S_OK", label);
                Check(clBase->Close() == S_OK, what);
                ID3D12CommandList* lists[] = {static_cast<ID3D12CommandList*>(cl)};
                mh::emu::HandleExecuteCommandLists(queue, 1, lists, origExec);
                const HRESULT shr = queue->Signal(waitFence, value);
                std::snprintf(what, sizeof what, "GPU (b): %s Signal wait fence", label);
                Check(SUCCEEDED(shr), what);
                std::snprintf(what, sizeof what, "GPU (b): %s fence completa (sin DEVICE_HUNG)", label);
                Check(WaitFence(waitFence, value), what);
                const HRESULT rr = dev->GetDeviceRemovedReason();
                std::snprintf(what, sizeof what, "GPU (b): %s device no removido (0x%08x)", label,
                              static_cast<unsigned>(rr));
                Check(SUCCEEDED(rr), what);
            };
            auto resetListAndAlloc = [&](const char* label) {
                char what[128];
                std::snprintf(what, sizeof what, "GPU (b): %s alloc Reset", label);
                Check(SUCCEEDED(alloc->Reset()), what);
                std::snprintf(what, sizeof what, "GPU (b): %s CL Reset", label);
                Check(SUCCEEDED(clBase->Reset(alloc, nullptr)), what);
                mh::emu::OnClReset(cl);
                resetTracking();
            };

            resetTracking();

            // 1) 6 misses forenses consecutivos (invalidacion global fuerza miss
            //    y retencion diferida hasta completar el fence de submission).
            for (int i = 0; i < 6; ++i) {
                const bool drawn = mh::emu::HandleDispatchMesh(cl, 130, 1, 1, clOps);
                char what[96];
                std::snprintf(what, sizeof what, "GPU (b): miss forense iter=%d x=130", i);
                Check(drawn, what);
                mh::emu::NotifyResourceMutated(0);
            }
            submitAndWait(1, "forense6");
            resetListAndAlloc("post_forense6");

            // 2) Fail-safe Enhanced Barriers: TopologyCache omitido -> FAST dinamico.
            mh::track::OnClEnhancedBarrier(cl);
            Check(mh::emu::HandleDispatchMesh(cl, 4, 1, 1, clOps),
                  "GPU (b): enhanced_barriers fallback FAST dinamico emite");
            submitAndWait(2, "enhanced_barriers");
            resetListAndAlloc("post_enhanced");

            // 3) Hit + promocion pendingRb (fence completo drena pendientes) y
            //    evictions (varias claves distintas sin invalidar, presupuesto 1 MiB).
            // El ultimo NotifyResourceMutated(0) del bucle anterior invalida al
            // sincronizar: el primer dispatch x=130 es miss; el segundo es hit
            // (pendingRb aun no enviado) y el siguiente tras submit promociona.
            Check(mh::emu::HandleDispatchMesh(cl, 130, 1, 1, clOps), "GPU (b): topo miss previo x=130");
            Check(mh::emu::HandleDispatchMesh(cl, 130, 1, 1, clOps), "GPU (b): topo hit x=130 (sin submit previo)");
            submitAndWait(3, "hit_sin_submit");
            resetListAndAlloc("post_hit_sin_submit");
            Check(mh::emu::HandleDispatchMesh(cl, 130, 1, 1, clOps),
                  "GPU (b): topo hit/promocion pendingRb x=130");
            for (int i = 1; i <= 12; ++i) {
                const UINT cx = static_cast<UINT>(131 + i * 3);
                const bool drawn = mh::emu::HandleDispatchMesh(cl, cx, 1, 1, clOps);
                char what[96];
                std::snprintf(what, sizeof what, "GPU (b): miss/eviction chunk x=%u", cx);
                Check(drawn, what);
            }
            submitAndWait(4, "evictions");
            resetListAndAlloc("post_evictions");

            // 4) (c) Bloque 3 (paridad Rust v0.10.6): root signature original con
            //    TODOS los DENY_* + ALLOW_STREAM_OUTPUT; la variante GFX limpia
            //    todos los DENY y anade ALLOW_IA; el PSO convertido debe crearse
            //    sin driver_pso_failure y con InfoQueue 0 errores/0 warnings.
            {
                D3D12_ROOT_PARAMETER1 denyParam = param;
                const D3D12_ROOT_SIGNATURE_FLAGS denyFlags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
                    allDenyRootFlags | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);
                const std::vector<uint8_t> denyBlob = SerializeRs(serializeVrs, &denyParam, 1, denyFlags);
                mh::emu::RootSigRewrite denyRw;
                const bool denyBuilt =
                    !denyBlob.empty() &&
                    mh::emu::BuildRootSignatureVariants(denyBlob.data(), denyBlob.size(), denyRw, false);
                Check(denyBuilt && denyRw.rewriteGfx, "GPU (c): BuildRootSignatureVariants DENY_*+STREAM_OUTPUT");
                if (denyBuilt && denyRw.rewriteGfx) {
                    const uint32_t expectedGfx =
                        0x1u | static_cast<uint32_t>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT);
                    Check(denyRw.origFlags == static_cast<uint32_t>(denyFlags) &&
                              denyRw.gfxFlags == expectedGfx,
                          "GPU (c): origFlags/gfxFlags esperados");
                    ID3D12VersionedRootSignatureDeserializer* des = nullptr;
                    const HRESULT desHr = createDeser(
                        denyRw.gfxBlob.data(), denyRw.gfxBlob.size(),
                        __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&des));
                    if (SUCCEEDED(desHr) && des) {
                        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
                        const HRESULT ghr2 =
                            des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
                        if (SUCCEEDED(ghr2) && vd) {
                            const uint32_t f = static_cast<uint32_t>(vd->Desc_1_1.Flags);
                            Check((f & static_cast<uint32_t>(allDenyRootFlags)) == 0u &&
                                      (f & expectedGfx) == expectedGfx,
                                  "GPU (c): gfx blob limpia DENY_* y activa ALLOW_IA+STREAM_OUTPUT");
                        } else {
                            Check(false, "GPU (c): GetRootSignatureDescAtVersion gfx blob");
                        }
                        des->Release();
                    } else {
                        Check(false, "GPU (c): deserializar gfx blob DENY_*");
                        if (des) des->Release();
                    }
                    ID3D12RootSignature* denyGfxAux = nullptr;
                    const HRESULT dhr = dev->CreateRootSignature(0, denyRw.gfxBlob.data(), denyRw.gfxBlob.size(),
                                                                 IID_PPV_ARGS(&denyGfxAux));
                    Check(SUCCEEDED(dhr) && denyGfxAux, "GPU (c): CreateRootSignature gfx DENY_* normalizado");
                    if (SUCCEEDED(dhr) && denyGfxAux) {
                        std::vector<char> dstream;
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
                                  DefaultRtFormats());
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
                        D3D12_INPUT_LAYOUT_DESC il{};
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, il);
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, denyGfxAux);
                        D3D12_SHADER_BYTECODE dvs{vsNormal.data(), vsNormal.size()};
                        D3D12_SHADER_BYTECODE dps{psNormal.data(), psNormal.size()};
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, dvs);
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, dps);
                        AppendSub(dstream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                                  D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
                        D3D12_PIPELINE_STATE_STREAM_DESC dsd{};
                        dsd.SizeInBytes = dstream.size();
                        dsd.pPipelineStateSubobjectStream = dstream.data();
                        ID3D12PipelineState* dpso = nullptr;
                        const HRESULT dphr = dev2->CreatePipelineState(&dsd, IID_PPV_ARGS(&dpso));
                        Check(SUCCEEDED(dphr) && dpso, "GPU (c): PSO convertido con DENY_* se crea");
                        if (dpso) dpso->Release();
                        denyGfxAux->Release();
                    } else if (denyGfxAux) {
                        denyGfxAux->Release();
                    }
                }
            }

            mh::LogFlushBestEffort();
            const char* capText = nullptr;
            std::string capture;
            {
                capture = ReadAllFile(logDir + L"\\capture.jsonl");
                capText = capture.c_str();
            }
            Check(capture.find("topo_cache=miss compact=true bytes=100608") != std::string::npos,
                  "GPU (b): capture registra miss forense bytes=100608");
            Check(capture.find("topo_cache=hit compact=true") != std::string::npos,
                  "GPU (b): capture registra hit (validacion + pendingRb promocionado)");
            Check(capture.find("TopologyCache omitido (enhanced_barriers)") != std::string::npos,
                  "GPU (b): capture registra fail-safe enhanced_barriers");
            Check(capture.find("driver_pso_failure") == std::string::npos,
                  "GPU (b): sin driver_pso_failure inesperado");
            (void)capText;
        }

        if (waitFence) waitFence->Release();
        if (cl) cl->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
        if (gameRs) gameRs->Release();
        CheckInfoQueue(iq, "b");
    }

    if (dev2) dev2->Release();
    if (iq) iq->Release();
    if (dev) dev->Release();
    FreeLibrary(mod);
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", nullptr);
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", nullptr);
    std::filesystem::remove_all(tempRoot, ec);
    if (g_failures == 0) {
        std::printf("test_v0105_gpu_topo_debug_layer: OK (infoqueue_errors=0 warnings=0)\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0105_gpu_topo_debug_layer: %d fallo(s)\n", g_failures);
    return 1;
#endif
}
