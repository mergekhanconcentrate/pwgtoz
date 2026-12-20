// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Pruebas hotfix v0.10.5 (Bloque 1, paridad Rust v0.10.6):
//  - CreateCommandSignature(DISPATCH_MESH) rechazado -> retry stand-in DISPATCH
//    (registra firma mesh, no lee *ppv en fallo, 2 llamadas al original).
//  - ExecuteIndirect(sig=null) fail-safe sin invocar el original.
//  - Cache EmuClOps por (cl, vtable actual) con invalidacion en
//    Reset/Close/ClearState/Release y sin colision con vtable distinta.
//  - Validacion pura y HandleExecuteIndirectMesh: rechazos sin invocar ops.
//  - GPU real con Debug Layer: ExecuteIndirect mesh con casos de rechazo sin
//    crash y 0 errores / 0 warnings en ID3D12InfoQueue (SKIP limpio si el
//    Debug Layer no esta disponible).
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/track.h"

namespace mh::proxy_test {
void HookCommandList(void* obj);
void HookDevice(void* obj);
void HookDevCreateCommandSignatureSlotForTest(void* obj);
void HookClExecuteIndirectSlotForTest(void* obj);
mh::emu::EmuClOps GetClOpsForTest(void* cl);
void InvalidateClOpsForTest(void* cl);
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0105_contract: %s\n", what);
        ++g_failures;
    }
}

// Cuerpos distintos para evitar ICF (/OPT:ICF) en Release.
int FakeUnusedSlot() { return 0; }

int g_execACalls = 0;
int g_execBCalls = 0;

void STDMETHODCALLTYPE FakeOrigExecuteIndirectA(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                                ID3D12Resource*, UINT64, ID3D12Resource*, UINT64) {
    ++g_execACalls;
}

void STDMETHODCALLTYPE FakeOrigExecuteIndirectB(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                                ID3D12Resource*, UINT64, ID3D12Resource*, UINT64) {
    ++g_execBCalls;
}

// ---------------------------------------------------------------------------
// CreateCommandSignature fake
// ---------------------------------------------------------------------------
int g_cmdSigCalls = 0;
bool g_cmdSigLastWasMesh = false;
bool g_cmdSigAcceptStandin = false;
void* g_cmdSigOut = nullptr;

HRESULT STDMETHODCALLTYPE FakeOrigCreateCommandSignature(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                         ID3D12RootSignature*, REFIID, void** ppv) {
    ++g_cmdSigCalls;
    bool isMesh = false;
    bool hasDispatch = false;
    if (desc && desc->pArgumentDescs && desc->NumArgumentDescs > 0 && desc->NumArgumentDescs <= 64) {
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            const D3D12_INDIRECT_ARGUMENT_TYPE t = desc->pArgumentDescs[i].Type;
            if (t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) isMesh = true;
            if (t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) hasDispatch = true;
        }
    }
    g_cmdSigLastWasMesh = isMesh;
    if (isMesh) return E_FAIL;
    if (hasDispatch && g_cmdSigAcceptStandin && ppv) {
        *ppv = g_cmdSigOut;
        return S_OK;
    }
    return E_FAIL;
}

using FnCreateCmdSig = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*,
                                                   ID3D12RootSignature*, REFIID, void**);

struct FakeDev96 {
    void** vtbl = nullptr;
};
struct Vt96 {
    void* s[96];
};

void TestCreateCommandSignatureFallback() {
    using namespace mh::proxy_test;
    auto* vt = new Vt96();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[41] = reinterpret_cast<void*>(&FakeOrigCreateCommandSignature);
    FakeDev96 dev{vt->s};
    HookDevCreateCommandSignatureSlotForTest(&dev);
    Check(vt->s[41] != reinterpret_cast<void*>(&FakeOrigCreateCommandSignature),
          "CreateCommandSignature: slot 41 hookeado");

    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = 12;
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &arg;
    desc.NodeMask = 0;

    auto hookFn = reinterpret_cast<FnCreateCmdSig>(vt->s[41]);

    // Exito: primer intento (mesh) rechazado; stand-in DISPATCH aceptado.
    static int fakeSigObject = 0;
    void* out = nullptr;
    g_cmdSigCalls = 0;
    g_cmdSigLastWasMesh = false;
    g_cmdSigAcceptStandin = true;
    g_cmdSigOut = &fakeSigObject;
    HRESULT hr = hookFn(reinterpret_cast<ID3D12Device*>(&dev), &desc, nullptr, IID_ID3D12CommandSignature, &out);
    Check(SUCCEEDED(hr), "CreateCommandSignature: stand-in DISPATCH devuelve S_OK");
    Check(out == static_cast<void*>(&fakeSigObject), "CreateCommandSignature: *ppv del stand-in");
    Check(g_cmdSigCalls == 2, "CreateCommandSignature: 2 llamadas al original (mesh + stand-in)");
    Check(!g_cmdSigLastWasMesh, "CreateCommandSignature: stand-in reemplaza DISPATCH_MESH por DISPATCH");
    Check(mh::emu::IsMeshCommandSignature(out), "CreateCommandSignature: firma registrada como mesh");

    // La firma registrada debe seguir el camino mesh (Emulated/Failed), nunca
    // reenviar al ExecuteIndirect nativo.
    Check(mh::emu::HandleExecuteIndirectMesh(
              reinterpret_cast<ID3D12GraphicsCommandList6*>(&fakeSigObject), out, 0, nullptr, 0, nullptr, 0,
              mh::emu::EmuClOps{}),
          "CreateCommandSignature: maxCount=0 con sig mesh -> Emulated");
    Check(!mh::emu::HandleExecuteIndirectMesh(
              reinterpret_cast<ID3D12GraphicsCommandList6*>(&fakeSigObject), out, 1, nullptr, 0, nullptr, 0,
              mh::emu::EmuClOps{}),
          "CreateCommandSignature: args nulo con sig mesh -> Failed");
    mh::emu::RegisterCommandSignature(out, nullptr, nullptr, false);
    Check(!mh::emu::IsMeshCommandSignature(out), "CreateCommandSignature: limpieza de registro mesh");

    // Fallo total: no se debe leer *ppv (puntero invalido) y 2 llamadas.
    g_cmdSigCalls = 0;
    g_cmdSigAcceptStandin = false;
    void** bogusPp = reinterpret_cast<void**>(static_cast<uintptr_t>(0x10));
    hr = hookFn(reinterpret_cast<ID3D12Device*>(&dev), &desc, nullptr, IID_ID3D12CommandSignature, bogusPp);
    Check(FAILED(hr), "CreateCommandSignature: fallo total propaga error");
    Check(g_cmdSigCalls == 2, "CreateCommandSignature: fallo total = 2 llamadas al original");

    // Validacion segura: NumArgumentDescs > 64 no se recorre (puntero invalido).
    D3D12_COMMAND_SIGNATURE_DESC badDesc{};
    badDesc.ByteStride = 12;
    badDesc.NumArgumentDescs = 65;
    badDesc.pArgumentDescs = reinterpret_cast<const D3D12_INDIRECT_ARGUMENT_DESC*>(static_cast<uintptr_t>(0x10));
    g_cmdSigCalls = 0;
    g_cmdSigLastWasMesh = false;
    void* badOut = nullptr;
    hr = hookFn(reinterpret_cast<ID3D12Device*>(&dev), &badDesc, nullptr, IID_ID3D12CommandSignature, &badOut);
    Check(FAILED(hr), "CreateCommandSignature: >64 argumentos rechazado");
    Check(g_cmdSigCalls == 1, "CreateCommandSignature: >64 argumentos sin retry");
    Check(!g_cmdSigLastWasMesh, "CreateCommandSignature: >64 argumentos no se leen");
}

// ---------------------------------------------------------------------------
// ExecuteIndirect sig == null fail-safe
// ---------------------------------------------------------------------------
struct FakeClObj {
    void** vtbl = nullptr;
};
struct Vt81 {
    void* s[81];
};

void TestExecuteIndirectNullSignature() {
    using namespace mh::proxy_test;
    auto* vt = new Vt81();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[59] = reinterpret_cast<void*>(&FakeOrigExecuteIndirectA);
    FakeClObj obj{vt->s};
    HookClExecuteIndirectSlotForTest(&obj);
    Check(vt->s[59] != reinterpret_cast<void*>(&FakeOrigExecuteIndirectA),
          "ExecuteIndirect: slot 59 hookeado");

    using FnExec = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                            ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
    auto execFn = reinterpret_cast<FnExec>(vt->s[59]);

    g_execACalls = 0;
    execFn(reinterpret_cast<ID3D12GraphicsCommandList*>(&obj), nullptr, 1, nullptr, 0, nullptr, 0);
    Check(g_execACalls == 0, "ExecuteIndirect: sig nula no invoca el original (0 llamadas)");

    // Firma no-mesh no nula: si reenvia al original.
    int dummySig = 0;
    execFn(reinterpret_cast<ID3D12GraphicsCommandList*>(&obj),
           reinterpret_cast<ID3D12CommandSignature*>(&dummySig), 1, nullptr, 0, nullptr, 0);
    Check(g_execACalls == 1, "ExecuteIndirect: firma no-mesh no nula reenvia al original");
}

// ---------------------------------------------------------------------------
// Cache EmuClOps por (cl, vtable actual) e invalidacion
// ---------------------------------------------------------------------------
struct FakeClLife {
    void** vtbl = nullptr;
};

ULONG STDMETHODCALLTYPE FakeClAddRef(IUnknown*) { return 2; }

int g_fakeReleaseCalls = 0;
ULONG STDMETHODCALLTYPE FakeClRelease(IUnknown*) {
    ++g_fakeReleaseCalls;
    return 1;
}

HRESULT STDMETHODCALLTYPE FakeClQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList))) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE FakeClClose(ID3D12GraphicsCommandList*) { return S_OK; }
HRESULT STDMETHODCALLTYPE FakeClReset(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*) {
    return S_OK;
}
void STDMETHODCALLTYPE FakeClClearState(ID3D12GraphicsCommandList*, ID3D12PipelineState*) {}
D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE FakeClGetType(ID3D12CommandList*) {
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

Vt81* MakeClVtable() {
    auto* vt = new Vt81();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[0] = reinterpret_cast<void*>(&FakeClQi);
    vt->s[1] = reinterpret_cast<void*>(&FakeClAddRef);
    vt->s[2] = reinterpret_cast<void*>(&FakeClRelease);
    vt->s[8] = reinterpret_cast<void*>(&FakeClGetType);
    vt->s[9] = reinterpret_cast<void*>(&FakeClClose);
    vt->s[10] = reinterpret_cast<void*>(&FakeClReset);
    vt->s[11] = reinterpret_cast<void*>(&FakeClClearState);
    vt->s[59] = reinterpret_cast<void*>(&FakeOrigExecuteIndirectA);
    return vt;
}

bool SameFn(void (STDMETHODCALLTYPE* a)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                       ID3D12Resource*, UINT64, ID3D12Resource*, UINT64),
            void (STDMETHODCALLTYPE* b)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                       ID3D12Resource*, UINT64, ID3D12Resource*, UINT64)) {
    return reinterpret_cast<const void*>(a) == reinterpret_cast<const void*>(b);
}

enum class LifecycleKind { kReset, kClose, kClearState, kRelease };

void TestClOpsCacheInvalidationLifecycle(LifecycleKind kind, const char* label) {
    using namespace mh::proxy_test;
    Vt81* vt = MakeClVtable();
    auto* obj = new FakeClLife();
    obj->vtbl = vt->s;
    HookCommandList(obj);

    // Cache inicial: original A.
    mh::emu::EmuClOps opsA = GetClOpsForTest(obj);
    Check(SameFn(opsA.executeIndirect, &FakeOrigExecuteIndirectA), label);

    // Misma direccion de vtable reescrita (COPY -> DIRECT): original B.
    vt->s[59] = reinterpret_cast<void*>(&FakeOrigExecuteIndirectB);
    HookClExecuteIndirectSlotForTest(obj);  // registra B sin invalidar el cache

    using FnReset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*,
                                                ID3D12PipelineState*);
    using FnClose = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
    using FnClear = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
    using FnRelease = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
    switch (kind) {
    case LifecycleKind::kReset:
        reinterpret_cast<FnReset>(vt->s[10])(reinterpret_cast<ID3D12GraphicsCommandList*>(obj), nullptr, nullptr);
        break;
    case LifecycleKind::kClose:
        reinterpret_cast<FnClose>(vt->s[9])(reinterpret_cast<ID3D12GraphicsCommandList*>(obj));
        break;
    case LifecycleKind::kClearState:
        reinterpret_cast<FnClear>(vt->s[11])(reinterpret_cast<ID3D12GraphicsCommandList*>(obj), nullptr);
        break;
    case LifecycleKind::kRelease:
        g_fakeReleaseCalls = 0;
        reinterpret_cast<FnRelease>(vt->s[2])(reinterpret_cast<IUnknown*>(obj));
        Check(g_fakeReleaseCalls >= 1, "cache: Release invoca el original");
        break;
    }

    mh::emu::EmuClOps opsB = GetClOpsForTest(obj);
    Check(SameFn(opsB.executeIndirect, &FakeOrigExecuteIndirectB),
          "cache: invalidacion por lifecycle devuelve original B (no A)");

    InvalidateClOpsForTest(obj);
    mh::track::OnCmdDestroyed(obj);
    mh::emu::OnClDestroyed(obj);
    delete obj;
}

void TestClOpsCacheLifecycleAndVtableKey() {
    using namespace mh::proxy_test;
    TestClOpsCacheInvalidationLifecycle(LifecycleKind::kReset, "cache: inicial A (Reset)");
    TestClOpsCacheInvalidationLifecycle(LifecycleKind::kClose, "cache: inicial A (Close)");
    TestClOpsCacheInvalidationLifecycle(LifecycleKind::kClearState, "cache: inicial A (ClearState)");
    TestClOpsCacheInvalidationLifecycle(LifecycleKind::kRelease, "cache: inicial A (Release)");

    // Misma CL con vtable distinta: la clave incluye el puntero de vtable.
    Vt81* vt1 = MakeClVtable();
    auto* obj = new FakeClLife();
    obj->vtbl = vt1->s;
    HookCommandList(obj);
    mh::emu::EmuClOps ops1 = GetClOpsForTest(obj);
    Check(SameFn(ops1.executeIndirect, &FakeOrigExecuteIndirectA), "cache: vtable1 resuelve A");

    auto* vt2 = new Vt81();
    for (void*& p : vt2->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt2->s[59] = reinterpret_cast<void*>(&FakeOrigExecuteIndirectB);
    obj->vtbl = vt2->s;
    mh::emu::EmuClOps ops2 = GetClOpsForTest(obj);
    Check(SameFn(ops2.executeIndirect, &FakeOrigExecuteIndirectB),
          "cache: vtable distinta misma CL no colisiona");

    InvalidateClOpsForTest(obj);
    mh::track::OnCmdDestroyed(obj);
    mh::emu::OnClDestroyed(obj);
    delete obj;
}

// ---------------------------------------------------------------------------
// Validacion pura y rechazos de HandleExecuteIndirectMesh sin invocar ops
// ---------------------------------------------------------------------------
int g_opsCalls = 0;
int g_execCalls = 0;

void StubBarrier(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpBarrier(ID3D12GraphicsCommandList* c, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    StubBarrier(c, n, b);
}
void STDMETHODCALLTYPE OpSetPso(ID3D12GraphicsCommandList*, ID3D12PipelineState*) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetRs(ID3D12GraphicsCommandList*, ID3D12RootSignature*) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetTable(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetConsts(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetVa(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetIb(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpSetTopo(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpDispatch(ID3D12GraphicsCommandList*, UINT, UINT, UINT) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpDrawInst(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpDrawIndexed(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpExecIndirect(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*,
                                     UINT64, ID3D12Resource*, UINT64) {
    ++g_opsCalls;
    ++g_execCalls;
}
void STDMETHODCALLTYPE OpCopyBuf(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64) {
    ++g_opsCalls;
}
void STDMETHODCALLTYPE OpEndQuery(ID3D12GraphicsCommandList*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT) { ++g_opsCalls; }
void STDMETHODCALLTYPE OpResolveQuery(ID3D12GraphicsCommandList*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT,
                                     ID3D12Resource*, UINT64) {
    ++g_opsCalls;
}
HRESULT StubCreateBuffer(ID3D12Device*, D3D12_HEAP_TYPE, UINT64, D3D12_RESOURCE_FLAGS, D3D12_RESOURCE_STATES,
                         ID3D12Resource**) {
    ++g_opsCalls;
    return E_FAIL;
}
HRESULT StubCreateCmdSig(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**) {
    ++g_opsCalls;
    return E_FAIL;
}
HRESULT StubCreateComputePso(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**) {
    ++g_opsCalls;
    return E_FAIL;
}
HRESULT StubCreateGfxPso(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**) {
    ++g_opsCalls;
    return E_FAIL;
}
HRESULT StubCreateRootSig(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**) {
    ++g_opsCalls;
    return E_FAIL;
}

mh::emu::EmuClOps MakeCountingOps() {
    using namespace mh::emu;
    EmuClOps ops;
    ops.resourceBarrier = &OpBarrier;
    ops.setPipelineState = &OpSetPso;
    ops.setComputeRootSignature = &OpSetRs;
    ops.setGraphicsRootSignature = &OpSetRs;
    ops.setComputeRootDescriptorTable = &OpSetTable;
    ops.setGraphicsRootDescriptorTable = &OpSetTable;
    ops.setComputeRoot32BitConstants = &OpSetConsts;
    ops.setGraphicsRoot32BitConstants = &OpSetConsts;
    ops.setComputeRootConstantBufferView = &OpSetVa;
    ops.setGraphicsRootConstantBufferView = &OpSetVa;
    ops.setComputeRootShaderResourceView = &OpSetVa;
    ops.setGraphicsRootShaderResourceView = &OpSetVa;
    ops.setComputeRootUnorderedAccessView = &OpSetVa;
    ops.setGraphicsRootUnorderedAccessView = &OpSetVa;
    ops.iasetIndexBuffer = &OpSetIb;
    ops.iasetPrimitiveTopology = &OpSetTopo;
    ops.dispatch = &OpDispatch;
    ops.drawInstanced = &OpDrawInst;
    ops.drawIndexedInstanced = &OpDrawIndexed;
    ops.executeIndirect = &OpExecIndirect;
    ops.copyBufferRegion = &OpCopyBuf;
    ops.endQuery = &OpEndQuery;
    ops.resolveQueryData = &OpResolveQuery;
    ops.createBuffer = &StubCreateBuffer;
    ops.createCommandSignature = &StubCreateCmdSig;
    ops.createComputePso = &StubCreateComputePso;
    ops.createGfxPso = &StubCreateGfxPso;
    ops.createRootSignature = &StubCreateRootSig;
    return ops;
}

void TestPureValidationHelpers() {
    using namespace mh::emu;
    auto simpleLayout = [](uint32_t stride) {
        CommandSignatureLayout l;
        l.supported = true;
        l.reason = "ok";
        l.byteStride = stride;
        l.numArgs = 1;
        l.meshArgIndex = 0;
        l.meshOffset = 0;
        l.prefixBytes = 0;
        l.totalArgBytes = 12;
        l.simple = (stride == 12);
        l.hasPrefixArgs = false;
        return l;
    };

    CommandSignatureLayout ok = simpleLayout(12);
    Check(ValidateIndirectLayout(ok, 1) == nullptr, "layout: stride 12 valido");
    Check(ValidateIndirectLayout(ok, 4096) == nullptr, "layout: maxCount 4096 valido");
    CommandSignatureLayout bad = simpleLayout(12);
    bad.supported = false;
    Check(ValidateIndirectLayout(bad, 1) != nullptr, "layout: firma no soportada rechazada");
    for (uint32_t stride : {0u, 1u, 3u, 5u, 516u, 1024u}) {
        CommandSignatureLayout s = simpleLayout(stride);
        Check(ValidateIndirectLayout(s, 1) != nullptr, "layout: stride invalido rechazado");
    }
    Check(ValidateIndirectLayout(ok, 4097) != nullptr, "layout: maxCount 4097 rechazado");
    CommandSignatureLayout off = simpleLayout(12);
    off.meshOffset = 4;
    Check(ValidateIndirectLayout(off, 1) != nullptr, "layout: mesh_offset fuera de record rechazado");
    CommandSignatureLayout offHuge = simpleLayout(12);
    offHuge.meshOffset = 0xFFFFFFFFu;
    Check(ValidateIndirectLayout(offHuge, 1) != nullptr, "layout: mesh_offset overflow rechazado");
    CommandSignatureLayout okOffset = simpleLayout(24);
    okOffset.meshOffset = 12;
    Check(ValidateIndirectLayout(okOffset, 1) == nullptr, "layout: mesh_offset al final valido");

    const int32_t good[6] = {0, 1, 2, 3, 4, 5};
    const void* rs = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x10));
    const void* comp = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x20));
    const void* gfx = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x30));
    Check(IndirectPsoReady(false, rs, rs, comp, gfx, good, true, false), "pso: fast disponible valido");
    Check(IndirectPsoReady(false, rs, rs, comp, gfx, good, false, true), "pso: fallback disponible valido");
    Check(!IndirectPsoReady(false, rs, rs, comp, gfx, good, false, false), "pso: degradado sin variantes rechazado");
    Check(!IndirectPsoReady(true, rs, rs, comp, gfx, good, true, true), "pso: rechazado rechazado");
    Check(!IndirectPsoReady(false, reinterpret_cast<const void*>(static_cast<uintptr_t>(0x11)), rs, comp, gfx, good,
                             true, true),
          "pso: root signature CL distinta rechazada");
    Check(!IndirectPsoReady(false, nullptr, nullptr, comp, gfx, good, true, true),
          "pso: game_rs nulo rechazado");
    Check(!IndirectPsoReady(false, rs, rs, nullptr, gfx, good, true, true), "pso: compute_rs nulo rechazado");
    Check(!IndirectPsoReady(false, rs, rs, comp, nullptr, good, true, true), "pso: gfx_rs nulo rechazado");
    int32_t badIdx[6] = {0, 1, 2, 3, 4, 5};
    badIdx[2] = -1;
    Check(!IndirectPsoReady(false, rs, rs, comp, gfx, badIdx, true, true), "pso: indice emu negativo rechazado");

    CommandSignatureLayout pref;
    pref.supported = true;
    pref.reason = "ok";
    pref.byteStride = 16;
    pref.prefixBytes = 4;
    pref.numArgs = 2;
    pref.meshArgIndex = 1;
    pref.meshOffset = 4;
    pref.totalArgBytes = 16;
    pref.hasPrefixArgs = true;
    IndirectPrefixArg parg;
    parg.type = static_cast<uint32_t>(IndirectArgType::kRootConstant);
    parg.offset = 0;
    parg.size = 4;
    parg.rootParamIndex = 0;
    parg.destOffsetDwords = 0;
    parg.numDwords = 1;
    pref.prefixArgs.push_back(parg);

    uint32_t strideOut = 0;
    Check(!ValidateInternalSignatureLayout(simpleLayout(12), static_cast<uint32_t>(IndirectArgType::kDispatch), 12,
                                           &strideOut),
          "internal sig: prefixBytes=0 rechazado");
    CommandSignatureLayout unsup = pref;
    unsup.supported = false;
    Check(!ValidateInternalSignatureLayout(unsup, static_cast<uint32_t>(IndirectArgType::kDispatch), 12, &strideOut),
          "internal sig: layout unsupported rechazado");
    Check(!ValidateInternalSignatureLayout(pref, 0u, 20, &strideOut), "internal sig: tail generico rechazado");
    Check(!ValidateInternalSignatureLayout(pref, static_cast<uint32_t>(IndirectArgType::kDispatch), 20, &strideOut),
          "internal sig: DISPATCH con 20 bytes rechazado");
    Check(!ValidateInternalSignatureLayout(pref, static_cast<uint32_t>(IndirectArgType::kDrawIndexed), 12, &strideOut),
          "internal sig: DRAW_INDEXED con 12 bytes rechazado");
    CommandSignatureLayout mismatch = pref;
    mismatch.numArgs = 3;
    Check(!ValidateInternalSignatureLayout(mismatch, static_cast<uint32_t>(IndirectArgType::kDispatch), 12, &strideOut),
          "internal sig: numArgs no coincide con prefijos rechazado");
    CommandSignatureLayout tooBig = pref;
    tooBig.prefixBytes = 504;
    tooBig.byteStride = 516;
    Check(!ValidateInternalSignatureLayout(tooBig, static_cast<uint32_t>(IndirectArgType::kDispatch), 12, &strideOut),
          "internal sig: stride > 512 rechazado");
    CommandSignatureLayout unaligned = pref;
    unaligned.prefixBytes = 5;
    unaligned.byteStride = 20;
    Check(!ValidateInternalSignatureLayout(unaligned, static_cast<uint32_t>(IndirectArgType::kDispatch), 12,
                                           &strideOut),
          "internal sig: stride no multiplo de 4 rechazado");
    Check(ValidateInternalSignatureLayout(pref, static_cast<uint32_t>(IndirectArgType::kDispatch), 12, &strideOut) &&
              strideOut == 16,
          "internal sig: DISPATCH valido stride 16");
    Check(ValidateInternalSignatureLayout(pref, static_cast<uint32_t>(IndirectArgType::kDrawIndexed), 20,
                                          &strideOut) &&
              strideOut == 24,
          "internal sig: DRAW_INDEXED valido stride 24");

    const uint32_t kDispatch = static_cast<uint32_t>(IndirectArgType::kDispatch);
    const uint32_t kDrawIndexed = static_cast<uint32_t>(IndirectArgType::kDrawIndexed);
    const uint64_t fp = InternalSigLayoutFingerprint(pref, kDispatch, 12);
    Check(fp == InternalSigLayoutFingerprint(pref, kDispatch, 12), "internal sig: fingerprint determinista");
    Check(fp != InternalSigLayoutFingerprint(pref, kDrawIndexed, 20),
          "internal sig: fingerprint distingue tail");
    CommandSignatureLayout pref2 = pref;
    pref2.prefixArgs[0].rootParamIndex = 3;
    Check(fp != InternalSigLayoutFingerprint(pref2, kDispatch, 12),
          "internal sig: fingerprint incluye prefix args");
    pref2.prefixArgs[0].rootParamIndex = 0;
    pref2.byteStride = 20;
    Check(fp != InternalSigLayoutFingerprint(pref2, kDispatch, 12),
          "internal sig: fingerprint incluye byteStride");
}

// ---------------------------------------------------------------------------
// Fakes ID3D12Resource para ExecuteIndirect
// ---------------------------------------------------------------------------
struct FakeRes {
    void** vtbl = nullptr;
    D3D12_RESOURCE_DESC desc{};
    UINT64 va = 0;
    D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
};
struct VtRes {
    void* s[16];
};

// ABI MSVC x64 de un metodo COM que devuelve struct grande: this en RCX,
// puntero de salida en RDX, retorno en RAX = puntero de salida.
D3D12_RESOURCE_DESC* STDMETHODCALLTYPE FakeResGetDesc(void* self, D3D12_RESOURCE_DESC* out) {
    if (out) *out = reinterpret_cast<FakeRes*>(self)->desc;
    return out;
}
UINT64 STDMETHODCALLTYPE FakeResGetVa(ID3D12Resource* self) { return reinterpret_cast<FakeRes*>(self)->va; }
HRESULT STDMETHODCALLTYPE FakeResGetHeap(ID3D12Resource* self, D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS* hf) {
    auto* r = reinterpret_cast<FakeRes*>(self);
    if (hp) {
        *hp = D3D12_HEAP_PROPERTIES{};
        hp->Type = r->heap;
    }
    if (hf) *hf = D3D12_HEAP_FLAG_NONE;
    return S_OK;
}

VtRes* MakeResVtable() {
    auto* vt = new VtRes();
    for (void*& p : vt->s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt->s[10] = reinterpret_cast<void*>(&FakeResGetDesc);
    vt->s[11] = reinterpret_cast<void*>(&FakeResGetVa);
    vt->s[14] = reinterpret_cast<void*>(&FakeResGetHeap);
    return vt;
}

FakeRes MakeFakeRes(VtRes* vt, UINT64 width, UINT64 va, D3D12_HEAP_TYPE heap) {
    FakeRes r;
    r.vtbl = vt->s;
    r.desc = D3D12_RESOURCE_DESC{};
    r.desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    r.desc.Alignment = 0;
    r.desc.Width = width;
    r.desc.Height = 1;
    r.desc.DepthOrArraySize = 1;
    r.desc.MipLevels = 1;
    r.desc.Format = DXGI_FORMAT_UNKNOWN;
    r.desc.SampleDesc = {1, 0};
    r.desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    r.desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    r.va = va;
    r.heap = heap;
    return r;
}

void RegisterFakeSig(int* token, uint32_t stride) {
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = stride;
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &arg;
    desc.NodeMask = 0;
    mh::emu::RegisterCommandSignature(token, &desc, nullptr, true);
}

void TestExecuteIndirectRejectionsNoOps() {
    using namespace mh::proxy_test;
    VtRes* resVt = MakeResVtable();
    const mh::emu::EmuClOps ops = MakeCountingOps();
    static int fakeClToken = 0;
    int* selfToken = &fakeClToken;
    auto* fakeCl = reinterpret_cast<ID3D12GraphicsCommandList6*>(selfToken);

    int sigToken = 0;
    void* sig = &sigToken;
    RegisterFakeSig(&sigToken, 12);

    auto run = [&](UINT maxCount, ID3D12Resource* args, UINT64 argsOff, ID3D12Resource* countBuf,
                   UINT64 countOff) -> bool {
        g_opsCalls = 0;
        g_execCalls = 0;
        return mh::emu::HandleExecuteIndirectMesh(fakeCl, sig, maxCount, args, argsOff, countBuf, countOff, ops);
    };

    // maxCount == 0 es no-op puro.
    Check(run(0, nullptr, 0, nullptr, 0), "rechazo: maxCount=0 no-op true");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: maxCount=0 sin ops");

    // stride invalido / malla no soportada via firma registrada.
    int sigZero = 0;
    RegisterFakeSig(&sigZero, 0);
    g_opsCalls = 0;
    g_execCalls = 0;
    Check(!mh::emu::HandleExecuteIndirectMesh(fakeCl, &sigZero, 1, nullptr, 0, nullptr, 0, ops),
          "rechazo: firma no soportada");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: firma no soportada sin ops");
    mh::emu::RegisterCommandSignature(&sigZero, nullptr, nullptr, false);

    int sigBig = 0;
    RegisterFakeSig(&sigBig, 516);
    g_opsCalls = 0;
    g_execCalls = 0;
    Check(!mh::emu::HandleExecuteIndirectMesh(fakeCl, &sigBig, 1, nullptr, 0, nullptr, 0, ops),
          "rechazo: stride 516");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: stride 516 sin ops");
    mh::emu::RegisterCommandSignature(&sigBig, nullptr, nullptr, false);

    // maxCount > 4096.
    Check(!run(4097, nullptr, 0, nullptr, 0), "rechazo: maxCount 4097");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: maxCount 4097 sin ops");

    // args nulo.
    Check(!run(1, nullptr, 0, nullptr, 0), "rechazo: args nulo");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: args nulo sin ops");

    FakeRes args = MakeFakeRes(resVt, 256, 0x10000, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes argsSmall = MakeFakeRes(resVt, 16, 0x10000, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes argsNoVa = MakeFakeRes(resVt, 256, 0, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes argsRb = MakeFakeRes(resVt, 256, 0x10000, D3D12_HEAP_TYPE_READBACK);
    FakeRes count = MakeFakeRes(resVt, 32, 0x20000, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes countSmall = MakeFakeRes(resVt, 8, 0x20000, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes countNoVa = MakeFakeRes(resVt, 32, 0, D3D12_HEAP_TYPE_DEFAULT);
    FakeRes countRb = MakeFakeRes(resVt, 32, 0x20000, D3D12_HEAP_TYPE_READBACK);
    auto* argsPtr = reinterpret_cast<ID3D12Resource*>(&args);
    auto* countPtr = reinterpret_cast<ID3D12Resource*>(&count);

    Check(!run(1, argsPtr, 2, nullptr, 0), "rechazo: offset no alineado");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: offset no alineado sin ops");

    Check(!run(2, reinterpret_cast<ID3D12Resource*>(&argsSmall), 0, nullptr, 0),
          "rechazo: rango de argument buffer invalido");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: rango args sin ops");

    Check(!run(1, reinterpret_cast<ID3D12Resource*>(&argsNoVa), 0, nullptr, 0),
          "rechazo: argument buffer sin GPU VA");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: args sin VA sin ops");

    Check(!run(1, reinterpret_cast<ID3D12Resource*>(&argsRb), 0, nullptr, 0),
          "rechazo: argument buffer en READBACK");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: args READBACK sin ops");

    Check(!run(1, argsPtr, 0, countPtr, 2), "rechazo: CountBufferOffset no alineado");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: count offset sin ops");

    Check(!run(1, argsPtr, 0, reinterpret_cast<ID3D12Resource*>(&countSmall), 8),
          "rechazo: count buffer rango invalido");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: count rango sin ops");

    Check(!run(1, argsPtr, 0, countPtr, UINT64_MAX - 1), "rechazo: count offset overflow");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: count overflow sin ops");

    Check(!run(1, argsPtr, 0, reinterpret_cast<ID3D12Resource*>(&countNoVa), 0),
          "rechazo: count buffer sin GPU VA");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: count sin VA sin ops");

    Check(!run(1, argsPtr, 0, reinterpret_cast<ID3D12Resource*>(&countRb), 0),
          "rechazo: count buffer en READBACK");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: count READBACK sin ops");

    // Geometria valida pero sin PSO emulado en la CL -> rechazo sin ops.
    Check(!run(1, argsPtr, 0, nullptr, 0), "rechazo: PSO no emulado");
    Check(g_opsCalls == 0 && g_execCalls == 0, "rechazo: PSO no emulado sin ops");

    mh::track::OnCmdDestroyed(selfToken);
    mh::emu::OnClDestroyed(selfToken);
    mh::emu::RegisterCommandSignature(sig, nullptr, nullptr, false);
}

// ---------------------------------------------------------------------------
// GPU real con Debug Layer 0/0
// ---------------------------------------------------------------------------
int TestGpuExecuteIndirectDebugLayer() {
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("test_v0105_execute_indirect_gpu: SKIP (SystemDirectory)\n");
        return 0;
    }
    std::wstring path(sys);
    path += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(path.c_str());
    if (!mod) {
        std::printf("test_v0105_execute_indirect_gpu: SKIP (System32\\d3d12.dll no cargable)\n");
        return 0;
    }
    // Agility SDK local opcional (D3D12\D3D12Core.dll junto al exe).
    {
        wchar_t exePath[2048] = {};
        const DWORD elen = GetModuleFileNameW(nullptr, exePath, 2048);
        if (elen > 0 && elen < 2048) {
            std::wstring exeDir(exePath, elen);
            const size_t slash = exeDir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                exeDir.resize(slash);
                const std::wstring corePath = exeDir + L"\\D3D12\\D3D12Core.dll";
                if (GetFileAttributesW(corePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    using FnGetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
                    auto getInterface = reinterpret_cast<FnGetInterface>(
                        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetInterface")));
                    if (getInterface) {
                        ID3D12SDKConfiguration* cfg = nullptr;
                        if (SUCCEEDED(getInterface(CLSID_D3D12SDKConfiguration, __uuidof(ID3D12SDKConfiguration),
                                                   reinterpret_cast<void**>(&cfg))) &&
                            cfg) {
                            wchar_t oldCwd[2048] = {};
                            const DWORD cwdLen = GetCurrentDirectoryW(2048, oldCwd);
                            SetCurrentDirectoryW(exeDir.c_str());
                            (void)cfg->SetSDKVersion(618, ".\\D3D12\\");
                            if (cwdLen > 0 && cwdLen < 2048) SetCurrentDirectoryW(oldCwd);
                            cfg->Release();
                        }
                    }
                }
            }
        }
    }
    using FnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto getDebugInterface = reinterpret_cast<FnGetDebugInterface>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetDebugInterface")));
    auto createDevice = reinterpret_cast<FnCreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateDevice")));
    if (!createDevice) {
        FreeLibrary(mod);
        std::printf("test_v0105_execute_indirect_gpu: SKIP (sin D3D12CreateDevice)\n");
        return 0;
    }
    if (!getDebugInterface) {
        FreeLibrary(mod);
        std::printf("test_v0105_execute_indirect_gpu: SKIP (sin D3D12GetDebugInterface)\n");
        return 0;
    }
    ID3D12Debug* debug = nullptr;
    HRESULT hr = getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug));
    if (FAILED(hr) || !debug) {
        FreeLibrary(mod);
        std::printf("test_v0105_execute_indirect_gpu: SKIP (Debug Layer no disponible hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    debug->EnableDebugLayer();
    debug->Release();

    ID3D12Device* dev = nullptr;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev));
        if (SUCCEEDED(hr) && dev) break;
    }
    if (FAILED(hr) || !dev) {
        FreeLibrary(mod);
        std::printf("test_v0105_execute_indirect_gpu: SKIP (sin dispositivo D3D12, hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    ID3D12InfoQueue* iq = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&iq))) || !iq) {
        dev->Release();
        FreeLibrary(mod);
        std::printf("test_v0105_execute_indirect_gpu: SKIP (ID3D12InfoQueue no disponible)\n");
        return 0;
    }
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    mh::proxy_test::HookDevice(dev);

    ID3D12CommandAllocator* alloc = nullptr;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    Check(SUCCEEDED(hr) && alloc, "GPU: CreateCommandAllocator");
    ID3D12GraphicsCommandList* cl = nullptr;
    if (alloc) {
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl));
    }
    Check(SUCCEEDED(hr) && cl, "GPU: CreateCommandList");

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 256;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* argsBuf = nullptr;
    hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&argsBuf));
    Check(SUCCEEDED(hr) && argsBuf, "GPU: CreateCommittedResource args");

    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC sd{};
    sd.ByteStride = 12;
    sd.NumArgumentDescs = 1;
    sd.pArgumentDescs = &arg;
    sd.NodeMask = 0;
    ID3D12CommandSignature* sig = nullptr;
    hr = dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&sig));
    Check(SUCCEEDED(hr) && sig != nullptr, "GPU: CreateCommandSignature(DISPATCH_MESH o stand-in)");
    if (sig) Check(mh::emu::IsMeshCommandSignature(sig), "GPU: firma registrada como mesh");

    // Limpiar mensajes de setup (p.ej. fallback DISPATCH_MESH en GPUs sin mesh)
    // para medir solo los errores/warnings de los ExecuteIndirect rechazados.
    iq->ClearStoredMessages();
    if (cl && sig) {
        // sig nula: fail-safe sin invocar el original.
        cl->ExecuteIndirect(nullptr, 1, argsBuf, 0, nullptr, 0);
        // maxCount > 4096.
        cl->ExecuteIndirect(sig, 4097, argsBuf, 0, nullptr, 0);
        // ArgumentBufferOffset no alineado a 4.
        cl->ExecuteIndirect(sig, 1, argsBuf, 2, nullptr, 0);
        // Argument buffer nulo.
        cl->ExecuteIndirect(sig, 1, nullptr, 0, nullptr, 0);
    }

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
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_ERROR)) {
            ++errors;
        } else if (sev == static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            ++warnings;
        }
        if (sev <= static_cast<int>(D3D12_MESSAGE_SEVERITY_WARNING)) {
            std::string desc;
            if (msg->pDescription && msg->DescriptionByteLength > 0) {
                desc.assign(msg->pDescription, static_cast<size_t>(msg->DescriptionByteLength));
            }
            std::fprintf(stderr, "[v0105-gpu-debug] severity=%d id=%d desc=%s\n", sev,
                         static_cast<int>(msg->ID), desc.c_str());
        }
    }
    Check(errors == 0, "GPU: ID3D12InfoQueue 0 errores en ExecuteIndirect rechazados");
    Check(warnings == 0, "GPU: ID3D12InfoQueue 0 warnings en ExecuteIndirect rechazados");
    Check(SUCCEEDED(dev->GetDeviceRemovedReason()), "GPU: device no removido");

    if (cl) {
        (void)cl->Close();
        cl->Release();
    }
    if (sig) sig->Release();
    if (argsBuf) argsBuf->Release();
    if (alloc) alloc->Release();
    iq->Release();
    dev->Release();
    FreeLibrary(mod);
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
    return g_failures == 0 ? 0 : 1;
}

}  // namespace

int test_v0105_contract_main() {
    g_failures = 0;
    TestCreateCommandSignatureFallback();
    TestExecuteIndirectNullSignature();
    TestClOpsCacheLifecycleAndVtableKey();
    TestPureValidationHelpers();
    TestExecuteIndirectRejectionsNoOps();
    if (g_failures == 0) {
        std::printf("test_v0105_contract: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0105_contract: %d fallo(s)\n", g_failures);
    return 1;
}

int test_v0105_gpu_execute_indirect_main() {
    g_failures = 0;
    const int rc = TestGpuExecuteIndirectDebugLayer();
    if (rc == 0 && g_failures == 0) {
        std::printf("test_v0105_execute_indirect_gpu: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0105_execute_indirect_gpu: %d fallo(s)\n", g_failures);
    return 1;
}
