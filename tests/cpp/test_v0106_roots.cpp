// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// Pruebas hotfix v0.10.6 (paridad Rust v0.10.7, Hotfix V0107 Bloque 1):
//  - slots de vtable contra d3d12.h (root setters, IA, draw/dispatch/indirect,
//    DispatchMesh de ID3D12GraphicsCommandList6)
//  - flags compute_state_dirty/graphics_state_dirty en ClState
//  - RestoreHostCompute/GraphicsStateIfDirty y PrepareNew*RootSignature con
//    ops grabadores (orden exacto, no-op, unbind null, flags preservados)
//  - hooks de proxy: restore antes de tracking/forward y trazas host_root_param
//  - traza opt-in MESH_HYBRID_TRACE_ROOTS=1 (roots_trace en capture.jsonl)
#include <windows.h>
#define CINTERFACE
#include <d3d12.h>
#undef CINTERFACE

#include <chrono>
#include <cstddef>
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
#include "../../src/proxy/track.h"

// ---------------------------------------------------------------------------
// Verificacion estatica de slots (paridad Rust mh-d3d12-raw / HOTFIX_V0107)
// ---------------------------------------------------------------------------
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, DrawInstanced) / sizeof(void*) == 12,
              "DrawInstanced == 12");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced) / sizeof(void*) == 13,
              "DrawIndexedInstanced == 13");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, Dispatch) / sizeof(void*) == 14, "Dispatch == 14");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, IASetPrimitiveTopology) / sizeof(void*) == 20,
              "IASetPrimitiveTopology == 20");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetPipelineState) / sizeof(void*) == 25,
              "SetPipelineState == 25");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps) / sizeof(void*) == 28,
              "SetDescriptorHeaps == 28");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRootSignature) / sizeof(void*) == 29,
              "SetComputeRootSignature == 29");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature) / sizeof(void*) == 30,
              "SetGraphicsRootSignature == 30");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRootDescriptorTable) / sizeof(void*) == 31,
              "SetComputeRootDescriptorTable == 31");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRootDescriptorTable) / sizeof(void*) == 32,
              "SetGraphicsRootDescriptorTable == 32");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstant) / sizeof(void*) == 33,
              "SetComputeRoot32BitConstant == 33");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstant) / sizeof(void*) == 34,
              "SetGraphicsRoot32BitConstant == 34");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstants) / sizeof(void*) == 35,
              "SetComputeRoot32BitConstants == 35");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstants) / sizeof(void*) == 36,
              "SetGraphicsRoot32BitConstants == 36");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRootConstantBufferView) / sizeof(void*) == 37,
              "SetComputeRootConstantBufferView == 37");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRootConstantBufferView) / sizeof(void*) == 38,
              "SetGraphicsRootConstantBufferView == 38");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRootShaderResourceView) / sizeof(void*) == 39,
              "SetComputeRootShaderResourceView == 39");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRootShaderResourceView) / sizeof(void*) == 40,
              "SetGraphicsRootShaderResourceView == 40");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetComputeRootUnorderedAccessView) / sizeof(void*) == 41,
              "SetComputeRootUnorderedAccessView == 41");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, SetGraphicsRootUnorderedAccessView) / sizeof(void*) == 42,
              "SetGraphicsRootUnorderedAccessView == 42");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, IASetIndexBuffer) / sizeof(void*) == 43,
              "IASetIndexBuffer == 43");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, IASetVertexBuffers) / sizeof(void*) == 44,
              "IASetVertexBuffers == 44");
static_assert(offsetof(ID3D12GraphicsCommandListVtbl, ExecuteIndirect) / sizeof(void*) == 59,
              "ExecuteIndirect == 59");
static_assert(offsetof(ID3D12GraphicsCommandList6Vtbl, DispatchMesh) / sizeof(void*) == 79,
              "ID3D12GraphicsCommandList6::DispatchMesh == 79");
static_assert(sizeof(ID3D12GraphicsCommandList6Vtbl) == 80 * sizeof(void*),
              "ID3D12GraphicsCommandList6Vtbl debe tener 80 slots");

namespace mh::proxy_test {
void HookCommandList(void* obj);
void InvalidateClOpsForTest(void* cl);
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0106_roots: %s\n", what);
        ++g_failures;
    }
}

// ---------------------------------------------------------------------------
// Grabadores de ops (restore/prepare) y originales falsos para hooks
// ---------------------------------------------------------------------------
std::vector<std::string> g_rec;

void RecPush(const std::string& s) { g_rec.push_back(s); }
std::vector<std::string> RecTake() {
    std::vector<std::string> v = std::move(g_rec);
    g_rec.clear();
    return v;
}
std::string Hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return std::string(b);
}
std::string StrU(uint32_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%u", static_cast<unsigned>(v));
    return std::string(b);
}

struct RecStats {
    void Reset() { *this = RecStats{}; }
    int psoCalls = 0;
    uint64_t psoLast = 0;
    int cmpRsCalls = 0;
    uint64_t cmpRsLast = 0;
    int gfxRsCalls = 0;
    uint64_t gfxRsLast = 0;
    int ibCalls = 0;
    uint64_t ibLast = 0;
    bool ibWasNull = false;
    int topoCalls = 0;
    uint32_t topoLast = 0;
    int vbCalls = 0;
    int descHeapsCalls = 0;
    int dispatchCalls = 0;
    int drawInstCalls = 0;
    int drawIdxCalls = 0;
    int closeCalls = 0;
    int execIndirectCalls = 0;
    int rootFwdTotal = 0;
    int rootFwdLastSlot = -1;
    uint32_t rootFwdLastIdx = 0;
    uint64_t rootFwdLastVal = 0;
};
RecStats g_st;

void STDMETHODCALLTYPE RecSetPso(ID3D12GraphicsCommandList*, ID3D12PipelineState* pso) {
    ++g_st.psoCalls;
    g_st.psoLast = reinterpret_cast<uintptr_t>(pso);
    RecPush("pso:" + Hex(reinterpret_cast<uintptr_t>(pso)));
}
void STDMETHODCALLTYPE RecSetCmpRs(ID3D12GraphicsCommandList*, ID3D12RootSignature* rs) {
    ++g_st.cmpRsCalls;
    g_st.cmpRsLast = reinterpret_cast<uintptr_t>(rs);
    RecPush("cmp_rs:" + Hex(reinterpret_cast<uintptr_t>(rs)));
}
void STDMETHODCALLTYPE RecSetGfxRs(ID3D12GraphicsCommandList*, ID3D12RootSignature* rs) {
    ++g_st.gfxRsCalls;
    g_st.gfxRsLast = reinterpret_cast<uintptr_t>(rs);
    RecPush("gfx_rs:" + Hex(reinterpret_cast<uintptr_t>(rs)));
}
void STDMETHODCALLTYPE RecCmpTable(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    RecPush("cmp_table:" + StrU(idx) + ":" + Hex(h.ptr));
}
void STDMETHODCALLTYPE RecGfxTable(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    RecPush("gfx_table:" + StrU(idx) + ":" + Hex(h.ptr));
}
void STDMETHODCALLTYPE RecCmpConsts(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void*, UINT) {
    RecPush("cmp_consts:" + StrU(idx) + ":" + StrU(num));
}
void STDMETHODCALLTYPE RecGfxConsts(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void*, UINT) {
    RecPush("gfx_consts:" + StrU(idx) + ":" + StrU(num));
}
void STDMETHODCALLTYPE RecCmpCbv(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("cmp_cbv:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecGfxCbv(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("gfx_cbv:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecCmpSrv(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("cmp_srv:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecGfxSrv(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("gfx_srv:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecCmpUav(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("cmp_uav:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecGfxUav(ID3D12GraphicsCommandList*, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    RecPush("gfx_uav:" + StrU(idx) + ":" + Hex(va));
}
void STDMETHODCALLTYPE RecSetIb(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW* view) {
    ++g_st.ibCalls;
    if (!view) {
        g_st.ibLast = 0;
        g_st.ibWasNull = true;
        RecPush("ib:null");
    } else {
        const uint64_t va = static_cast<uint64_t>(view->BufferLocation);
        g_st.ibLast = va;
        g_st.ibWasNull = false;
        RecPush("ib:" + Hex(va));
    }
}
void STDMETHODCALLTYPE RecSetTopo(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY topo) {
    ++g_st.topoCalls;
    g_st.topoLast = static_cast<uint32_t>(topo);
    RecPush("topo:" + StrU(static_cast<uint32_t>(topo)));
}
void STDMETHODCALLTYPE RecSetVb(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*) {
    ++g_st.vbCalls;
    RecPush("vb");
}
void STDMETHODCALLTYPE RecDescHeaps(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*) {
    ++g_st.descHeapsCalls;
    RecPush("desc_heaps");
}
void STDMETHODCALLTYPE RecDispatch(ID3D12GraphicsCommandList*, UINT, UINT, UINT) {
    ++g_st.dispatchCalls;
    RecPush("dispatch");
}
void STDMETHODCALLTYPE RecDrawInst(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT) {
    ++g_st.drawInstCalls;
    RecPush("draw_inst");
}
void STDMETHODCALLTYPE RecDrawIdx(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) {
    ++g_st.drawIdxCalls;
    RecPush("draw_idx");
}
HRESULT STDMETHODCALLTYPE RecClose(ID3D12GraphicsCommandList*) {
    ++g_st.closeCalls;
    RecPush("close");
    return S_OK;
}
void STDMETHODCALLTYPE RecExecIndirect(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                       ID3D12Resource*, UINT64) {
    ++g_st.execIndirectCalls;
    RecPush("exec_indirect");
}

// Wrappers de root setters para la vtable falsa: registran slot/idx/valor.
void STDMETHODCALLTYPE FakeRootTable0(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 0;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = h.ptr;
    RecCmpTable(c, idx, h);
}
void STDMETHODCALLTYPE FakeRootTable1(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 1;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = h.ptr;
    RecGfxTable(c, idx, h);
}
void STDMETHODCALLTYPE FakeRootC1_2(ID3D12GraphicsCommandList* c, UINT idx, UINT src, UINT off) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 2;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = src;
    RecPush("root2:" + StrU(idx) + ":" + Hex(src) + ":" + StrU(off));
    (void)c;
}
void STDMETHODCALLTYPE FakeRootC1_3(ID3D12GraphicsCommandList* c, UINT idx, UINT src, UINT off) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 3;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = src;
    RecPush("root3:" + StrU(idx) + ":" + Hex(src) + ":" + StrU(off));
    (void)c;
}
void STDMETHODCALLTYPE FakeRootCN4(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void* src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 4;
    g_st.rootFwdLastIdx = idx;
    uint32_t first = 0;
    if (src && num > 0) std::memcpy(&first, src, sizeof(first));
    g_st.rootFwdLastVal = first;
    RecPush("root4:" + StrU(idx) + ":" + StrU(num));
}
void STDMETHODCALLTYPE FakeRootCN5(ID3D12GraphicsCommandList*, UINT idx, UINT num, const void* src, UINT) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 5;
    g_st.rootFwdLastIdx = idx;
    uint32_t first = 0;
    if (src && num > 0) std::memcpy(&first, src, sizeof(first));
    g_st.rootFwdLastVal = first;
    RecPush("root5:" + StrU(idx) + ":" + StrU(num));
}
void STDMETHODCALLTYPE FakeRootVa6(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 6;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecCmpCbv(c, idx, va);
}
void STDMETHODCALLTYPE FakeRootVa7(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 7;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecGfxCbv(c, idx, va);
}
void STDMETHODCALLTYPE FakeRootVa8(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 8;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecCmpSrv(c, idx, va);
}
void STDMETHODCALLTYPE FakeRootVa9(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 9;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecGfxSrv(c, idx, va);
}
void STDMETHODCALLTYPE FakeRootVa10(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 10;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecCmpUav(c, idx, va);
}
void STDMETHODCALLTYPE FakeRootVa11(ID3D12GraphicsCommandList* c, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ++g_st.rootFwdTotal;
    g_st.rootFwdLastSlot = 11;
    g_st.rootFwdLastIdx = idx;
    g_st.rootFwdLastVal = va;
    RecGfxUav(c, idx, va);
}

inline ID3D12GraphicsCommandList* ClPtr(void* p) {
    return static_cast<ID3D12GraphicsCommandList*>(p);
}

mh::emu::EmuClOps MakeRecOps(bool withComputeRs = true) {
    mh::emu::EmuClOps o;
    o.setPipelineState = &RecSetPso;
    o.setComputeRootSignature = withComputeRs ? &RecSetCmpRs : nullptr;
    o.setGraphicsRootSignature = &RecSetGfxRs;
    o.setComputeRootDescriptorTable = &RecCmpTable;
    o.setGraphicsRootDescriptorTable = &RecGfxTable;
    o.setComputeRoot32BitConstants = &RecCmpConsts;
    o.setGraphicsRoot32BitConstants = &RecGfxConsts;
    o.setComputeRootConstantBufferView = &RecCmpCbv;
    o.setGraphicsRootConstantBufferView = &RecGfxCbv;
    o.setComputeRootShaderResourceView = &RecCmpSrv;
    o.setGraphicsRootShaderResourceView = &RecGfxSrv;
    o.setComputeRootUnorderedAccessView = &RecCmpUav;
    o.setGraphicsRootUnorderedAccessView = &RecGfxUav;
    o.iasetIndexBuffer = &RecSetIb;
    o.iasetPrimitiveTopology = &RecSetTopo;
    return o;
}

// ---------------------------------------------------------------------------
// Tests unitarios de flags/restore/prepare
// ---------------------------------------------------------------------------
void TestDirtyFlagsAndTrackTransitions() {
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xC105E010ull));
    mh::track::OnCmdDestroyed(cl);
    mh::track::OnCmdReset(cl, nullptr);
    auto s = mh::track::GetClState(cl);
    Check(s != nullptr, "flags: estado creado en Reset");
    if (!s) return;
    Check(!s->compute_state_dirty && !s->graphics_state_dirty, "flags: limpios tras Reset");
    Check(!s->emuActive && !mh::track::AnyEmuActive(), "flags: emuActive false inicial");

    mh::track::SetEmuActive(*s, true);
    Check(s->emuActive && s->compute_state_dirty && s->graphics_state_dirty,
          "flags: SetEmuActive(true) marca ambos dirty");
    Check(mh::track::AnyEmuActive(), "flags: AnyEmuActive true");

    // Safety net: aunque ya estuviera activo y los flags se limpiaran a mano,
    // SetEmuActive(true) vuelve a marcar ambos.
    s->compute_state_dirty = false;
    s->graphics_state_dirty = false;
    mh::track::SetEmuActive(*s, true);
    Check(s->compute_state_dirty && s->graphics_state_dirty,
          "flags: SetEmuActive(true) idempotente re-marca ambos dirty");

    mh::track::OnCmdSetRootSignature(cl, true, reinterpret_cast<void*>(static_cast<uintptr_t>(0xAA)));
    Check(!s->graphics_state_dirty && s->compute_state_dirty, "flags: RS graphics limpia solo graphics");
    Check(s->emuActive, "flags: compute dirty conserva emuActive");

    mh::track::OnCmdSetRootSignature(cl, false, reinterpret_cast<void*>(static_cast<uintptr_t>(0xBB)));
    Check(!s->compute_state_dirty && !s->graphics_state_dirty, "flags: RS compute limpia compute");
    Check(!s->emuActive && !mh::track::AnyEmuActive(), "flags: ambos limpios baja emuActive");

    // emuDirtyReset y fullReset limpian ambos flags.
    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    s->emuDirtyReset();
    Check(!s->compute_state_dirty && !s->graphics_state_dirty, "flags: emuDirtyReset limpia flags");

    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    s->fullReset(nullptr);
    Check(!s->compute_state_dirty && !s->graphics_state_dirty, "flags: fullReset limpia flags");

    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    s->emuUploadReset();
    Check(!s->compute_state_dirty && !s->graphics_state_dirty, "flags: emuUploadReset limpia flags");

    // OnCmdClose (fullReset) limpia flags sin tocar los slots de upload.
    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    mh::track::OnCmdClose(cl);
    Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
          "flags: OnCmdClose limpia flags y emuActive");
    mh::track::OnCmdDestroyed(cl);
    Check(!mh::track::AnyEmuActive(), "flags: sin fuga AnyEmuActive");
}

void TestRestoreComputeOrderAndNoops() {
    g_st.Reset();
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xFEED1001ull));
    mh::track::OnCmdDestroyed(cl);
    mh::track::OnCmdReset(cl, nullptr);
    mh::track::GetClState(cl)->emuDirtyReset();
    mh::emu::EmuClOps ops = MakeRecOps();
    RecTake();

    // No-op: sin estado / no dirty / cl null.
    mh::emu::RestoreHostComputeStateIfDirty(nullptr, ops);
    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), ops);
    Check(RecTake().empty(), "restore compute: no-op sin dirty/null");

    auto s = mh::track::GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xABCD));
    s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    s->cmp.args.resize(3);
    s->cmp.args[0].kind = mh::track::RootArg::Table;
    s->cmp.args[0].value = 0x55;
    s->cmp.args[1].kind = mh::track::RootArg::Consts;
    s->cmp.args[1].consts = {7u, 8u};
    s->cmp.args[2].kind = mh::track::RootArg::Cbv;
    s->cmp.args[2].value = 0x7777;
    s->emuBoundComputeRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x9999));
    s->emuBoundOffValid = true;
    mh::track::SetEmuActive(*s, true);
    s->graphics_state_dirty = false;  // solo compute dirty

    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), ops);
    const std::vector<std::string> expect = {
        "pso:0xabcd",       "cmp_rs:0x1234", "cmp_table:0:0x55",
        "cmp_consts:1:2",   "cmp_cbv:2:0x7777",
    };
    Check(RecTake() == expect, "restore compute: orden pso, cmp_rs, args");
    Check(!s->compute_state_dirty, "restore compute: limpia flag");
    Check(s->emuBoundComputeRs == nullptr && !s->emuBoundOffValid,
          "restore compute: limpia caches emuBound");
    Check(!s->emuActive && !mh::track::AnyEmuActive(), "restore compute: baja emuActive");

    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), ops);
    Check(RecTake().empty(), "restore compute: idempotente tras limpiar");

    // RS host compute null -> unbind explicito.
    s->pso = nullptr;
    s->cmp.rs = nullptr;
    mh::track::SetEmuActive(*s, true);
    s->graphics_state_dirty = false;
    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), ops);
    Check(RecTake() == std::vector<std::string>{"cmp_rs:0x0"},
          "restore compute: cmp.rs null -> SetComputeRootSignature(null)");
    Check(!s->compute_state_dirty && !s->emuActive, "restore compute: unbind limpia flags");

    // Si graphics sigue dirty, restore compute no baja emuActive.
    s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    s->cmp.args.clear();
    mh::track::SetEmuActive(*s, true);
    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), ops);
    Check(s->compute_state_dirty == false && s->graphics_state_dirty == true && s->emuActive,
          "restore compute: preserva graphics dirty y emuActive");
    (void)RecTake();
    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);  // limpia graphics con ops completos
    (void)RecTake();

    // Falta ops.setComputeRootSignature: no toca nada y conserva el flag dirty.
    s->compute_state_dirty = true;
    s->graphics_state_dirty = false;
    mh::emu::EmuClOps incomplete = MakeRecOps(false);
    mh::emu::RestoreHostComputeStateIfDirty(ClPtr(cl), incomplete);
    Check(RecTake().empty(), "restore compute: ops sin setComputeRootSignature no llama");
    Check(s->compute_state_dirty, "restore compute: missing setter conserva dirty");

    mh::track::OnCmdDestroyed(cl);
    Check(!mh::track::AnyEmuActive(), "restore compute: sin fuga AnyEmuActive");
}

void TestRestoreGraphicsOrderAndNullIb() {
    g_st.Reset();
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xFEED1002ull));
    mh::track::OnCmdDestroyed(cl);
    mh::track::OnCmdReset(cl, nullptr);
    mh::track::GetClState(cl)->emuDirtyReset();
    mh::emu::EmuClOps ops = MakeRecOps();
    RecTake();

    mh::emu::RestoreHostGraphicsStateIfDirty(nullptr, ops);
    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);
    Check(RecTake().empty(), "restore graphics: no-op sin dirty/null");

    auto s = mh::track::GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xABCD));
    s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x4321));
    s->gfx.args.resize(3);
    s->gfx.args[0].kind = mh::track::RootArg::Table;
    s->gfx.args[0].value = 0x66;
    s->gfx.args[1].kind = mh::track::RootArg::Consts;
    s->gfx.args[1].consts = {1u, 2u, 3u};
    s->gfx.args[2].kind = mh::track::RootArg::Cbv;
    s->gfx.args[2].value = 0x8888;
    s->topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    s->hasIb = true;
    s->ib.BufferLocation = 0x9999;
    s->ib.SizeInBytes = 12;
    s->ib.Format = DXGI_FORMAT_R16_UINT;
    s->emuBoundGfxRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAAAA));
    s->emuBoundArgsVer = 7;
    s->emuBoundOffValid = true;
    mh::track::SetEmuActive(*s, true);
    s->compute_state_dirty = false;

    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);
    const std::vector<std::string> expect = {
        "pso:0xabcd",      "gfx_rs:0x4321", "gfx_table:0:0x66",
        "gfx_consts:1:3",  "gfx_cbv:2:0x8888", "ib:0x9999", "topo:4",
    };
    Check(RecTake() == expect, "restore graphics: orden pso, gfx_rs, args, ib, topo");
    Check(!s->graphics_state_dirty, "restore graphics: limpia flag");
    Check(s->emuBoundGfxRs == nullptr && s->emuBoundArgsVer == 0 && !s->emuBoundOffValid,
          "restore graphics: limpia caches emuBound");
    Check(!s->emuActive && !mh::track::AnyEmuActive(), "restore graphics: baja emuActive");

    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);
    Check(RecTake().empty(), "restore graphics: idempotente");

    // Sin RS host y sin IB -> unbind RS + null IB + topo.
    s->pso = nullptr;
    s->gfx.rs = nullptr;
    s->hasIb = false;
    s->gfx.args.clear();
    mh::track::SetEmuActive(*s, true);
    s->compute_state_dirty = false;
    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);
    Check(RecTake() == (std::vector<std::string>{"gfx_rs:0x0", "ib:null", "topo:4"}),
          "restore graphics: gfx.rs null + sin IB -> unbind RS + IB null + topo");
    Check(!s->graphics_state_dirty && !s->emuActive, "restore graphics: unbind limpia flags");

    // Falta iasetIndexBuffer: no llama y conserva flag graphics dirty.
    s->graphics_state_dirty = true;
    s->compute_state_dirty = false;
    mh::emu::EmuClOps incomplete = MakeRecOps();
    incomplete.iasetIndexBuffer = nullptr;
    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), incomplete);
    Check(RecTake().empty(), "restore graphics: ops sin iasetIndexBuffer no llama");
    Check(s->graphics_state_dirty, "restore graphics: missing op conserva dirty");

    mh::track::OnCmdDestroyed(cl);
    Check(!mh::track::AnyEmuActive(), "restore graphics: sin fuga AnyEmuActive");
}

void TestPrepareNewRootSignatureOrder() {
    g_st.Reset();
    mh::emu::EmuClOps ops = MakeRecOps();
    RecTake();

    // Prepare compute: solo PSO host, sin replay de root bindings.
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xFEED1003ull));
    mh::track::OnCmdDestroyed(cl);
    mh::track::OnCmdReset(cl, nullptr);
    mh::track::GetClState(cl)->emuDirtyReset();
    {
        auto s = mh::track::GetClState(cl);
        s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xABCD));
        s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
        s->cmp.args.resize(1);
        s->cmp.args[0].kind = mh::track::RootArg::Table;
        s->cmp.args[0].value = 0x55;
        s->emuBoundComputeRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x9999));
        s->emuBoundOffValid = true;
        mh::track::SetEmuActive(*s, true);
        s->graphics_state_dirty = false;
    }
    mh::emu::PrepareNewComputeRootSignature(ClPtr(cl), ops);
    Check(RecTake() == std::vector<std::string>{"pso:0xabcd"},
          "prepare compute: solo PSO host, sin replay de bindings");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty, "prepare compute: limpia flag");
        Check(s->emuBoundComputeRs == nullptr && !s->emuBoundOffValid, "prepare compute: limpia caches");
        Check(!s->emuActive, "prepare compute: baja emuActive");
    }
    mh::emu::PrepareNewComputeRootSignature(ClPtr(cl), ops);
    Check(RecTake().empty(), "prepare compute: idempotente");
    mh::track::OnCmdDestroyed(cl);

    // Prepare graphics: PSO + IB + topo, sin replay de RS/args viejos.
    void* cl2 = reinterpret_cast<void*>(static_cast<uintptr_t>(0xFEED1004ull));
    mh::track::OnCmdDestroyed(cl2);
    mh::track::OnCmdReset(cl2, nullptr);
    mh::track::GetClState(cl2)->emuDirtyReset();
    {
        auto s = mh::track::GetClState(cl2);
        s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0xABCD));
        s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x4321));
        s->gfx.args.resize(1);
        s->gfx.args[0].kind = mh::track::RootArg::Table;
        s->gfx.args[0].value = 0x66;
        s->hasIb = true;
        s->ib.BufferLocation = 0x9999;
        s->ib.SizeInBytes = 12;
        s->ib.Format = DXGI_FORMAT_R16_UINT;
        s->topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        s->emuBoundGfxRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAAAA));
        s->emuBoundArgsVer = 7;
        s->emuBoundOffValid = true;
        mh::track::SetEmuActive(*s, true);
        s->compute_state_dirty = false;
    }
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl2), ops);
    Check(RecTake() == (std::vector<std::string>{"pso:0xabcd", "ib:0x9999", "topo:4"}),
          "prepare graphics: orden pso, ib, topo sin replay de RS");
    {
        auto s = mh::track::GetClState(cl2);
        Check(!s->graphics_state_dirty, "prepare graphics: limpia flag");
        Check(s->emuBoundGfxRs == nullptr && s->emuBoundArgsVer == 0 && !s->emuBoundOffValid,
              "prepare graphics: limpia caches");
        Check(!s->emuActive, "prepare graphics: baja emuActive");
    }
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl2), ops);
    Check(RecTake().empty(), "prepare graphics: idempotente");

    // Falta iasetPrimitiveTopology: no llama y conserva graphics dirty.
    {
        auto s = mh::track::GetClState(cl2);
        s->graphics_state_dirty = true;
        s->compute_state_dirty = false;
        mh::track::SetEmuActive(*s, false);
    }
    mh::emu::EmuClOps incomplete = MakeRecOps();
    incomplete.iasetPrimitiveTopology = nullptr;
    mh::emu::PrepareNewGraphicsRootSignature(ClPtr(cl2), incomplete);
    Check(RecTake().empty(), "prepare graphics: ops sin topo no llama");
    Check(mh::track::GetClState(cl2)->graphics_state_dirty, "prepare graphics: missing op conserva dirty");
    mh::track::OnCmdDestroyed(cl2);
    Check(!mh::track::AnyEmuActive(), "prepare: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// Hooks reales de proxy con command list falsa hookeada
// ---------------------------------------------------------------------------
struct Vt81 {
    void* s[81];
};

struct FakeClObj {
    void** vtbl = nullptr;
};

HRESULT STDMETHODCALLTYPE FakeClQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    const GUID& g = riid;
    if (std::memcmp(&g, &IID_ID3D12GraphicsCommandList, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList4, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList6, sizeof(GUID)) == 0 ||
        std::memcmp(&g, &IID_ID3D12GraphicsCommandList7, sizeof(GUID)) == 0) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE FakeClAddRef(IUnknown*) { return 2; }
ULONG STDMETHODCALLTYPE FakeClRelease(IUnknown*) { return 1; }
D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE FakeClGetType(void*) { return D3D12_COMMAND_LIST_TYPE_DIRECT; }
void FakeUnusedSlot() {}

FakeClObj* MakeHookedFakeCl(Vt81** outVt) {
    auto* vt = new Vt81();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[0] = reinterpret_cast<void*>(&FakeClQi);
    vt->s[1] = reinterpret_cast<void*>(&FakeClAddRef);
    vt->s[2] = reinterpret_cast<void*>(&FakeClRelease);
    vt->s[8] = reinterpret_cast<void*>(&FakeClGetType);
    vt->s[9] = reinterpret_cast<void*>(&RecClose);
    vt->s[12] = reinterpret_cast<void*>(&RecDrawInst);
    vt->s[13] = reinterpret_cast<void*>(&RecDrawIdx);
    vt->s[14] = reinterpret_cast<void*>(&RecDispatch);
    vt->s[20] = reinterpret_cast<void*>(&RecSetTopo);
    vt->s[25] = reinterpret_cast<void*>(&RecSetPso);
    vt->s[28] = reinterpret_cast<void*>(&RecDescHeaps);
    vt->s[29] = reinterpret_cast<void*>(&RecSetCmpRs);
    vt->s[30] = reinterpret_cast<void*>(&RecSetGfxRs);
    vt->s[31] = reinterpret_cast<void*>(&FakeRootTable0);
    vt->s[32] = reinterpret_cast<void*>(&FakeRootTable1);
    vt->s[33] = reinterpret_cast<void*>(&FakeRootC1_2);
    vt->s[34] = reinterpret_cast<void*>(&FakeRootC1_3);
    vt->s[35] = reinterpret_cast<void*>(&FakeRootCN4);
    vt->s[36] = reinterpret_cast<void*>(&FakeRootCN5);
    vt->s[37] = reinterpret_cast<void*>(&FakeRootVa6);
    vt->s[38] = reinterpret_cast<void*>(&FakeRootVa7);
    vt->s[39] = reinterpret_cast<void*>(&FakeRootVa8);
    vt->s[40] = reinterpret_cast<void*>(&FakeRootVa9);
    vt->s[41] = reinterpret_cast<void*>(&FakeRootVa10);
    vt->s[42] = reinterpret_cast<void*>(&FakeRootVa11);
    vt->s[43] = reinterpret_cast<void*>(&RecSetIb);
    vt->s[44] = reinterpret_cast<void*>(&RecSetVb);
    vt->s[59] = reinterpret_cast<void*>(&RecExecIndirect);
    auto* obj = new FakeClObj();
    obj->vtbl = vt->s;
    mh::proxy_test::HookCommandList(obj);
    if (outVt) *outVt = vt;
    return obj;
}

void CleanupFakeCl(void* cl) {
    if (auto s = mh::track::FindClState(cl)) {
        try {
            s->emuDirtyReset();
        } catch (...) {
        }
    }
    mh::emu::OnClDestroyed(cl);
    mh::track::OnCmdDestroyed(cl);
    mh::proxy_test::InvalidateClOpsForTest(cl);
}

void SeedHostState(void* cl, bool dirtyActive) {
    mh::track::OnCmdReset(cl, nullptr);
    auto s = mh::track::GetClState(cl);
    s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000));
    s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x3000));
    s->cmp.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x2000));
    s->topo = 4;
    s->hasIb = true;
    s->ib.BufferLocation = 0x5000;
    s->ib.SizeInBytes = 60;
    s->ib.Format = static_cast<DXGI_FORMAT>(0);
    s->compute_state_dirty = false;
    s->graphics_state_dirty = false;
    if (dirtyActive) mh::track::SetEmuActive(*s, true);
}

void ReDirtyBoth(void* cl) {
    auto s = mh::track::GetClState(cl);
    s->compute_state_dirty = true;
    s->graphics_state_dirty = true;
    if (!s->emuActive) mh::track::SetEmuActive(*s, true);
}

void TestHooksRootSettersRestoreAndForward() {
    g_st.Reset();
    RecTake();
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    SeedHostState(cl, true);
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);

    using FnRootTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    reinterpret_cast<FnRootTable>(vt->s[31])(clp, 3, D3D12_GPU_DESCRIPTOR_HANDLE{0xAAAA});
    Check(g_st.psoCalls == 1 && g_st.psoLast == 0x1000, "hook c_table: restaura PSO host");
    Check(g_st.cmpRsCalls == 1 && g_st.cmpRsLast == 0x2000, "hook c_table: restaura compute RS");
    Check(g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 && g_st.topoCalls == 0,
          "hook c_table: no restaura graphics");
    Check(g_st.rootFwdLastSlot == 0 && g_st.rootFwdLastIdx == 3 && g_st.rootFwdLastVal == 0xAAAA,
          "hook c_table: forwardea root setter con args originales");
    {
        auto s = mh::track::GetClState(cl);
        const auto& a = s->cmp.args[3];
        Check(a.kind == mh::track::RootArg::Table && a.value == 0xAAAA,
              "hook c_table: tracking guarda Table(0xAAAA)");
        Check(!s->compute_state_dirty && s->graphics_state_dirty && s->emuActive,
              "hook c_table: limpia solo compute dirty");
    }

    reinterpret_cast<FnRootTable>(vt->s[32])(clp, 2, D3D12_GPU_DESCRIPTOR_HANDLE{0xBBBB});
    Check(g_st.psoCalls == 2 && g_st.gfxRsCalls == 1 && g_st.gfxRsLast == 0x3000,
          "hook g_table: restaura PSO y gfx RS");
    Check(g_st.ibCalls == 1 && g_st.ibLast == 0x5000 && g_st.topoCalls == 1 && g_st.topoLast == 4,
          "hook g_table: restaura IB y topologia host");
    Check(g_st.cmpRsCalls == 1, "hook g_table: no re-restaura compute");
    Check(g_st.rootFwdLastSlot == 1 && g_st.rootFwdLastIdx == 2 && g_st.rootFwdLastVal == 0xBBBB,
          "hook g_table: forwardea args originales");
    {
        auto s = mh::track::GetClState(cl);
        const auto& a = s->gfx.args[2];
        Check(a.kind == mh::track::RootArg::Table && a.value == 0xBBBB,
              "hook g_table: tracking guarda Table(0xBBBB)");
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook g_table: ambos limpios bajan emuActive");
    }
    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "hook c_table/g_table: sin fuga AnyEmuActive");
}

void TestHooksAllTwelveSetters() {
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    SeedHostState(cl, false);
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    const UINT consts[2] = {0x1111u, 0x2222u};

    struct Case {
        int slot;
        bool graphics;
        UINT idx;
        int kind;  // 0 table, 1 c1, 2 cn, 3 cbv, 4 srv, 5 uav
        uint64_t expectVal;
        std::string expectRec;
    };
    std::vector<Case> cases = {
        {31, false, 10, 0, 0x11, "cmp_table:10:0x11"},
        {32, true, 11, 0, 0x22, "gfx_table:11:0x22"},
        {33, false, 12, 1, 0x55, "root2:12:0x55:0"},
        {34, true, 13, 1, 0x55, "root3:13:0x55:0"},
        {35, false, 14, 2, 0x1111, "root4:14:2"},
        {36, true, 15, 2, 0x1111, "root5:15:2"},
        {37, false, 16, 3, 0x77, "cmp_cbv:16:0x77"},
        {38, true, 17, 3, 0x77, "gfx_cbv:17:0x77"},
        {39, false, 18, 4, 0x88, "cmp_srv:18:0x88"},
        {40, true, 19, 4, 0x88, "gfx_srv:19:0x88"},
        {41, false, 20, 5, 0x99, "cmp_uav:20:0x99"},
        {42, true, 21, 5, 0x99, "gfx_uav:21:0x99"},
    };
    for (const Case& c : cases) {
        ReDirtyBoth(cl);
        const int psoBefore = g_st.psoCalls;
        const int cmpBefore = g_st.cmpRsCalls;
        const int gfxBefore = g_st.gfxRsCalls;
        const int ibBefore = g_st.ibCalls;
        const int topoBefore = g_st.topoCalls;
        const int fwdBefore = g_st.rootFwdTotal;
        RecTake();

        if (c.kind == 0) {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
            reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, D3D12_GPU_DESCRIPTOR_HANDLE{c.expectVal});
        } else if (c.kind == 1) {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
            reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, static_cast<UINT>(c.expectVal), 0);
        } else if (c.kind == 2) {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
            reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, 2, consts, 0);
        } else {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
            reinterpret_cast<Fn>(vt->s[c.slot])(clp, c.idx, c.expectVal);
        }

        Check(g_st.psoCalls == psoBefore + 1, "hooks 12 setters: restaura host PSO");
        if (c.graphics) {
            Check(g_st.gfxRsCalls == gfxBefore + 1 && g_st.cmpRsCalls == cmpBefore,
                  "hooks 12 setters: graphics restaura solo gfx RS");
            Check(g_st.ibCalls == ibBefore + 1 && g_st.topoCalls == topoBefore + 1,
                  "hooks 12 setters: graphics restaura IB/topo");
        } else {
            Check(g_st.cmpRsCalls == cmpBefore + 1 && g_st.gfxRsCalls == gfxBefore,
                  "hooks 12 setters: compute restaura solo cmp RS");
            Check(g_st.ibCalls == ibBefore && g_st.topoCalls == topoBefore,
                  "hooks 12 setters: compute no toca IB/topo");
        }
        Check(g_st.rootFwdTotal > fwdBefore, "hooks 12 setters: forwardea el setter original");
        Check(g_st.rootFwdLastSlot == (c.slot - 31) && g_st.rootFwdLastIdx == c.idx &&
                  g_st.rootFwdLastVal == c.expectVal,
              "hooks 12 setters: forwardea slot/idx/valor originales");
        const std::vector<std::string> rec = RecTake();
        Check(!rec.empty() && rec.back() == c.expectRec, "hooks 12 setters: registro exacto del root arg");

        auto s = mh::track::GetClState(cl);
        const mh::track::BindState& bs = c.graphics ? s->gfx : s->cmp;
        Check(c.idx < bs.args.size(), "hooks 12 setters: indice trackeado presente");
        if (c.idx < bs.args.size()) {
            const mh::track::RootArg& a = bs.args[c.idx];
            switch (c.kind) {
            case 0:
                Check(a.kind == mh::track::RootArg::Table && a.value == c.expectVal,
                      "hooks 12 setters: tracking Table");
                break;
            case 1:
                Check(a.kind == mh::track::RootArg::Consts && a.consts.size() == 1 && a.consts[0] == 0x55,
                      "hooks 12 setters: tracking Const1");
                break;
            case 2:
                Check(a.kind == mh::track::RootArg::Consts && a.consts.size() == 2 &&
                          a.consts[0] == 0x1111 && a.consts[1] == 0x2222,
                      "hooks 12 setters: tracking ConstN");
                break;
            case 3:
                Check(a.kind == mh::track::RootArg::Cbv && a.value == 0x77, "hooks 12 setters: tracking Cbv");
                break;
            case 4:
                Check(a.kind == mh::track::RootArg::Srv && a.value == 0x88, "hooks 12 setters: tracking Srv");
                break;
            case 5:
                Check(a.kind == mh::track::RootArg::Uav && a.value == 0x99, "hooks 12 setters: tracking Uav");
                break;
            default:
                break;
            }
        }
    }
    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "hooks 12 setters: sin fuga AnyEmuActive");
}

void TestHooksRootSignaturePrepare() {
    g_st.Reset();
    RecTake();
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    SeedHostState(cl, true);
    // Args viejos para verificar que prepare NO los re-aplica.
    {
        auto s = mh::track::GetClState(cl);
        s->cmp.args.resize(1);
        s->cmp.args[0].kind = mh::track::RootArg::Table;
        s->cmp.args[0].value = 0x55;
        s->gfx.args.resize(1);
        s->gfx.args[0].kind = mh::track::RootArg::Table;
        s->gfx.args[0].value = 0x66;
    }
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    using FnRs = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);

    g_st.rootFwdTotal = 0;
    reinterpret_cast<FnRs>(vt->s[29])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x2100)));
    Check(g_st.psoCalls == 1 && g_st.psoLast == 0x1000, "hook set compute RS: prepare restaura PSO host");
    Check(g_st.cmpRsCalls == 1 && g_st.cmpRsLast == 0x2100, "hook set compute RS: forwardea nueva RS");
    Check(g_st.gfxRsCalls == 0 && g_st.ibCalls == 0 && g_st.topoCalls == 0,
          "hook set compute RS: no toca graphics");
    Check(g_st.rootFwdTotal == 0, "hook set compute RS: no re-aplica root bindings viejos");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->cmp.rs == reinterpret_cast<void*>(static_cast<uintptr_t>(0x2100)),
              "hook set compute RS: tracking nueva RS");
        Check(s->cmp.args.empty(), "hook set compute RS: tracking limpia args");
        Check(!s->compute_state_dirty && s->graphics_state_dirty && s->emuActive,
              "hook set compute RS: flags tras prepare");
    }

    reinterpret_cast<FnRs>(vt->s[30])(clp, reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x3100)));
    Check(g_st.psoCalls == 2 && g_st.gfxRsCalls == 1 && g_st.gfxRsLast == 0x3100,
          "hook set graphics RS: prepare PSO + forward nueva RS");
    Check(g_st.ibCalls == 1 && g_st.ibLast == 0x5000 && g_st.topoCalls == 1 && g_st.topoLast == 4,
          "hook set graphics RS: prepare IB/topo");
    Check(g_st.cmpRsCalls == 1, "hook set graphics RS: no re-forwardea compute RS");
    Check(g_st.rootFwdTotal == 0, "hook set graphics RS: no re-aplica root bindings viejos");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->gfx.rs == reinterpret_cast<void*>(static_cast<uintptr_t>(0x3100)),
              "hook set graphics RS: tracking nueva RS");
        Check(s->gfx.args.empty(), "hook set graphics RS: tracking limpia args");
        Check(s->cmp.rs == reinterpret_cast<void*>(static_cast<uintptr_t>(0x2100)),
              "hook set graphics RS: conserva compute RS");
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook set graphics RS: ambos limpios bajan emuActive");
    }
    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "hooks RS: sin fuga AnyEmuActive");
}

void TestHooksDescriptorHeapsCloseAndPipeline() {
    g_st.Reset();
    RecTake();
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    SeedHostState(cl, true);
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    using FnHeaps = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
    using FnClose = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
    using FnSetPso = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);

    reinterpret_cast<FnHeaps>(vt->s[28])(clp, 0, nullptr);
    Check(g_st.cmpRsCalls == 1 && g_st.gfxRsCalls == 1 && g_st.ibCalls == 1 && g_st.topoCalls == 1,
          "hook descriptor heaps: restaura ambas etapas");
    Check(g_st.psoCalls == 2, "hook descriptor heaps: PSO host en ambas etapas");
    Check(g_st.descHeapsCalls == 1, "hook descriptor heaps: forwardea heaps");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook descriptor heaps: flags limpios");
    }

    ReDirtyBoth(cl);
    const HRESULT hr = reinterpret_cast<FnClose>(vt->s[9])(clp);
    Check(hr == S_OK, "hook Close: devuelve S_OK");
    Check(g_st.closeCalls == 1, "hook Close: forwardea Close");
    Check(g_st.cmpRsCalls == 2 && g_st.gfxRsCalls == 2 && g_st.ibCalls == 2 && g_st.topoCalls == 2,
          "hook Close: restaura ambas etapas antes de Close");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->pso == nullptr && s->gfx.rs == nullptr && s->cmp.rs == nullptr,
              "hook Close: OnCmdClose resetea estado trackeado");
        Check(!s->emuActive && !mh::track::AnyEmuActive(), "hook Close: sin fuga AnyEmuActive");
    }

    // SetPipelineState no emulado: restaura ambas etapas antes de trackear/forward.
    CleanupFakeCl(cl);
    g_st.Reset();
    Vt81* vt2 = nullptr;
    FakeClObj* obj2 = MakeHookedFakeCl(&vt2);
    void* cl2 = obj2;
    SeedHostState(cl2, true);
    auto* clp2 = reinterpret_cast<ID3D12GraphicsCommandList*>(obj2);
    reinterpret_cast<FnSetPso>(vt2->s[25])(clp2, reinterpret_cast<ID3D12PipelineState*>(static_cast<uintptr_t>(0x7777)));
    Check(g_st.cmpRsCalls == 1 && g_st.gfxRsCalls == 1 && g_st.ibCalls == 1 && g_st.topoCalls == 1,
          "hook SetPipelineState: restaura ambas etapas");
    Check(g_st.psoCalls == 3 && g_st.psoLast == 0x7777,
          "hook SetPipelineState: PSO host restaurado + nuevo PSO forwardeado");
    {
        auto s = mh::track::GetClState(cl2);
        Check(s->pso == reinterpret_cast<void*>(static_cast<uintptr_t>(0x7777)),
              "hook SetPipelineState: tracking guarda nuevo PSO");
        Check(!s->emuActive, "hook SetPipelineState: emuActive baja");
    }
    CleanupFakeCl(cl2);
    Check(!mh::track::AnyEmuActive(), "hook SetPipelineState: sin fuga AnyEmuActive");
}

void TestHooksTopologyIndexBufferAndDraw() {
    g_st.Reset();
    RecTake();
    Vt81* vt = nullptr;
    FakeClObj* obj = MakeHookedFakeCl(&vt);
    void* cl = obj;
    SeedHostState(cl, true);
    auto* clp = reinterpret_cast<ID3D12GraphicsCommandList*>(obj);
    using FnTopo = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY);
    using FnIb = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
    using FnDispatch = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    using FnDrawIdx = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
    using FnDrawInst = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
    using FnExecInd = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                               ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);

    reinterpret_cast<FnTopo>(vt->s[20])(clp, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(5));
    Check(g_st.topoCalls == 2 && g_st.topoLast == 5,
          "hook IA topology: restaura topo host (4) + forwardea nueva (5)");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->topo == 5 && !s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "hook IA topology: limpia solo graphics y conserva compute activo");
    }

    ReDirtyBoth(cl);
    const int ibBefore = g_st.ibCalls;
    D3D12_INDEX_BUFFER_VIEW newIb{};
    newIb.BufferLocation = 0x6000;
    newIb.SizeInBytes = 36;
    newIb.Format = static_cast<DXGI_FORMAT>(0);
    reinterpret_cast<FnIb>(vt->s[43])(clp, &newIb);
    Check(g_st.ibCalls == ibBefore + 2 && g_st.ibLast == 0x6000,
          "hook IA index buffer: restaura + forwardea nuevo IB");
    {
        auto s = mh::track::GetClState(cl);
        Check(s->hasIb && s->ib.BufferLocation == 0x6000 && s->ib.SizeInBytes == 36,
              "hook IA index buffer: tracking guarda IB nuevo");
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "hook IA index buffer: limpia solo graphics");
    }

    ReDirtyBoth(cl);
    const int psoBeforeDispatch = g_st.psoCalls;
    reinterpret_cast<FnDispatch>(vt->s[14])(clp, 1, 2, 3);
    Check(g_st.dispatchCalls == 1, "hook Dispatch: forwardea Dispatch original");
    Check(g_st.psoCalls == psoBeforeDispatch + 1, "hook Dispatch: FlushEmuState restaura PSO host");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook Dispatch: flush limpia flags");
    }

    ReDirtyBoth(cl);
    reinterpret_cast<FnDrawIdx>(vt->s[13])(clp, 3, 1, 0, 0, 0);
    Check(g_st.drawIdxCalls == 1, "hook DrawIndexedInstanced: forwardea original");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook DrawIndexedInstanced: flush limpia flags");
    }

    ReDirtyBoth(cl);
    reinterpret_cast<FnDrawInst>(vt->s[12])(clp, 3, 1, 0, 0);
    Check(g_st.drawInstCalls == 1, "hook DrawInstanced: forwardea original");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook DrawInstanced: flush limpia flags");
    }

    ReDirtyBoth(cl);
    int dummySig = 0;
    reinterpret_cast<FnExecInd>(vt->s[59])(clp, reinterpret_cast<ID3D12CommandSignature*>(&dummySig), 1, nullptr, 0,
                                          nullptr, 0);
    Check(g_st.execIndirectCalls == 1, "hook ExecuteIndirect non-mesh: forwardea original");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->compute_state_dirty && !s->graphics_state_dirty && !s->emuActive,
              "hook ExecuteIndirect: flush limpia flags");
    }

    // IASetVertexBuffers: restore graphics antes de tracking/forward.
    ReDirtyBoth(cl);
    D3D12_VERTEX_BUFFER_VIEW vb{};
    vb.BufferLocation = 0x7000;
    vb.SizeInBytes = 24;
    vb.StrideInBytes = 12;
    using FnVb = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT,
                                         const D3D12_VERTEX_BUFFER_VIEW*);
    reinterpret_cast<FnVb>(vt->s[44])(clp, 0, 1, &vb);
    Check(g_st.vbCalls == 1, "hook IA vertex buffers: forwardea original");
    {
        auto s = mh::track::GetClState(cl);
        Check(!s->graphics_state_dirty && s->compute_state_dirty && s->emuActive,
              "hook IA vertex buffers: limpia graphics");
    }

    CleanupFakeCl(cl);
    Check(!mh::track::AnyEmuActive(), "hooks IA/draw: sin fuga AnyEmuActive");
}

// ---------------------------------------------------------------------------
// Trazas opt-in MESH_HYBRID_TRACE_ROOTS=1
// ---------------------------------------------------------------------------
std::string ReadAllFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void TestTraceRoots() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path(ec) / ("mesh_hybrid_trace_roots_test_" + std::to_string(stamp));
    if (ec) {
        Check(false, "trace roots: temp_directory_path");
        return;
    }
    fs::remove_all(dir, ec);
    const bool initOk = mh::LogInit(dir.wstring(), false, true, std::wstring(), false);
    Check(initOk, "trace roots: LogInit con captura off");
    const fs::path capture = dir / "capture.jsonl";

    // Apagado por defecto / valores no reconocidos.
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", nullptr);
    mh::emu::ResetTraceRootsStateForTest();
    Check(!mh::emu::TraceRootsEnabled(), "trace roots: apagado si env ausente");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"0");
    mh::emu::ResetTraceRootsStateForTest();
    Check(!mh::emu::TraceRootsEnabled(), "trace roots: '0' apagado");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"yes");
    mh::emu::ResetTraceRootsStateForTest();
    Check(!mh::emu::TraceRootsEnabled(), "trace roots: 'yes' apagado");
    const std::string beforeOff = ReadAllFile(capture);
    mh::emu::TraceRootsEvent("off_evt", "off_detail");
    Check(ReadAllFile(capture) == beforeOff, "trace roots: apagado no escribe capture.jsonl");

    // Acepta "1", "TRUE" y " true " (trim + case-insensitive).
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"1");
    mh::emu::ResetTraceRootsStateForTest();
    Check(mh::emu::TraceRootsEnabled(), "trace roots: '1' activo");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"TRUE");
    mh::emu::ResetTraceRootsStateForTest();
    Check(mh::emu::TraceRootsEnabled(), "trace roots: 'TRUE' activo");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L" true ");
    mh::emu::ResetTraceRootsStateForTest();
    Check(mh::emu::TraceRootsEnabled(), "trace roots: ' true ' activo (trim+case)");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", L"1");
    mh::emu::ResetTraceRootsStateForTest();

    mh::emu::TraceRootsEvent("unit_evt", "detail_no_quotes");
    mh::emu::TraceClRsEvent(0xABC, "host_cs_rs", false, 0xDEF);
    mh::emu::TraceHostRootParam(false, 3, "SetComputeRootDescriptorTable", 0xABC);
    mh::emu::TraceRootParam(0xABC, true, 5, 0x77, "SetGraphicsRoot32BitConstant");

    const std::string txt = ReadAllFile(capture);
    Check(txt.find("{\"type\":\"roots_trace\",\"event\":\"unit_evt\",\"detail\":\"detail_no_quotes\"}\n") !=
              std::string::npos,
          "trace roots: linea exacta roots_trace");
    Check(txt.find("\"event\":\"host_cs_rs\",\"detail\":\"cl=0xabc graphics=0 rs=0xdef\"") != std::string::npos,
          "trace roots: TraceClRsEvent formato exacto");
    Check(txt.find("\"event\":\"host_root_param\",\"detail\":\"cl=0xabc graphics=0 root_param=3 "
                   "kind=SetComputeRootDescriptorTable\"") != std::string::npos,
          "trace roots: TraceHostRootParam formato exacto");
    Check(txt.find("\"detail\":\"cl=0xabc graphics=1 root_param=5 value=0x77 "
                   "kind=SetGraphicsRoot32BitConstant\"") != std::string::npos,
          "trace roots: TraceRootParam formato exacto");

    // bind_root_arg via BindRootArgsImpl (restore graphics con un arg Table).
    g_st.Reset();
    void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xFEED1005ull));
    mh::track::OnCmdDestroyed(cl);
    mh::track::OnCmdReset(cl, nullptr);
    mh::track::GetClState(cl)->emuDirtyReset();
    {
        auto s = mh::track::GetClState(cl);
        s->gfx.rs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x4321));
        s->gfx.args.resize(1);
        s->gfx.args[0].kind = mh::track::RootArg::Table;
        s->gfx.args[0].value = 0x66;
        s->topo = 4;
        mh::track::SetEmuActive(*s, true);
        s->compute_state_dirty = false;
    }
    mh::emu::EmuClOps ops = MakeRecOps();
    mh::emu::RestoreHostGraphicsStateIfDirty(ClPtr(cl), ops);
    mh::track::OnCmdDestroyed(cl);
    const std::string txt2 = ReadAllFile(capture);
    Check(txt2.find("\"event\":\"restore_graphics\",\"detail\":\"cl=0xfeed1005 gfx_rs=0x4321 pso=0x0 "
                    "pso_emu=false topo=4 has_ib=0 cmp_dirty=0 pending=0\"") != std::string::npos,
          "trace roots: restore_graphics formato exacto");
    Check(txt2.find("\"event\":\"bind_root_arg\",\"detail\":\"cl=0xfeed1005 graphics=1 root_param=0 "
                    "kind=table\"") != std::string::npos,
          "trace roots: bind_root_arg formato exacto");
    Check(!mh::track::AnyEmuActive(), "trace roots: sin fuga AnyEmuActive");

    // Limpieza.
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_ROOTS", nullptr);
    mh::emu::ResetTraceRootsStateForTest();
    (void)mh::LogInit(L"", false, false, std::wstring(), false);
    fs::remove_all(dir, ec);
}

}  // namespace

int test_v0106_roots_main() {
    g_failures = 0;
    g_rec.clear();
    TestDirtyFlagsAndTrackTransitions();
    TestRestoreComputeOrderAndNoops();
    TestRestoreGraphicsOrderAndNullIb();
    TestPrepareNewRootSignatureOrder();
    TestHooksRootSettersRestoreAndForward();
    TestHooksAllTwelveSetters();
    TestHooksRootSignaturePrepare();
    TestHooksDescriptorHeapsCloseAndPipeline();
    TestHooksTopologyIndexBufferAndDraw();
    TestTraceRoots();
    if (g_failures == 0) {
        std::printf("test_v0106_roots: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0106_roots: %d fallo(s)\n", g_failures);
    return 1;
}
