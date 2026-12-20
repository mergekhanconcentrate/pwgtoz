// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// Test GPU real con Debug Layer para hotfix v0.10.6 (paridad Rust v0.10.7
// Bloque 3: gpu_block3_root_sig_isolation_debug_layer.rs y
// gpu_block3_root_sig_isolation_topo_off_debug_layer.rs).
//  - Scenario SmallCompactor: RS host 8 params (tables/CBV/consts con
//    visibilidad PIXEL/VERTEX), MS SetMeshOutputCounts(64,126) != max_prims 128
//    => compactor 3 pasos bajo TopologyCache auto.
//  - Scenario BigTrimmed: RS host de 61 DWORDs con variantes recortadas
//    emu_cs_rs/emu_gfx_rs; auto usa TopologyCache (sin compactor), topo off usa
//    la ruta FAST generica.
//  - Tras DispatchMesh, el host escribe SetComputeRoot*(4/5/7) y
//    SetGraphicsRoot*(4/5/7) sin re-llamar Set*RootSignature; la restauracion
//    de estado evita que el driver vea las tablas recortadas.
//  - InfoQueue 0 errores / 0 warnings. SKIP limpio exit 0 sin D3D12/Debug
//    Layer/InfoQueue/DXC.
#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/ms_meta.h"
#include "../../src/proxy/stream.h"
#include "../../src/proxy/track.h"
#include "../../src/dxil/dxc_com.h"

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0106_gpu_block3: %s\n", what);
        ++g_failures;
    }
}

void CheckS(bool cond, const std::string& what) { Check(cond, what.c_str()); }

constexpr UINT kRtSize = 8;
constexpr UINT kReadbackRowPitch = 256;
constexpr UINT64 kReadbackBytes = static_cast<UINT64>(kReadbackRowPitch) * kRtSize;

const char* kHostCs = R"(
[numthreads(1, 1, 1)]
void main() {}
)";

const char* kFullscreenVs = R"(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";

const char* kColorPs = R"(
struct PSIn { float4 pos : SV_Position; };
float4 main(PSIn i) : SV_Target { return float4(0.25, 0.5, 0.75, 1.0); }
)";

const char* kTopoMsCompact = R"(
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

const char* kTopoMsFull = R"(
struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; };
[numthreads(128, 1, 1)]
[outputtopology("triangle")]
void main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
          out vertices VSOut verts[64], out indices uint3 tris[128])
{
    SetMeshOutputCounts(64, 128);
    if (gtid < 64) {
        VSOut v;
        v.pos = float4(gtid * 0.01, gid * 0.01, 0.5, 1.0);
        v.nrm = float3(0, 0, 1);
        verts[gtid] = v;
    }
    if (gtid < 128) {
        tris[gtid] = uint3(gtid % 64, (gtid + 1) % 64, (gtid + 2) % 64);
    }
}
)";

const char* kTopoPs = R"(
struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; };
float4 main(PSIn i) : SV_Target { return float4(i.nrm * 0.5 + 0.5, 1.0); }
)";

enum class ScenarioKind { SmallCompactor, BigTrimmed };

const char* KindLabel(ScenarioKind kind) {
    return kind == ScenarioKind::SmallCompactor ? "block3_small_compactor" : "block3_big_trimmed";
}

struct ParamSpec {
    D3D12_ROOT_PARAMETER_TYPE typ = D3D12_ROOT_PARAMETER_TYPE_CBV;
    UINT reg = 0;
    UINT num = 0;
    D3D12_SHADER_VISIBILITY vis = D3D12_SHADER_VISIBILITY_ALL;
};

std::vector<ParamSpec> ParamSpecs(ScenarioKind kind, bool forGfx) {
    const D3D12_SHADER_VISIBILITY visAll = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_SHADER_VISIBILITY visPix = forGfx ? D3D12_SHADER_VISIBILITY_PIXEL : visAll;
    const D3D12_SHADER_VISIBILITY visVtx = forGfx ? D3D12_SHADER_VISIBILITY_VERTEX : visAll;
    const auto T = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    const auto C = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    const auto B = D3D12_ROOT_PARAMETER_TYPE_CBV;
    if (kind == ScenarioKind::SmallCompactor) {
        return {
            {T, 0, 0, visAll}, {B, 0, 0, visAll}, {C, 1, 4, visAll}, {T, 1, 0, visPix},
            {T, 2, 0, visAll}, {C, 2, 4, visAll}, {B, 3, 0, visVtx}, {B, 4, 0, visAll},
        };
    }
    return {
        {C, 0, 12, visAll}, {C, 3, 10, visPix}, {C, 6, 7, visVtx}, {C, 8, 10, visPix},
        {T, 0, 0, visPix}, {C, 11, 12, visAll}, {C, 14, 7, visVtx}, {B, 16, 0, visAll},
    };
}

std::vector<uint8_t> SerializeScenarioRs(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize, ScenarioKind kind,
                                         bool forGfx) {
    std::vector<uint8_t> out;
    if (!serialize) return out;
    const std::vector<ParamSpec> specs = ParamSpecs(kind, forGfx);
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
    ranges.reserve(specs.size());
    std::vector<D3D12_ROOT_PARAMETER1> params(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        const ParamSpec& sp = specs[i];
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = sp.typ;
        p.ShaderVisibility = sp.vis;
        if (sp.typ == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            D3D12_DESCRIPTOR_RANGE1 r{};
            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            r.NumDescriptors = 1;
            r.BaseShaderRegister = sp.reg;
            r.RegisterSpace = 0;
            r.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
            r.OffsetInDescriptorsFromTableStart = 0;
            ranges.push_back(r);
            p.DescriptorTable.NumDescriptorRanges = 1;
            p.DescriptorTable.pDescriptorRanges = &ranges.back();
        } else if (sp.typ == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            p.Constants.ShaderRegister = sp.reg;
            p.Constants.RegisterSpace = 0;
            p.Constants.Num32BitValues = sp.num;
        } else {
            p.Descriptor.ShaderRegister = sp.reg;
            p.Descriptor.RegisterSpace = 0;
            p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
        }
        params[i] = p;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    vd.Desc_1_1.pParameters = params.data();
    vd.Desc_1_1.NumStaticSamplers = 0;
    vd.Desc_1_1.pStaticSamplers = nullptr;
    vd.Desc_1_1.Flags = forGfx ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                               : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = serialize(&vd, &blob, &err);
    if (SUCCEEDED(hr) && blob) {
        const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
        out.assign(p, p + blob->GetBufferSize());
    } else if (err && err->GetBufferPointer()) {
        std::fprintf(stderr, "[v0106-gpu-block3] SerializeScenarioRs err: %s\n",
                     static_cast<const char*>(err->GetBufferPointer()));
    }
    if (blob) blob->Release();
    if (err) err->Release();
    return out;
}

struct BindKind {
    enum Type { Table, Cbv, Consts } type = Cbv;
    UINT num = 0;  // Table: slot; Consts: numero de dwords
};

std::vector<BindKind> BindingPlan(ScenarioKind kind) {
    using B = BindKind;
    if (kind == ScenarioKind::SmallCompactor) {
        return {{B::Table, 0}, {B::Cbv, 0}, {B::Consts, 4}, {B::Table, 1},
                {B::Table, 2}, {B::Consts, 4}, {B::Cbv, 0}, {B::Cbv, 0}};
    }
    return {{B::Consts, 12}, {B::Consts, 10}, {B::Consts, 7}, {B::Consts, 10},
            {B::Table, 0}, {B::Consts, 12}, {B::Consts, 7}, {B::Cbv, 0}};
}

void BindOneParam(ID3D12GraphicsCommandList* cl, bool graphics, UINT idx, const BindKind& kind,
                  D3D12_GPU_DESCRIPTOR_HANDLE gpuBase, UINT gpuInc, uint64_t dataVa) {
    const uintptr_t clAddr = reinterpret_cast<uintptr_t>(cl);
    if (kind.type == BindKind::Table) {
        D3D12_GPU_DESCRIPTOR_HANDLE h{};
        h.ptr = gpuBase.ptr + static_cast<UINT64>(gpuInc) * static_cast<UINT64>(kind.num);
        mh::emu::TraceHostRootParam(graphics, idx, "SetRootDescriptorTable", clAddr);
        if (graphics)
            cl->SetGraphicsRootDescriptorTable(idx, h);
        else
            cl->SetComputeRootDescriptorTable(idx, h);
        mh::track::OnCmdRootTable(cl, graphics, idx, h.ptr);
    } else if (kind.type == BindKind::Cbv) {
        mh::emu::TraceHostRootParam(graphics, idx, "SetRootConstantBufferView", clAddr);
        if (graphics)
            cl->SetGraphicsRootConstantBufferView(idx, dataVa);
        else
            cl->SetComputeRootConstantBufferView(idx, dataVa);
        mh::track::OnCmdRootVa(cl, graphics, mh::track::kVaCbv, idx, dataVa);
    } else {
        std::vector<UINT> vals(kind.num, 0x1000u + idx);
        mh::emu::TraceHostRootParam(graphics, idx, "SetRoot32BitConstants", clAddr);
        if (graphics)
            cl->SetGraphicsRoot32BitConstants(idx, kind.num, vals.data(), 0);
        else
            cl->SetComputeRoot32BitConstants(idx, kind.num, vals.data(), 0);
        mh::track::OnCmdRootConstN(cl, graphics, idx, kind.num, vals.data(), 0);
    }
}

// ---------------------------------------------------------------------------
// Wrappers reales COM -> EmuDeviceOps / EmuClOps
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

std::string ReadAllFile(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string ReadCapture(const std::wstring& logDir) { return ReadAllFile(logDir + L"\\capture.jsonl"); }

void PrintInfoQueue(ID3D12InfoQueue* iq, const char* label) {
    if (!iq) return;
    const UINT64 total = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < total; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) continue;
        std::vector<uint8_t> buf(static_cast<size_t>(len));
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)) || !msg) continue;
        const int sev = static_cast<int>(msg->Severity);
        if (sev > static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) continue;
        std::string desc;
        if (msg->pDescription && msg->DescriptionByteLength > 0) {
            desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
        }
        std::fprintf(stderr, "[v0106-gpu-block3] %s severity=%d id=%d desc=%s\n", label, sev,
                     static_cast<int>(msg->ID), desc.c_str());
    }
}

void CheckInfoQueue(ID3D12InfoQueue* iq, const char* label) {
    if (!iq) return;
    PrintInfoQueue(iq, label);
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
    }
    CheckS(errors == 0, std::string("GPU (") + label + "): ID3D12InfoQueue 0 errores");
    CheckS(warnings == 0, std::string("GPU (") + label + "): ID3D12InfoQueue 0 warnings");
    iq->ClearStoredMessages();
}

bool WaitFence(ID3D12Fence* fence, uint64_t value) {
    if (!fence) return false;
    const ULONGLONG deadline = GetTickCount64() + 30000ull;
    for (;;) {
        if (fence->GetCompletedValue() >= value) return true;
        if (GetTickCount64() > deadline) return false;
        Sleep(5);
    }
}

std::string HexLower(uintptr_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return std::string(b);
}

std::vector<std::string> NewTraceLines(const std::string& before, const std::string& after, const char* label) {
    std::vector<std::string> out;
    if (after.size() < before.size() || after.compare(0, before.size(), before) != 0) {
        CheckS(false, std::string(label) + ": capture.jsonl debe ser append-only");
        return out;
    }
    const std::string tail = after.substr(before.size());
    size_t start = 0;
    while (start < tail.size()) {
        const size_t end = tail.find('\n', start);
        std::string line = tail.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("\"type\":\"roots_trace\"") != std::string::npos) out.push_back(std::move(line));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

std::vector<size_t> TraceEventPositions(const std::vector<std::string>& lines, const char* event) {
    const std::string needle = std::string("\"event\":\"") + event + "\"";
    std::vector<size_t> out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find(needle) != std::string::npos) out.push_back(i);
    }
    return out;
}

uint32_t ParseRootParamIdx(const std::string& line) {
    const char* key = "root_param=";
    const size_t p = line.find(key);
    if (p == std::string::npos) return UINT32_MAX;
    const char* s = line.c_str() + p + std::strlen(key);
    char* endp = nullptr;
    const unsigned long v = std::strtoul(s, &endp, 10);
    return (endp == s) ? UINT32_MAX : static_cast<uint32_t>(v);
}

struct ShaderSet {
    std::vector<uint8_t> hostCs;
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    std::vector<uint8_t> msCompact;
    std::vector<uint8_t> msFull;
    std::vector<uint8_t> topoPs;
};

bool CompileShaders(ShaderSet& s, std::string& err) {
    return mh::dxil::dxc::CompileHlsl(kHostCs, L"cs_6_5", &s.hostCs, &err) == 0 &&
           mh::dxil::dxc::CompileHlsl(kFullscreenVs, L"vs_6_0", &s.vs, &err) == 0 &&
           mh::dxil::dxc::CompileHlsl(kColorPs, L"ps_6_0", &s.ps, &err) == 0 &&
           mh::dxil::dxc::CompileHlsl(kTopoMsCompact, L"ms_6_5", &s.msCompact, &err) == 0 &&
           mh::dxil::dxc::CompileHlsl(kTopoMsFull, L"ms_6_5", &s.msFull, &err) == 0 &&
           mh::dxil::dxc::CompileHlsl(kTopoPs, L"ps_6_5", &s.topoPs, &err) == 0;
}

ComPtr<ID3D12Resource> CreateBufferResource(ID3D12Device* dev, UINT64 size, D3D12_HEAP_TYPE heap,
                                           D3D12_RESOURCE_STATES state, const char* label) {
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
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                    IID_PPV_ARGS(res.GetAddressOf()));
    if (FAILED(hr) || !res) {
        CheckS(false, std::string("block3: CreateCommittedResource ") + label);
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12Resource> CreateTexture2dRt(ID3D12Device* dev) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kRtSize;
    rd.Height = kRtSize;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cv.Color[0] = 0.0f;
    cv.Color[1] = 0.0f;
    cv.Color[2] = 0.0f;
    cv.Color[3] = 0.0f;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                    IID_PPV_ARGS(res.GetAddressOf()));
    if (FAILED(hr) || !res) {
        Check(false, "block3: CreateCommittedResource RT");
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12DescriptorHeap> CreateDescriptorHeap(ID3D12Device* dev, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
                                                  D3D12_DESCRIPTOR_HEAP_FLAGS flags, const char* label) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = type;
    hd.NumDescriptors = count;
    hd.Flags = flags;
    hd.NodeMask = 0;
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()));
    if (FAILED(hr) || !heap) {
        CheckS(false, std::string("block3: CreateDescriptorHeap ") + label);
        return nullptr;
    }
    return heap;
}

ComPtr<ID3D12PipelineState> CreateComputePso(ID3D12Device* dev, ID3D12RootSignature* rs,
                                             const std::vector<uint8_t>& cs) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs;
    desc.CS.pShaderBytecode = cs.data();
    desc.CS.BytecodeLength = cs.size();
    desc.NodeMask = 0;
    desc.CachedPSO = {nullptr, 0};
    desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = dev->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && pso != nullptr, "block3: CreateComputePipelineState");
    return pso;
}

ComPtr<ID3D12PipelineState> CreateNormalGfxPso(ID3D12Device2* dev2, ID3D12RootSignature* rs,
                                               const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps) {
    std::vector<char> stream;
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
    D3D12_INPUT_LAYOUT_DESC il{};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, il);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    D3D12_SHADER_BYTECODE vsBc{vs.data(), vs.size()};
    D3D12_SHADER_BYTECODE psBc{ps.data(), ps.size()};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    D3D12_PIPELINE_STATE_STREAM_DESC sd{};
    sd.SizeInBytes = stream.size();
    sd.pPipelineStateSubobjectStream = stream.data();
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = dev2->CreatePipelineState(&sd, IID_PPV_ARGS(pso.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && pso != nullptr, "block3: CreatePipelineState normal VS+PS");
    return pso;
}

void* CreateMeshPso(ID3D12Device2* dev2, ID3D12RootSignature* rs, const std::vector<uint8_t>& ms,
                    const std::vector<uint8_t>& ps) {
    std::vector<char> stream;
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, DefaultRasterizer());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, DefaultBlend());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, DefaultDepthDisabled());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, DefaultRtFormats());
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
    D3D12_SHADER_BYTECODE msBc{ms.data(), ms.size()};
    D3D12_SHADER_BYTECODE psBc{ps.data(), ps.size()};
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    AppendSub(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    D3D12_PIPELINE_STATE_STREAM_DESC sd{};
    sd.SizeInBytes = stream.size();
    sd.pPipelineStateSubobjectStream = stream.data();
    mh::StreamView sv(&sd);
    Check(sv.ok, "block3: StreamView mesh parsea");
    const mh::emu::EmuDeviceOps devOps = DeviceOps();
    void* outPso = nullptr;
    const HRESULT hr = mh::emu::HandleCreateMeshPipelineState(
        dev2, sv, &sd, __uuidof(ID3D12PipelineState), &outPso, devOps);
    CheckS(SUCCEEDED(hr) && outPso != nullptr, "block3: HandleCreateMeshPipelineState");
    return outPso;
}

void RunScenario(ID3D12Device* dev, ID3D12Device2* dev2, ID3D12CommandQueue* queue, ID3D12InfoQueue* iq,
                 ID3D12RootSignature* hostCsRs, ID3D12RootSignature* hostGfxRs, const ShaderSet& shaders,
                 const std::wstring& logDir, ScenarioKind kind, bool expectTopologyPath, bool expectCompactor) {
    const char* label = KindLabel(kind);
    const mh::emu::EmuClOps cops = ClOps();

    // --- PSOs --------------------------------------------------------------
    ComPtr<ID3D12PipelineState> computePso = CreateComputePso(dev, hostCsRs, shaders.hostCs);
    ComPtr<ID3D12PipelineState> normalGfxPso = CreateNormalGfxPso(dev2, hostGfxRs, shaders.vs, shaders.ps);
    const std::vector<uint8_t>& msDxil = expectCompactor ? shaders.msCompact : shaders.msFull;
    mh::emu::MsMeta msMeta;
    const bool metaOk = mh::emu::ExtractMsMetaFromDxbc(msDxil.data(), msDxil.size(), msMeta);
    CheckS(metaOk && msMeta.shaderMaxPrims == 128 && msMeta.shaderMaxVerts == 64,
           std::string(label) + ": ExtractMsMetaFromDxbc shader_max_prims=128 max_verts=64");
    void* meshPsoRaw = CreateMeshPso(dev2, hostGfxRs, msDxil, shaders.topoPs);
    if (!computePso || !normalGfxPso || !meshPsoRaw) {
        CheckS(false, std::string(label) + ": PSOs requeridos no disponibles");
        return;
    }

    // --- Resources ---------------------------------------------------------
    ComPtr<ID3D12Resource> dataBuf = CreateBufferResource(dev, 1024, D3D12_HEAP_TYPE_UPLOAD,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ, "data_buf");
    ComPtr<ID3D12Resource> ibBuf = CreateBufferResource(dev, 256, D3D12_HEAP_TYPE_UPLOAD,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, "ib_buf");
    ComPtr<ID3D12Resource> rtRes = CreateTexture2dRt(dev);
    ComPtr<ID3D12Resource> rbRes = CreateBufferResource(dev, kReadbackBytes, D3D12_HEAP_TYPE_READBACK,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, "rb_res");
    if (!dataBuf || !ibBuf || !rtRes || !rbRes) {
        CheckS(false, std::string(label) + ": recursos base no disponibles");
        return;
    }
    D3D12_RANGE zeroRange{0, 0};
    void* mapped = nullptr;
    HRESULT hr = dataBuf->Map(0, &zeroRange, &mapped);
    CheckS(SUCCEEDED(hr) && mapped != nullptr, std::string(label) + ": Map data_buf");
    if (FAILED(hr) || !mapped) return;
    std::memset(mapped, 0, 1024);
    dataBuf->Unmap(0, nullptr);
    const uint64_t dataVa = static_cast<uint64_t>(dataBuf->GetGPUVirtualAddress());
    const uint64_t ibVa = static_cast<uint64_t>(ibBuf->GetGPUVirtualAddress());
    CheckS(dataVa != 0 && ibVa != 0, std::string(label) + ": GPU VAs data/ib");

    ComPtr<ID3D12DescriptorHeap> srvHeap =
        CreateDescriptorHeap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                             D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, "srv_heap");
    if (!srvHeap) return;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpuStart = srvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = srvHeap->GetGPUDescriptorHandleForHeapStart();
    const UINT gpuInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < 4; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        cpu.ptr = srvCpuStart.ptr + static_cast<SIZE_T>(i) * gpuInc;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_UNKNOWN;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = 16;
        srv.Buffer.StructureByteStride = 4;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        dev->CreateShaderResourceView(dataBuf.Get(), &srv, cpu);
    }

    ComPtr<ID3D12DescriptorHeap> rtvHeap =
        CreateDescriptorHeap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, "rtv_heap");
    if (!rtvHeap) return;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(rtRes.Get(), nullptr, rtvCpu);

    // DRAW command signature + argumentos indirectos (3 vertices, 1 instancia).
    D3D12_INDIRECT_ARGUMENT_DESC drawArg{};
    drawArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
    sigDesc.ByteStride = 16;
    sigDesc.NumArgumentDescs = 1;
    sigDesc.pArgumentDescs = &drawArg;
    sigDesc.NodeMask = 0;
    ComPtr<ID3D12CommandSignature> drawSig;
    hr = dev->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(drawSig.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && drawSig != nullptr, std::string(label) + ": CreateCommandSignature(DRAW)");
    if (!drawSig) return;

    ComPtr<ID3D12Resource> argsBuf = CreateBufferResource(dev, 64, D3D12_HEAP_TYPE_UPLOAD,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ, "args_buf");
    if (!argsBuf) return;
    void* argsMapped = nullptr;
    hr = argsBuf->Map(0, &zeroRange, &argsMapped);
    CheckS(SUCCEEDED(hr) && argsMapped != nullptr, std::string(label) + ": Map args_buf");
    if (FAILED(hr) || !argsMapped) return;
    {
        auto* p = static_cast<UINT*>(argsMapped);
        p[0] = 3;
        p[1] = 1;
        p[2] = 0;
        p[3] = 0;
    }
    argsBuf->Unmap(0, nullptr);

    // --- Command objects (sin hooks; wrappers raw + tracking manual) --------
    ComPtr<ID3D12CommandAllocator> alloc;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && alloc != nullptr, std::string(label) + ": CreateCommandAllocator");
    ComPtr<ID3D12GraphicsCommandList6> cl6;
    if (alloc) {
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                    __uuidof(ID3D12GraphicsCommandList6),
                                    reinterpret_cast<void**>(cl6.GetAddressOf()));
    }
    CheckS(SUCCEEDED(hr) && cl6 != nullptr, std::string(label) + ": CreateCommandList6");
    ComPtr<ID3D12Fence> fence;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    CheckS(SUCCEEDED(hr) && fence != nullptr, std::string(label) + ": CreateFence");
    if (!alloc || !cl6 || !fence) return;

    ID3D12GraphicsCommandList* cl = static_cast<ID3D12GraphicsCommandList*>(cl6.Get());
    const std::vector<BindKind> plan = BindingPlan(kind);
    CheckS(plan.size() == 8, std::string(label) + ": binding plan de 8 params");

    mh::emu::OnClReset(cl);
    mh::track::OnCmdReset(cl, nullptr);
    mh::LogFlushBestEffort();
    const std::string captureBefore = ReadCapture(logDir);

    // 1) SetDescriptorHeaps raw (SRV heap shader-visible).
    {
        ID3D12DescriptorHeap* heaps[1] = {srvHeap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
    }

    // 2) Host compute: SetComputeRootSignature(host_cs_rs) + bind 0..7 + Dispatch.
    mh::emu::PrepareNewComputeRootSignature(cl, cops);
    mh::track::OnCmdSetRootSignature(cl, false, hostCsRs);
    cl->SetComputeRootSignature(hostCsRs);
    for (UINT idx = 0; idx < 8; ++idx) {
        BindOneParam(cl, false, idx, plan[idx], gpuStart, gpuInc, dataVa);
    }
    mh::track::OnCmdSetPso(cl, computePso.Get());
    cl->SetPipelineState(computePso.Get());
    cl->Dispatch(1, 1, 1);

    // 3) Host graphics: SetGraphicsRootSignature(host_gfx_rs) + bind 0..7 + mesh PSO.
    mh::emu::PrepareNewGraphicsRootSignature(cl, cops);
    mh::track::OnCmdSetRootSignature(cl, true, hostGfxRs);
    cl->SetGraphicsRootSignature(hostGfxRs);
    for (UINT idx = 0; idx < 8; ++idx) {
        BindOneParam(cl, true, idx, plan[idx], gpuStart, gpuInc, dataVa);
    }
    D3D12_INDEX_BUFFER_VIEW ibv{};
    ibv.BufferLocation = ibVa;
    ibv.SizeInBytes = 12;
    ibv.Format = DXGI_FORMAT_R16_UINT;
    cl->IASetIndexBuffer(&ibv);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    mh::track::OnCmdIndexBuffer(cl, &ibv);
    mh::track::OnCmdTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    mh::track::OnCmdSetPso(cl, meshPsoRaw);
    cl->SetPipelineState(static_cast<ID3D12PipelineState*>(meshPsoRaw));

    // 4) DispatchMesh emulado -> flags dirty/emu_active.
    const bool drawn = mh::emu::HandleDispatchMesh(cl6.Get(), 1, 1, 1, cops);
    CheckS(drawn, std::string(label) + ": HandleDispatchMesh emula");
    {
        auto s = mh::track::FindClState(cl);
        CheckS(s != nullptr, std::string(label) + ": ClState presente");
        if (!s) return;
        CheckS(s->compute_state_dirty, std::string(label) + ": compute dirty tras DispatchMesh");
        CheckS(s->graphics_state_dirty, std::string(label) + ": graphics dirty tras DispatchMesh");
        CheckS(s->emuActive, std::string(label) + ": emuActive tras DispatchMesh");
    }

    // 5) Host compute root params WITHOUT SetComputeRootSignature.
    mh::emu::RestoreHostComputeStateIfDirty(cl, cops);
    {
        auto s = mh::track::FindClState(cl);
        CheckS(s && !s->compute_state_dirty, std::string(label) + ": restore compute limpia dirty");
        CheckS(s && s->graphics_state_dirty, std::string(label) + ": graphics sigue dirty");
        CheckS(s && s->emuActive, std::string(label) + ": emuActive se conserva con graphics dirty");
        CheckS(s && s->cmp.rs == static_cast<void*>(hostCsRs), std::string(label) + ": host compute RS restaurado");
        CheckS(s && s->emuBoundComputeRs == nullptr, std::string(label) + ": emuBoundComputeRs limpio");
        CheckS(s && !s->emuBoundOffValid, std::string(label) + ": emuBoundOffValid limpio (compute)");
    }
    for (UINT idx : {4u, 5u, 7u}) {
        BindOneParam(cl, false, idx, plan[idx], gpuStart, gpuInc, dataVa);
    }
    mh::track::OnCmdSetPso(cl, computePso.Get());
    cl->SetPipelineState(computePso.Get());
    cl->Dispatch(1, 1, 1);

    // 6) Host graphics root params WITHOUT SetGraphicsRootSignature.
    mh::emu::RestoreHostGraphicsStateIfDirty(cl, cops);
    {
        auto s = mh::track::FindClState(cl);
        CheckS(s && !s->graphics_state_dirty, std::string(label) + ": restore graphics limpia dirty");
        CheckS(s && !s->compute_state_dirty, std::string(label) + ": compute sigue limpio");
        CheckS(s && !s->emuActive, std::string(label) + ": emuActive baja al limpiar ambos");
        CheckS(s && s->gfx.rs == static_cast<void*>(hostGfxRs), std::string(label) + ": host graphics RS restaurado");
        CheckS(s && s->emuBoundGfxRs == nullptr, std::string(label) + ": emuBoundGfxRs limpio");
        CheckS(s && s->emuBoundArgsVer == 0, std::string(label) + ": emuBoundArgsVer=0");
        CheckS(s && !s->emuBoundOffValid, std::string(label) + ": emuBoundOffValid limpio (graphics)");
    }
    for (UINT idx : {4u, 5u, 7u}) {
        BindOneParam(cl, true, idx, plan[idx], gpuStart, gpuInc, dataVa);
    }
    mh::track::OnCmdSetPso(cl, normalGfxPso.Get());
    cl->SetPipelineState(normalGfxPso.Get());
    cl->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
    {
        const FLOAT color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        cl->ClearRenderTargetView(rtvCpu, color, 0, nullptr);
    }
    {
        D3D12_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(kRtSize);
        vp.Height = static_cast<float>(kRtSize);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        cl->RSSetViewports(1, &vp);
        D3D12_RECT rect{0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize)};
        cl->RSSetScissorRects(1, &rect);
    }
    cl->DrawInstanced(3, 1, 0, 0);
    cl->ExecuteIndirect(drawSig.Get(), 1, argsBuf.Get(), 0, nullptr, 0);

    // 7) Copia RT -> readback.
    {
        D3D12_RESOURCE_BARRIER bar{};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        bar.Transition.pResource = rtRes.Get();
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &bar);

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = rbRes.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = kRtSize;
        dst.PlacedFootprint.Footprint.Height = kRtSize;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = kReadbackRowPitch;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = rtRes.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    // 8) Close / submit / wait / readback.
    const HRESULT closeHr = cl->Close();
    if (closeHr != S_OK) {
        PrintInfoQueue(iq, label);
        CheckS(false, std::string(label) + ": CL Close() debe ser S_OK");
        mh::emu::OnClDestroyed(cl);
        return;
    }
    {
        ID3D12CommandList* lists[1] = {static_cast<ID3D12CommandList*>(cl)};
        void** qvt = *reinterpret_cast<void***>(queue);
        auto origExec = reinterpret_cast<mh::emu::PFN_QueueExecuteCommandLists>(qvt[10]);
        mh::emu::HandleExecuteCommandLists(queue, 1, lists, origExec);
    }
    const HRESULT signalHr = queue->Signal(fence.Get(), 1);
    CheckS(SUCCEEDED(signalHr), std::string(label) + ": Queue::Signal");
    CheckS(WaitFence(fence.Get(), 1), std::string(label) + ": fence completa (sin timeout)");
    const HRESULT removedReason = dev->GetDeviceRemovedReason();
    char rrWhat[128];
    std::snprintf(rrWhat, sizeof rrWhat, "%s: device no removido (hr=0x%08x)", label,
                  static_cast<unsigned>(removedReason));
    CheckS(SUCCEEDED(removedReason), rrWhat);

    {
        void* rbMapped = nullptr;
        D3D12_RANGE rbRange{0, static_cast<SIZE_T>(kReadbackBytes)};
        hr = rbRes->Map(0, &rbRange, &rbMapped);
        CheckS(SUCCEEDED(hr) && rbMapped != nullptr, std::string(label) + ": Map readback");
        if (SUCCEEDED(hr) && rbMapped) {
            uint32_t pixel = 0;
            std::memcpy(&pixel, rbMapped, sizeof(pixel));
            rbRes->Unmap(0, nullptr);
            const uint32_t r = pixel & 0xffu;
            const uint32_t g = (pixel >> 8) & 0xffu;
            char what[160];
            std::snprintf(what, sizeof what, "%s: pixel renderizado r>0 && g>0 (0x%08x)", label, pixel);
            CheckS(r > 0 && g > 0, what);
        }
    }

    // 9) InfoQueue 0 errores / 0 warnings.
    CheckInfoQueue(iq, label);

    // 10) Aserciones de trazas roots_trace.
    mh::LogFlushBestEffort();
    const std::string captureAfter = ReadCapture(logDir);
    const std::vector<std::string> traceNew = NewTraceLines(captureBefore, captureAfter, label);
    const std::vector<size_t> posEmuCs = TraceEventPositions(traceNew, "emu_cs_rs");
    const std::vector<size_t> posCompactor = TraceEventPositions(traceNew, "compactor_rs");
    const std::vector<size_t> posEmuGfx = TraceEventPositions(traceNew, "emu_gfx_rs");
    const std::vector<size_t> posRc = TraceEventPositions(traceNew, "restore_compute");
    const std::vector<size_t> posRg = TraceEventPositions(traceNew, "restore_graphics");

    CheckS(!posEmuCs.empty() && !posEmuGfx.empty(),
           std::string(label) + ": trazas emu_cs_rs/emu_gfx_rs presentes");
    CheckS(!posRc.empty() && !posRg.empty(), std::string(label) + ": trazas restore_compute/graphics presentes");
    if (expectCompactor) {
        CheckS(!posCompactor.empty(), std::string(label) + ": traza compactor_rs esperada");
    } else {
        CheckS(posCompactor.empty(), std::string(label) + ": sin traza compactor_rs");
    }
    if (!posEmuCs.empty() && !posEmuGfx.empty() && !posRc.empty() && !posRg.empty()) {
        size_t lastEmuCmpIdx = 0;
        bool anyCmp = false;
        for (size_t p : posCompactor) {
            lastEmuCmpIdx = anyCmp ? (p > lastEmuCmpIdx ? p : lastEmuCmpIdx) : p;
            anyCmp = true;
        }
        for (size_t p : posEmuCs) {
            lastEmuCmpIdx = anyCmp ? (p > lastEmuCmpIdx ? p : lastEmuCmpIdx) : p;
            anyCmp = true;
        }
        CheckS(lastEmuCmpIdx < posRc[0],
               std::string(label) + ": restore_compute despues de emu/compactor RS");
        CheckS(posRc[0] < posRg[0], std::string(label) + ": restore_compute precede restore_graphics");

        const std::string csNeedle = "cmp_rs=0x" + HexLower(reinterpret_cast<uintptr_t>(hostCsRs));
        const std::string gfxNeedle = "gfx_rs=0x" + HexLower(reinterpret_cast<uintptr_t>(hostGfxRs));
        CheckS(traceNew[posRc[0]].find(csNeedle) != std::string::npos,
               std::string(label) + ": restore_compute referencia host_cs_rs");
        CheckS(traceNew[posRg[0]].find(gfxNeedle) != std::string::npos,
               std::string(label) + ": restore_graphics referencia host_gfx_rs");

        std::vector<uint32_t> postRestoreComputeIdx;
        std::vector<uint32_t> postRestoreGraphicsIdx;
        for (size_t i = 0; i < traceNew.size(); ++i) {
            const std::string& line = traceNew[i];
            if (line.find("\"event\":\"host_root_param\"") == std::string::npos || i < posRc[0]) continue;
            const uint32_t idx = ParseRootParamIdx(line);
            if (line.find("graphics=0") != std::string::npos) {
                CheckS(i < posRg[0], std::string(label) + ": host compute param despues de restore_graphics");
                postRestoreComputeIdx.push_back(idx);
            } else {
                CheckS(i > posRg[0], std::string(label) + ": host graphics param antes de restore_graphics");
                postRestoreGraphicsIdx.push_back(idx);
            }
        }
        CheckS(postRestoreComputeIdx == (std::vector<uint32_t>{4, 5, 7}),
               std::string(label) + ": host compute params 4,5,7 tras restore");
        CheckS(postRestoreGraphicsIdx == (std::vector<uint32_t>{4, 5, 7}),
               std::string(label) + ": host graphics params 4,5,7 tras restore");

        for (size_t p : posEmuCs) {
            CheckS(p < posRc[0], std::string(label) + ": emu_cs_rs solo antes de restore_compute");
        }
        for (size_t p : posCompactor) {
            CheckS(p < posRc[0], std::string(label) + ": compactor_rs solo antes de restore_compute");
        }
        for (size_t p : posEmuGfx) {
            CheckS(p < posRg[0], std::string(label) + ": emu_gfx_rs solo antes de restore_graphics");
        }
        for (size_t i = posRc[0]; i < posRg[0]; ++i) {
            CheckS(traceNew[i].find("\"event\":\"emu_cs_rs\"") == std::string::npos,
                   std::string(label) + ": sin emu_cs_rs en segmento restaurado compute");
            CheckS(traceNew[i].find("\"event\":\"compactor_rs\"") == std::string::npos,
                   std::string(label) + ": sin compactor_rs en segmento restaurado compute");
        }
    }

    if (expectTopologyPath) {
        CheckS(captureAfter.find("topo_cache=miss") != std::string::npos,
               std::string(label) + ": ruta TopologyCache miss ejercitada");
    } else {
        CheckS(captureAfter.find("DispatchMesh emulado variant=FAST") != std::string::npos,
               std::string(label) + ": ruta FAST generica ejercitada");
    }
    if (expectCompactor) {
        CheckS(captureAfter.find("compact=true") != std::string::npos,
               std::string(label) + ": ruta miss compact=true ejercitada");
    }
    CheckS(captureAfter.find("driver_pso_failure") == std::string::npos,
           std::string(label) + ": sin driver_pso_failure inesperado");

    // 11) Limpieza del estado por CL.
    mh::emu::OnClDestroyed(cl);
}

void ClearEnv() {
    static const wchar_t* kVars[] = {
        L"MESH_HYBRID_CACHE_DIR",    L"MESH_HYBRID_LOG_DIR",       L"MESH_HYBRID_CAPTURE",
        L"MESH_HYBRID_BARRIER_FUSION", L"MESH_HYBRID_TOPO_CACHE", L"MESH_HYBRID_TOPO_CACHE_MB",
        L"MESH_HYBRID_AUTO_FAST",    L"MESH_HYBRID_NO_PSO_CACHE", L"MESH_HYBRID_TRACE_ROOTS",
        L"MESH_HYBRID_REGISTRY",
    };
    for (const wchar_t* v : kVars) SetEnvironmentVariableW(v, nullptr);
    mh::emu::ResetTraceRootsStateForTest();
}

int RunGpuBlock3(bool topoAuto) {
    const char* testName =
        topoAuto ? "test_v0106_gpu_block3_root_sig_auto" : "test_v0106_gpu_block3_root_sig_topo_off";
#if !defined(MESH_HYBRID_WITH_DXIL) || !defined(MESH_HYBRID_WITH_DXC)
    std::printf("%s: SKIP (built sin DXIL/DXC)\n", testName);
    return 0;
#else
    g_failures = 0;

    // Compilar shaders antes de crear dispositivo (SKIP limpio si no hay DXC).
    ShaderSet shaders;
    std::string dxcErr;
    if (!CompileShaders(shaders, dxcErr)) {
        std::printf("%s: SKIP (DXC no disponible: %s)\n", testName, dxcErr.c_str());
        return 0;
    }

    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("%s: SKIP (SystemDirectory)\n", testName);
        return 0;
    }
    std::wstring d3dPath(sys);
    d3dPath += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(d3dPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(d3dPath.c_str());
    if (!mod) {
        std::printf("%s: SKIP (System32\\d3d12.dll no cargable)\n", testName);
        return 0;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using FnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto createDevice = reinterpret_cast<FnCreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateDevice")));
    auto getDebugInterface = reinterpret_cast<FnGetDebugInterface>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetDebugInterface")));
    auto serializeVrs = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12SerializeVersionedRootSignature")));
    auto createDeser = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    if (!createDevice || !getDebugInterface || !serializeVrs || !createDeser) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (exports D3D12 incompletos)\n", testName);
        return 0;
    }

    ID3D12Debug* debug = nullptr;
    HRESULT hr = getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
    if (FAILED(hr) || !debug) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (Debug Layer no disponible hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return 0;
    }
    debug->EnableDebugLayer();
    debug->Release();

    // Entorno del motor antes de Init/cualquier static cacheado.
    wchar_t tempBase[MAX_PATH] = {};
    const DWORD tn = GetTempPathW(MAX_PATH, tempBase);
    if (!tn || tn + 48 >= MAX_PATH) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (GetTempPathW)\n", testName);
        return 0;
    }
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path tempRoot =
        std::filesystem::path(tempBase) /
        (std::wstring(L"mh_gpu_block3_") + (topoAuto ? L"auto_" : L"off_") + std::to_wstring(GetCurrentProcessId()) +
         L"_" + std::to_wstring(static_cast<unsigned long long>(stamp)));
    std::filesystem::remove_all(tempRoot, ec);
    const std::filesystem::path logDirPath = tempRoot / L"logs";
    const std::filesystem::path cacheRootPath = tempRoot / L"cache" / L"translated";
    std::filesystem::create_directories(cacheRootPath, ec);
    std::filesystem::create_directories(logDirPath, ec);
    if (ec) {
        FreeLibrary(mod);
        std::printf("%s: SKIP (temp dir)\n", testName);
        return 0;
    }
    const std::wstring logDir = logDirPath.wstring();
    const std::wstring cacheDir = cacheRootPath.wstring();
    SetEnvironmentVariableW(L"MESH_HYBRID_CACHE_DIR", cacheDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", logDir.c_str());
    SetEnvironmentVariableW(L"MESH_HYBRID_CAPTURE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_BARRIER_FUSION", L"0");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE", topoAuto ? L"auto" : L"off");
    SetEnvironmentVariableW(L"MESH_HYBRID_TOPO_CACHE_MB", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_AUTO_FAST", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"1");
    SetEnvironmentVariableW(L"MESH_HYBRID_REGISTRY", nullptr);
    mh::emu::ResetTraceRootsStateForTest();

    mh::emu::SetRootSigApi(serializeVrs, createDeser);
    (void)mh::LogInit(logDir, false, false, std::wstring(), true);
    mh::emu::Init(logDir, logDir, logDir);

    ComPtr<ID3D12Device> dev;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(dev.GetAddressOf()));
        if (SUCCEEDED(hr) && dev) break;
    }
    if (FAILED(hr) || !dev) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (sin dispositivo D3D12 hr=0x%08x)\n", testName, static_cast<unsigned>(hr));
        return 0;
    }

    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(iq.GetAddressOf()))) || !iq) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (ID3D12InfoQueue no disponible)\n", testName);
        return 0;
    }
    ComPtr<ID3D12Device2> dev2;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(dev2.GetAddressOf()))) ||
        !dev2) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        std::printf("%s: SKIP (sin ID3D12Device2)\n", testName);
        return 0;
    }
    mh::emu::OnDeviceCreated(dev.Get());

    ComPtr<ID3D12CommandQueue> queue;
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qd.NodeMask = 0;
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && queue != nullptr, std::string(testName) + ": CreateCommandQueue");
    }
    if (!queue) {
        ClearEnv();
        std::filesystem::remove_all(tempRoot, ec);
        FreeLibrary(mod);
        return 1;
    }

    auto runOne = [&](ScenarioKind kind, bool expectTopologyPath, bool expectCompactor) {
        // --- Root signatures ---
        const std::vector<uint8_t> hostCsBlob = SerializeScenarioRs(serializeVrs, kind, false);
        const std::vector<uint8_t> rawGfxBlob = SerializeScenarioRs(serializeVrs, kind, true);
        if (hostCsBlob.empty() || rawGfxBlob.empty()) {
            CheckS(false, std::string(KindLabel(kind)) + ": serializar root signatures del escenario");
            return;
        }
        std::vector<uint8_t> hostGfxBlob;
        if (!mh::emu::CanonicalizeRootSignature(rawGfxBlob.data(), rawGfxBlob.size(), hostGfxBlob)) {
            hostGfxBlob = rawGfxBlob;
        }
        mh::emu::RootSigRewrite rw;
        const bool built =
            mh::emu::BuildRootSignatureVariants(hostGfxBlob.data(), hostGfxBlob.size(), rw, false);
        CheckS(built && rw.rewriteGfx && !rw.gfxBlob.empty() && !rw.computeBlob.empty(),
               std::string(KindLabel(kind)) + ": BuildRootSignatureVariants");
        if (!built || !rw.rewriteGfx || rw.gfxBlob.empty() || rw.computeBlob.empty()) return;

        if (kind == ScenarioKind::SmallCompactor) {
            const bool mapsOk = rw.computeParamMap.size() >= 8 && rw.gfxParamMap.size() >= 8;
            CheckS(mapsOk, "SmallCompactor: param maps de 8 entradas");
            if (mapsOk) {
                Check(rw.computeParamMap[3] == -1, "SmallCompactor: PIXEL table recortada en compute variant");
                Check(rw.computeParamMap[6] == -1, "SmallCompactor: VERTEX CBV recortado en compute variant");
                Check(rw.gfxParamMap[6] == -1, "SmallCompactor: VERTEX CBV recortado en gfx variant");
                Check(rw.computeParamMap[4] >= 0 && rw.gfxParamMap[4] == 4,
                      "SmallCompactor: param 4 presente y mapeado a 4 en gfx");
            }
        } else {
            const bool csMapOk = rw.computeParamMap.size() == 8;
            const bool gfxMapOk = rw.gfxParamMap.size() >= 8;
            CheckS(csMapOk, "BigTrimmed: computeParamMap de 8 entradas");
            if (csMapOk) {
                const std::vector<int32_t> expectMap = {0, -1, -1, -1, -1, 1, -1, 2};
                CheckS(rw.computeParamMap == expectMap,
                       "BigTrimmed: computeParamMap == {0,-1,-1,-1,-1,1,-1,2}");
            }
            CheckS(rw.emuOffCompute == 6, "BigTrimmed: emuOffCompute == 6");
            CheckS(rw.emuOffCompute + 1 == 7, "BigTrimmed: emuOffCompute+1 == 7 (3 user + 4 aux)");
            CheckS(gfxMapOk, "BigTrimmed: gfxParamMap de 8 entradas");
            if (gfxMapOk) {
                Check(rw.gfxParamMap[4] == 3, "BigTrimmed: gfxParamMap[4] == 3");
                Check(rw.gfxParamMap[5] == 4, "BigTrimmed: gfxParamMap[5] == 4");
                Check(rw.gfxParamMap[7] == 5, "BigTrimmed: gfxParamMap[7] == 5");
            }
        }

        ComPtr<ID3D12RootSignature> hostCsRs;
        hr = dev->CreateRootSignature(0, hostCsBlob.data(), hostCsBlob.size(),
                                      IID_PPV_ARGS(hostCsRs.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && hostCsRs != nullptr, std::string(KindLabel(kind)) + ": CreateRootSignature host_cs_rs");
        ComPtr<ID3D12RootSignature> hostGfxRs;
        hr = dev->CreateRootSignature(0, hostGfxBlob.data(), hostGfxBlob.size(),
                                      IID_PPV_ARGS(hostGfxRs.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && hostGfxRs != nullptr,
               std::string(KindLabel(kind)) + ": CreateRootSignature host_gfx_rs");
        ComPtr<ID3D12RootSignature> gfxAux;
        hr = dev->CreateRootSignature(0, rw.gfxBlob.data(), rw.gfxBlob.size(),
                                      IID_PPV_ARGS(gfxAux.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && gfxAux != nullptr, std::string(KindLabel(kind)) + ": CreateRootSignature gfx aux");
        ComPtr<ID3D12RootSignature> computeAux;
        hr = dev->CreateRootSignature(0, rw.computeBlob.data(), rw.computeBlob.size(),
                                      IID_PPV_ARGS(computeAux.GetAddressOf()));
        CheckS(SUCCEEDED(hr) && computeAux != nullptr,
               std::string(KindLabel(kind)) + ": CreateRootSignature compute aux");
        if (!hostCsRs || !hostGfxRs || !gfxAux || !computeAux) return;
        mh::emu::RegisterRootSignatureExt(hostGfxRs.Get(), 0, hostGfxBlob.data(), hostGfxBlob.size(), rw,
                                          gfxAux.Detach(), computeAux.Detach());

        RunScenario(dev.Get(), dev2.Get(), queue.Get(), iq.Get(), hostCsRs.Get(), hostGfxRs.Get(), shaders, logDir,
                    kind, expectTopologyPath, expectCompactor);
    };

    if (topoAuto) {
        runOne(ScenarioKind::SmallCompactor, true, true);
        runOne(ScenarioKind::BigTrimmed, true, false);
    } else {
        runOne(ScenarioKind::BigTrimmed, false, false);
    }

    ClearEnv();
    queue.Reset();
    iq.Reset();
    dev2.Reset();
    dev.Reset();
    FreeLibrary(mod);
    std::filesystem::remove_all(tempRoot, ec);

    if (g_failures == 0) {
        std::printf("%s: OK (infoqueue_errors=0 warnings=0)\n", testName);
        return 0;
    }
    std::fprintf(stderr, "%s: %d fallo(s)\n", testName, g_failures);
    return 1;
#endif
}

}  // namespace

int test_v0106_gpu_block3_auto_main() { return RunGpuBlock3(true); }
int test_v0106_gpu_block3_topo_off_main() { return RunGpuBlock3(false); }
