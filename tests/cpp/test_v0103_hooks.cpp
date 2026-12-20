// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias hotfix v0.10.3 (sin GPU): cierre de vias de escape de
// vtables CL/Device, paridad con refs/mesh-hybrid-rs commit c3687d4.
// Cubre:
//  - filtros de QueryInterface (Device0..17 vs no-device; CL hookable vs base)
//  - List7::Barrier no se parchea si QI List7 falla
//  - QI hook parchea vtables superiores on-the-fly sin Release del out
//  - re-hook tras swap de vtable en Reset/Close/ExecuteCommandLists/ensure
//  - overflow de SlotTab (128 vtables + contador/warning)
//  - reentrancia de QueryInterface (guardas thread_local)
#include <windows.h>
#include <d3d12.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/log.h"
#include "../../src/proxy/topo_cache.h"

namespace mh::proxy_test {
void HookCommandList(void* obj);
void HookDevice(void* obj);
void HookQueue(void* obj);
void HookFactory(void* obj);
void HookSdkConfig(void* obj);
void EnsureCommandListHooked(void* obj);
void HookDevQueryInterfaceSlot(void* obj);
bool ClCoreHooksInstalled(void* obj);
bool ClBarrierSlotHooked(void* obj);
bool RiidIsDeviceQi(const GUID& g);
bool RiidIsHookableClQi(const GUID& g);
void ScanBarrierGroupsForTest(const D3D12_BARRIER_GROUP* groups, UINT numGroups);
void ResetTraceClStateForTest();
std::string FormatClTraceLineForTest(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter,
                                     uint32_t type, bool hasList6, bool hasList7, bool hooked);
void EmitClTraceForTest(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type,
                        bool hasList6, bool hasList7, bool hooked);
void HookSlotTest(void* obj, int slot, void* hook);
void* OrigForTest(void* obj);
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0103_hooks: %s\n", what);
        ++g_failures;
    }
}

inline bool GuidEq(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }

size_t CountNeedle(const std::string& s, const std::string& needle) {
    size_t n = 0;
    if (needle.empty()) return 0;
    for (size_t pos = 0; (pos = s.find(needle, pos)) != std::string::npos; pos += needle.size()) ++n;
    return n;
}

std::string FindLineContaining(const std::string& text, const std::string& needle) {
    const size_t at = text.find(needle);
    if (at == std::string::npos) return std::string();
    size_t start = text.rfind('\n', at);
    start = (start == std::string::npos) ? 0 : start + 1;
    const size_t end = text.find('\n', at);
    return text.substr(start, end == std::string::npos ? end : end - start);
}

inline mh::emu::GuidValue ToGv(const GUID& g) {
    mh::emu::GuidValue v{};
    std::memcpy(&v, &g, sizeof v);
    return v;
}

inline GUID MakeGuid(uint32_t d1, uint16_t d2, uint16_t d3, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3,
                     uint8_t b4, uint8_t b5, uint8_t b6, uint8_t b7) {
    GUID g{};
    g.Data1 = d1;
    g.Data2 = d2;
    g.Data3 = d3;
    g.Data4[0] = b0;
    g.Data4[1] = b1;
    g.Data4[2] = b2;
    g.Data4[3] = b3;
    g.Data4[4] = b4;
    g.Data4[5] = b5;
    g.Data4[6] = b6;
    g.Data4[7] = b7;
    return g;
}

// ---------------------------------------------------------------------------
// Fakes COM con vtable plana (sin GPU)
// ---------------------------------------------------------------------------
constexpr uint32_t kCapGraphics = 1u;
constexpr uint32_t kCapL4 = 2u;
constexpr uint32_t kCapL6 = 4u;
constexpr uint32_t kCapL7 = 8u;

void FakeUnusedSlot() {}
ULONG STDMETHODCALLTYPE FakeAddRef(IUnknown*) { return 2; }

static int g_clQiCalls = 0;
static int g_clReleaseCalls = 0;

ULONG STDMETHODCALLTYPE FakeRelease(IUnknown*) {
    ++g_clReleaseCalls;
    return 1;
}

struct FakeClObj {
    void** vtbl = nullptr;
    uint32_t caps = 0;
    FakeClObj* alt = nullptr;
    void** swapTo = nullptr;
};

struct Vt81 {
    void* s[81];
};

HRESULT STDMETHODCALLTYPE FakeClQi(IUnknown* self, REFIID riid, void** ppv) {
    ++g_clQiCalls;
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    auto* o = reinterpret_cast<FakeClObj*>(self);
    bool ok = false;
    if (GuidEq(riid, __uuidof(IUnknown)) || GuidEq(riid, __uuidof(ID3D12Object)) ||
        GuidEq(riid, __uuidof(ID3D12DeviceChild)) || GuidEq(riid, __uuidof(ID3D12CommandList))) {
        // IIDs excluidos del post-hook CL (se devuelven para verificar el filtro).
        ok = true;
    } else if (GuidEq(riid, __uuidof(ID3D12GraphicsCommandList))) {
        ok = (o->caps & (kCapGraphics | kCapL4 | kCapL6 | kCapL7)) != 0;
    } else if (GuidEq(riid, __uuidof(ID3D12GraphicsCommandList4))) {
        ok = (o->caps & (kCapL4 | kCapL6 | kCapL7)) != 0;
    } else if (GuidEq(riid, __uuidof(ID3D12GraphicsCommandList6))) {
        ok = (o->caps & (kCapL6 | kCapL7)) != 0;
    } else if (GuidEq(riid, __uuidof(ID3D12GraphicsCommandList7))) {
        ok = (o->caps & kCapL7) != 0;
    }
    if (!ok) return E_NOINTERFACE;
    *ppv = o->alt ? static_cast<void*>(o->alt) : static_cast<void*>(o);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeClReset(void* self, void*, void*) {
    auto* o = reinterpret_cast<FakeClObj*>(self);
    if (o && o->swapTo) {
        o->vtbl = o->swapTo;
        o->swapTo = nullptr;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE FakeClClose(void* self) {
    auto* o = reinterpret_cast<FakeClObj*>(self);
    if (o && o->swapTo) {
        o->vtbl = o->swapTo;
        o->swapTo = nullptr;
    }
    return S_OK;
}

static int g_barrierCalls = 0;
void STDMETHODCALLTYPE FakeClBarrier(void*, UINT, const D3D12_BARRIER_GROUP*) { ++g_barrierCalls; }
D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE FakeClGetType(void*) { return D3D12_COMMAND_LIST_TYPE_DIRECT; }

// Las vtables falsas se filtran deliberadamente: SlotTab indexa por direccion
// de vtable y una direccion reutilizada por el allocator daria falsos positivos.
Vt81* MakeClVtable() {
    auto* vt = new Vt81();
    for (void*& p : vt->s) p = (void*)&FakeUnusedSlot;
    vt->s[0] = (void*)&FakeClQi;
    vt->s[1] = (void*)&FakeAddRef;
    vt->s[2] = (void*)&FakeRelease;
    vt->s[8] = (void*)&FakeClGetType;
    vt->s[9] = (void*)&FakeClClose;
    vt->s[10] = (void*)&FakeClReset;
    vt->s[80] = (void*)&FakeClBarrier;
    return vt;
}

// ---------------------------------------------------------------------------
// Fakes device
// ---------------------------------------------------------------------------
struct FakeDevObj {
    void** vtbl = nullptr;
    FakeDevObj* other = nullptr;
    FakeDevObj* dev1Alt = nullptr;
};

struct Vt96 {
    void* s[96];
};

HRESULT STDMETHODCALLTYPE FakeDevQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    auto* d = reinterpret_cast<FakeDevObj*>(self);
    if (GuidEq(riid, __uuidof(ID3D12Device))) {
        *ppv = self;
        return S_OK;
    }
    if (GuidEq(riid, __uuidof(ID3D12Device1))) {
        if (d && d->dev1Alt) {
            *ppv = d->dev1Alt;
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    if (GuidEq(riid, __uuidof(ID3D12Resource)) || GuidEq(riid, __uuidof(ID3D12CommandList))) {
        if (d && d->other) {
            *ppv = d->other;
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE FakeDevCheckFeatureSupport(ID3D12Device*, D3D12_FEATURE, void*, UINT) {
    return E_FAIL;
}

Vt96* MakeDevVtable() {
    auto* vt = new Vt96();
    for (void*& p : vt->s) p = (void*)&FakeUnusedSlot;
    vt->s[0] = (void*)&FakeDevQi;
    vt->s[1] = (void*)&FakeAddRef;
    vt->s[2] = (void*)&FakeRelease;
    vt->s[13] = (void*)&FakeDevCheckFeatureSupport;
    return vt;
}

// ---------------------------------------------------------------------------
// Fakes queue
// ---------------------------------------------------------------------------
struct FakeQueue {
    void** vtbl = nullptr;
};

struct Vt16 {
    void* s[16];
};

HRESULT STDMETHODCALLTYPE FakeQueueQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    if (GuidEq(riid, __uuidof(ID3D12CommandQueue))) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

static int g_queueOrigCalls = 0;
static bool g_sawListHookedInQueueOrig = false;

void STDMETHODCALLTYPE FakeQueueExecute(ID3D12CommandQueue*, UINT n, ID3D12CommandList* const* lists) {
    ++g_queueOrigCalls;
    if (n > 0 && lists && lists[0]) g_sawListHookedInQueueOrig = mh::proxy_test::ClCoreHooksInstalled(lists[0]);
}

Vt16* MakeQueueVtable() {
    auto* vt = new Vt16();
    for (void*& p : vt->s) p = (void*)&FakeUnusedSlot;
    vt->s[0] = (void*)&FakeQueueQi;
    vt->s[1] = (void*)&FakeAddRef;
    vt->s[2] = (void*)&FakeRelease;
    vt->s[10] = (void*)&FakeQueueExecute;
    return vt;
}

// ---------------------------------------------------------------------------
// Fakes Agility SDK DeviceFactory / SDKConfiguration1
// ---------------------------------------------------------------------------
struct FakeFacObj {
    void** vtbl = nullptr;
    FakeDevObj* dev = nullptr;
};

HRESULT STDMETHODCALLTYPE FakeFacQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    if (GuidEq(riid, __uuidof(ID3D12DeviceFactory))) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE FakeFacCreateDevice(ID3D12DeviceFactory* self, IUnknown*, D3D_FEATURE_LEVEL, REFIID,
                                              void** ppvDevice) {
    if (!ppvDevice) return E_FAIL;
    auto* f = reinterpret_cast<FakeFacObj*>(self);
    *ppvDevice = f ? static_cast<void*>(f->dev) : nullptr;
    return (f && f->dev) ? S_OK : E_FAIL;
}

Vt16* MakeFactoryVtable() {
    auto* vt = new Vt16();
    for (void*& p : vt->s) p = (void*)&FakeUnusedSlot;
    vt->s[0] = (void*)&FakeFacQi;
    vt->s[1] = (void*)&FakeAddRef;
    vt->s[2] = (void*)&FakeRelease;
    vt->s[9] = (void*)&FakeFacCreateDevice;
    return vt;
}

struct FakeSdkObj {
    void** vtbl = nullptr;
    FakeFacObj* factory = nullptr;
};

HRESULT STDMETHODCALLTYPE FakeSdkQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    if (GuidEq(riid, __uuidof(ID3D12SDKConfiguration1))) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE FakeSdkCreateFactory(ID3D12SDKConfiguration1* self, UINT, LPCSTR, REFIID, void** ppvFactory) {
    if (!ppvFactory) return E_FAIL;
    auto* s = reinterpret_cast<FakeSdkObj*>(self);
    *ppvFactory = (s && s->factory) ? static_cast<void*>(s->factory) : nullptr;
    return (s && s->factory) ? S_OK : E_FAIL;
}

Vt16* MakeSdkVtable() {
    auto* vt = new Vt16();
    for (void*& p : vt->s) p = (void*)&FakeUnusedSlot;
    vt->s[0] = (void*)&FakeSdkQi;
    vt->s[1] = (void*)&FakeAddRef;
    vt->s[2] = (void*)&FakeRelease;
    vt->s[4] = (void*)&FakeSdkCreateFactory;
    return vt;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void TestGuidFilters() {
    using namespace mh::proxy_test;
    Check(mh::emu::RiidIsDeviceQi(ToGv(__uuidof(ID3D12Device))), "filtro: Device0 aceptado");
    const GUID devs[] = {
        __uuidof(ID3D12Device),   __uuidof(ID3D12Device1),  __uuidof(ID3D12Device2),  __uuidof(ID3D12Device3),
        __uuidof(ID3D12Device4),  __uuidof(ID3D12Device5),  __uuidof(ID3D12Device6),  __uuidof(ID3D12Device7),
        __uuidof(ID3D12Device8),  __uuidof(ID3D12Device9),  __uuidof(ID3D12Device10), __uuidof(ID3D12Device11),
        __uuidof(ID3D12Device12), __uuidof(ID3D12Device13), __uuidof(ID3D12Device14),
    };
    for (const GUID& g : devs) {
        Check(mh::emu::RiidIsDeviceQi(ToGv(g)), "filtro: DeviceN aceptado en emu_logic");
        Check(RiidIsDeviceQi(g), "filtro: DeviceN aceptado en proxy");
    }
    const GUID d15 = MakeGuid(0x76cff76fu, 0x1e9bu, 0x4450u, 0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b);
    const GUID d16 = MakeGuid(0xb34a50ddu, 0xe102u, 0x428fu, 0x82, 0xa0, 0x82, 0x29, 0x4a, 0x27, 0xbb, 0xe6);
    const GUID d17 = MakeGuid(0x42f64b44u, 0x6264u, 0x4a04u, 0xb6, 0x44, 0x34, 0xff, 0x8d, 0x28, 0x0c, 0x1a);
    Check(RiidIsDeviceQi(d15), "filtro: Device15 aceptado");
    Check(RiidIsDeviceQi(d16), "filtro: Device16 aceptado");
    Check(RiidIsDeviceQi(d17), "filtro: Device17 aceptado");
    const GUID nonDevs[] = {
        __uuidof(IUnknown),     __uuidof(ID3D12Object),       __uuidof(ID3D12DeviceChild),
        __uuidof(ID3D12Resource), __uuidof(ID3D12CommandList), __uuidof(ID3D12GraphicsCommandList),
        __uuidof(ID3D12GraphicsCommandList7),
    };
    for (const GUID& g : nonDevs) {
        Check(!mh::emu::RiidIsDeviceQi(ToGv(g)), "filtro: no-device rechazado en emu_logic");
        Check(!RiidIsDeviceQi(g), "filtro: no-device rechazado en proxy");
    }

    Check(!mh::emu::RiidIsHookableClQi(ToGv(__uuidof(IUnknown))), "filtro CL: IUnknown excluido");
    Check(!mh::emu::RiidIsHookableClQi(ToGv(__uuidof(ID3D12Object))), "filtro CL: Object excluido");
    Check(!mh::emu::RiidIsHookableClQi(ToGv(__uuidof(ID3D12DeviceChild))), "filtro CL: DeviceChild excluido");
    Check(!mh::emu::RiidIsHookableClQi(ToGv(__uuidof(ID3D12CommandList))), "filtro CL: CommandList excluido");
    Check(mh::emu::RiidIsHookableClQi(ToGv(__uuidof(ID3D12GraphicsCommandList))), "filtro CL: GraphicsList aceptado");
    Check(mh::emu::RiidIsHookableClQi(ToGv(__uuidof(ID3D12GraphicsCommandList7))), "filtro CL: List7 aceptado");
    Check(RiidIsHookableClQi(__uuidof(ID3D12GraphicsCommandList4)), "filtro CL proxy: List4 aceptado");
    Check(!RiidIsHookableClQi(__uuidof(ID3D12CommandList)), "filtro CL proxy: CommandList excluido");
}

void TestList7BarrierNotPatchedWhenQiFails() {
    using namespace mh::proxy_test;
    auto vt6 = MakeClVtable();
    vt6->s[80] = (void*)&FakeUnusedSlot;  // ausencia de List7
    FakeClObj obj6{};
    obj6.vtbl = vt6->s;
    obj6.caps = kCapGraphics | kCapL4 | kCapL6;

    HookCommandList(&obj6);
    Check(vt6->s[79] != (void*)&FakeUnusedSlot, "List6: DispatchMesh parcheado");
    Check(vt6->s[68] != (void*)&FakeUnusedSlot, "List4: BeginRenderPass parcheado");
    Check(vt6->s[69] != (void*)&FakeUnusedSlot, "List4: EndRenderPass parcheado");
    Check(vt6->s[80] == (void*)&FakeUnusedSlot, "List7 ausente: Barrier intacto");
    Check(ClCoreHooksInstalled(&obj6), "List6: core hooks detectados");

    auto vt7 = MakeClVtable();
    FakeClObj obj7{};
    obj7.vtbl = vt7->s;
    obj7.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    HookCommandList(&obj7);
    Check(vt7->s[80] != (void*)&FakeUnusedSlot && vt7->s[80] != (void*)&FakeClBarrier,
          "List7: Barrier parcheado");
    using FnBarrier = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_BARRIER_GROUP*);
    auto barrierFn = (FnBarrier)vt7->s[80];
    const int before = g_barrierCalls;
    barrierFn(&obj7, 0, nullptr);
    Check(g_barrierCalls == before + 1, "List7: Barrier hook invoca el original");
}

void TestClQiFilteringAndReentrancy() {
    using namespace mh::proxy_test;
    auto vtMain = MakeClVtable();
    auto vtAlt = MakeClVtable();
    FakeClObj alt{};
    alt.vtbl = vtAlt->s;
    alt.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    FakeClObj mainObj{};
    mainObj.vtbl = vtMain->s;
    mainObj.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;

    HookCommandList(&mainObj);
    Check(vtMain->s[0] != (void*)&FakeClQi, "CL QI slot 0 parcheado");
    Check(vtMain->s[2] != (void*)&FakeRelease, "CL Release slot 2 parcheado");

    using FnQi = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFIID, void**);
    auto qiFn = (FnQi)vtMain->s[0];
    mainObj.alt = &alt;
    const GUID excluded[] = {
        __uuidof(IUnknown), __uuidof(ID3D12Object), __uuidof(ID3D12DeviceChild), __uuidof(ID3D12CommandList),
    };
    for (const GUID& iid : excluded) {
        void* out = nullptr;
        const HRESULT hr = qiFn(reinterpret_cast<IUnknown*>(&mainObj), iid, &out);
        Check(hr == S_OK && out == static_cast<void*>(&alt), "CL QI excluido: devuelve el out");
        Check(vtAlt->s[0] == (void*)&FakeClQi && vtAlt->s[79] == (void*)&FakeUnusedSlot,
              "CL QI excluido: no parchea vtable devuelta");
    }

    // IID hookable: parchea la vtable devuelta on-the-fly sin Release del out.
    const int relBefore = g_clReleaseCalls;
    void* out7 = nullptr;
    const HRESULT hr7 = qiFn(reinterpret_cast<IUnknown*>(&mainObj), __uuidof(ID3D12GraphicsCommandList7), &out7);
    Check(hr7 == S_OK && out7 == static_cast<void*>(&alt), "CL QI List7: devuelve alt");
    Check(vtAlt->s[0] != (void*)&FakeClQi, "CL QI List7: vtable alt hookeada");
    Check(vtAlt->s[79] != (void*)&FakeUnusedSlot && vtAlt->s[80] != (void*)&FakeClBarrier,
          "CL QI List7: DispatchMesh/Barrier en alt");
    Check(g_clReleaseCalls - relBefore == 4,
          "CL QI: solo libera temporales de HookCommandList (sin Release del out)");

    // Reentrancia: re-hook sobre una vtable ya enlazada no recursiona infinito.
    mainObj.alt = nullptr;
    const int qiBefore = g_clQiCalls;
    HookCommandList(&mainObj);
    Check(g_clQiCalls - qiBefore == 7,
          "CL QI reentrancia: 7 QIs internas con guarda (List + List8/9/10 sizing)");
    Check(vtMain->s[0] != (void*)&FakeClQi, "CL QI reentrancia: sigue hookeada");
}

void TestResetCloseAndEnsureRehook() {
    using namespace mh::proxy_test;
    // Reset: la vtable cambia CLOSED -> OPEN; HookCommandList se re-arma.
    auto vtOld = MakeClVtable();
    auto vtNew = MakeClVtable();
    FakeClObj obj{};
    obj.vtbl = vtOld->s;
    obj.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    obj.swapTo = vtNew->s;
    HookCommandList(&obj);
    Check(vtOld->s[10] != (void*)&FakeClReset, "Reset: slot 10 parcheado");
    using FnReset = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
    auto resetFn = (FnReset)vtOld->s[10];
    Check(resetFn(&obj, nullptr, nullptr) == S_OK, "Reset: fake original S_OK");
    Check(obj.vtbl == vtNew->s, "Reset: vtable cambiada por el runtime");
    Check(vtNew->s[0] != (void*)&FakeClQi && vtNew->s[2] != (void*)&FakeRelease,
          "Reset: nueva vtable re-hookeada (QI/Release)");
    Check(vtNew->s[79] != (void*)&FakeUnusedSlot && vtNew->s[80] != (void*)&FakeClBarrier,
          "Reset: nueva vtable re-hookeada (List6/List7)");
    Check(ClCoreHooksInstalled(&obj), "Reset: core hooks instalados en nueva vtable");

    // Close: tambien re-hookea tras transicion OPEN -> CLOSED.
    auto vtOld2 = MakeClVtable();
    auto vtNew2 = MakeClVtable();
    FakeClObj obj2{};
    obj2.vtbl = vtOld2->s;
    obj2.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    obj2.swapTo = vtNew2->s;
    HookCommandList(&obj2);
    using FnClose = HRESULT(STDMETHODCALLTYPE*)(void*);
    auto closeFn = (FnClose)vtOld2->s[9];
    Check(closeFn(&obj2) == S_OK, "Close: fake original S_OK");
    Check(obj2.vtbl == vtNew2->s, "Close: vtable cambiada por el runtime");
    Check(vtNew2->s[0] != (void*)&FakeClQi && vtNew2->s[79] != (void*)&FakeUnusedSlot,
          "Close: nueva vtable re-hookeada");

    // Red de seguridad: EnsureCommandListHooked repara una vtable sin hooks.
    auto vtFresh = MakeClVtable();
    FakeClObj obj3{};
    obj3.vtbl = vtFresh->s;
    obj3.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    Check(vtFresh->s[0] == (void*)&FakeClQi, "Ensure: vtable inicial sin hooks");
    EnsureCommandListHooked(&obj3);
    Check(vtFresh->s[0] != (void*)&FakeClQi && ClCoreHooksInstalled(&obj3),
          "Ensure: vtable nueva re-hookeada");
}

void TestExecuteCommandListsEnsure() {
    using namespace mh::proxy_test;
    auto vtQueue = MakeQueueVtable();
    FakeQueue queue{};
    queue.vtbl = vtQueue->s;
    HookQueue(&queue);
    Check(vtQueue->s[10] != (void*)&FakeQueueExecute, "ExecuteCommandLists: slot 10 parcheado");

    auto vtCl = MakeClVtable();
    FakeClObj cl{};
    cl.vtbl = vtCl->s;
    cl.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
    Check(vtCl->s[0] == (void*)&FakeClQi, "ExecuteCommandLists: CL inicial sin hooks");

    ID3D12CommandList* listPtr = reinterpret_cast<ID3D12CommandList*>(&cl);
    ID3D12CommandList* const* lists = &listPtr;
    using FnExec = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
    auto execFn = (FnExec)vtQueue->s[10];
    g_queueOrigCalls = 0;
    g_sawListHookedInQueueOrig = false;
    execFn(reinterpret_cast<ID3D12CommandQueue*>(&queue), 1, lists);
    Check(g_queueOrigCalls == 1, "ExecuteCommandLists: original reenviado");
    Check(g_sawListHookedInQueueOrig, "ExecuteCommandLists: CL re-hookeada antes del original");
    Check(vtCl->s[0] != (void*)&FakeClQi, "ExecuteCommandLists: vtable CL parcheada");
}

void TestDeviceQiFilter() {
    using namespace mh::proxy_test;
    auto vtMain = MakeDevVtable();
    auto vtOther = MakeDevVtable();
    auto vtAlt = MakeDevVtable();
    // other sin hooks iniciales: cualquier parche debe ser detectable.
    vtOther->s[0] = (void*)&FakeUnusedSlot;
    vtOther->s[12] = (void*)&FakeUnusedSlot;

    FakeDevObj other{};
    other.vtbl = vtOther->s;
    FakeDevObj alt{};
    alt.vtbl = vtAlt->s;
    FakeDevObj mainObj{};
    mainObj.vtbl = vtMain->s;
    mainObj.other = &other;
    mainObj.dev1Alt = &alt;

    HookDevQueryInterfaceSlot(&mainObj);
    Check(vtMain->s[0] != (void*)&FakeDevQi, "Device QI: slot 0 parcheado");
    Check(vtMain->s[12] == (void*)&FakeUnusedSlot, "Device QI: solo se toca slot 0");

    using FnQi = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFIID, void**);
    auto qiFn = (FnQi)vtMain->s[0];
    void* out = nullptr;
    HRESULT hr = qiFn(reinterpret_cast<IUnknown*>(&mainObj), __uuidof(ID3D12Resource), &out);
    Check(hr == S_OK && out == static_cast<void*>(&other), "Device QI: no-device devuelve out");
    Check(vtOther->s[0] == (void*)&FakeUnusedSlot && vtOther->s[12] == (void*)&FakeUnusedSlot,
          "Device QI: vtable no-device intacta");

    // Device1 aceptado: HookDevice completo sobre el output (sin Release del out).
    wchar_t oldEnv[64];
    const DWORD oldLen =
        GetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", oldEnv, static_cast<DWORD>(sizeof(oldEnv) / sizeof(oldEnv[0])));
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    out = nullptr;
    hr = qiFn(reinterpret_cast<IUnknown*>(&mainObj), __uuidof(ID3D12Device1), &out);
    Check(hr == S_OK && out == static_cast<void*>(&alt), "Device QI: Device1 devuelve alt");
    Check(vtAlt->s[0] != (void*)&FakeDevQi && vtAlt->s[12] != (void*)&FakeUnusedSlot,
          "Device QI: HookDevice completo en dispositivo devuelto");
    Check(vtAlt->s[13] != (void*)&FakeDevCheckFeatureSupport, "Device QI: CheckFeatureSupport hookeado");
    if (oldLen > 0 && oldLen < sizeof(oldEnv) / sizeof(oldEnv[0])) {
        oldEnv[oldLen] = L'\0';
        SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", oldEnv);
    } else {
        SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
    }

    // Reentrancia: HookDevice sobre un objeto cuyo slot 0 ya es el hook no recursiona.
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    HookDevice(&mainObj);
    Check(vtMain->s[0] != (void*)&FakeDevQi && vtMain->s[12] != (void*)&FakeUnusedSlot,
          "Device QI reentrancia: HookDevice estable");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
}

void TestFactoryAndSdkCoverage() {
    using namespace mh::proxy_test;
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    auto vtDev = MakeDevVtable();
    FakeDevObj dev{};
    dev.vtbl = vtDev->s;
    auto vtFac = MakeFactoryVtable();
    FakeFacObj fac{};
    fac.vtbl = vtFac->s;
    fac.dev = &dev;
    auto vtSdk = MakeSdkVtable();
    FakeSdkObj sdk{};
    sdk.vtbl = vtSdk->s;
    sdk.factory = &fac;

    // SDKConfiguration1::CreateDeviceFactory (slot 4) -> HookFactory.
    HookSdkConfig(&sdk);
    Check(vtSdk->s[4] != (void*)&FakeSdkCreateFactory, "SDKConfiguration1: slot 4 parcheado");
    using FnSdkCreate = HRESULT(STDMETHODCALLTYPE*)(ID3D12SDKConfiguration1*, UINT, LPCSTR, REFIID, void**);
    auto sdkFn = (FnSdkCreate)vtSdk->s[4];
    void* facOut = nullptr;
    Check(sdkFn(reinterpret_cast<ID3D12SDKConfiguration1*>(&sdk), 0, nullptr, __uuidof(ID3D12DeviceFactory),
                &facOut) == S_OK,
          "SDKConfiguration1: CreateDeviceFactory S_OK");
    Check(facOut == static_cast<void*>(&fac), "SDKConfiguration1: devuelve factory");
    Check(vtFac->s[9] != (void*)&FakeFacCreateDevice, "SDKConfiguration1: HookFactory aplicado al output");

    // ID3D12DeviceFactory::CreateDevice (slot 9) -> HookDevice completo.
    using FnFacCreate = HRESULT(STDMETHODCALLTYPE*)(ID3D12DeviceFactory*, IUnknown*, D3D_FEATURE_LEVEL, REFIID,
                                                   void**);
    auto facFn = (FnFacCreate)vtFac->s[9];
    void* devOut = nullptr;
    Check(facFn(reinterpret_cast<ID3D12DeviceFactory*>(&fac), nullptr, D3D_FEATURE_LEVEL_12_1,
                __uuidof(ID3D12Device), &devOut) == S_OK,
          "DeviceFactory: CreateDevice S_OK");
    Check(devOut == static_cast<void*>(&dev), "DeviceFactory: devuelve device");
    Check(vtDev->s[0] != (void*)&FakeDevQi && vtDev->s[12] != (void*)&FakeUnusedSlot,
          "DeviceFactory: HookDevice completo aplicado al device");
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
}

void TestEnhancedBarrierTopoInvalidation() {
    using namespace mh::proxy_test;
    using namespace mh::emu;
    const uintptr_t resPtr = static_cast<uintptr_t>(0x6B6B2000ull);
    const uint64_t va = 0x7B0000200000ull;
    const uint64_t sz = 0x2000ull;
    RegisterTrackedBuffer(resPtr, va, sz, false);

    auto mkKey = [](uint64_t pso, uint64_t deps) {
        TopologyCacheKey k{};
        k.psoKey = pso;
        k.nx = 9;
        k.ny = 9;
        k.nz = 1;
        k.depsHash = deps;
        return k;
    };
    TopoCacheStore<uint32_t> store(8192);
    const TopologyCacheKey kA = mkKey(101, 11);
    const TopologyCacheKey kB = mkKey(102, 22);
    const InvSnapshot inv = CurrentInvSnapshot();
    store.Insert(kA, 1u, {va}, false, 1024, inv);
    store.Insert(kB, 2u, {0x7C0000900000ull}, false, 1024, inv);
    Check(store.Get(kA) != nullptr && store.Get(kB) != nullptr, "barrier topo: entradas iniciales");

    // TEXTURE barrier: no toca generaciones ni invalida (aunque sea write).
    D3D12_TEXTURE_BARRIER tb{};
    tb.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
    tb.pResource = reinterpret_cast<ID3D12Resource*>(resPtr);
    D3D12_BARRIER_GROUP gt{};
    gt.Type = D3D12_BARRIER_TYPE_TEXTURE;
    gt.NumBarriers = 1;
    gt.pTextureBarriers = &tb;
    const InvSnapshot beforeTex = CurrentInvSnapshot();
    const uint64_t pendingBeforeTex = topo_detail::LoadGlobalPendingSeq();
    ScanBarrierGroupsForTest(&gt, 1);
    const InvSnapshot afterTex = CurrentInvSnapshot();
    Check(afterTex.allGen == beforeTex.allGen && afterTex.tableBufGen == beforeTex.tableBufGen &&
              afterTex.descGen == beforeTex.descGen &&
              topo_detail::LoadGlobalPendingSeq() == pendingBeforeTex,
          "barrier topo: TEXTURE no invalida");
    store.SyncGlobalInvalidations();
    Check(store.Get(kA) != nullptr && store.Get(kB) != nullptr, "barrier topo: TEXTURE conserva entradas");

    // GLOBAL solo lectura: no invalida.
    D3D12_GLOBAL_BARRIER grRead{};
    grRead.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    D3D12_BARRIER_GROUP gRead{};
    gRead.Type = D3D12_BARRIER_TYPE_GLOBAL;
    gRead.NumBarriers = 1;
    gRead.pGlobalBarriers = &grRead;
    const InvSnapshot beforeRead = CurrentInvSnapshot();
    const uint64_t pendingBeforeRead = topo_detail::LoadGlobalPendingSeq();
    ScanBarrierGroupsForTest(&gRead, 1);
    const InvSnapshot afterRead = CurrentInvSnapshot();
    Check(afterRead.allGen == beforeRead.allGen && afterRead.tableBufGen == beforeRead.tableBufGen &&
              topo_detail::LoadGlobalPendingSeq() == pendingBeforeRead,
          "barrier topo: GLOBAL solo lectura no invalida");
    store.SyncGlobalInvalidations();
    Check(store.Get(kA) != nullptr && store.Get(kB) != nullptr, "barrier topo: GLOBAL lectura conserva entradas");

    // BUFFER sobre recurso rastreado: invalida solo ese recurso (kA), conserva kB.
    D3D12_BUFFER_BARRIER bb{};
    bb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    bb.pResource = reinterpret_cast<ID3D12Resource*>(resPtr);
    D3D12_BARRIER_GROUP gBuf{};
    gBuf.Type = D3D12_BARRIER_TYPE_BUFFER;
    gBuf.NumBarriers = 1;
    gBuf.pBufferBarriers = &bb;
    const uint64_t tableBeforeBuf = CurrentInvSnapshot().tableBufGen;
    ScanBarrierGroupsForTest(&gBuf, 1);
    Check(CurrentInvSnapshot().tableBufGen > tableBeforeBuf, "barrier topo: BUFFER bumps tableBufGen");
    store.SyncGlobalInvalidations();
    Check(store.Get(kA) == nullptr, "barrier topo: BUFFER invalida recurso rastreado");
    Check(store.Get(kB) != nullptr, "barrier topo: BUFFER conserva otro recurso");

    // GLOBAL con escritura/UAV en AccessAfter: invalida todo.
    TopoCacheStore<uint32_t> store2(8192);
    const InvSnapshot inv2 = CurrentInvSnapshot();
    store2.Insert(kA, 1u, {va}, false, 1024, inv2);
    store2.Insert(kB, 2u, {0x7C0000900000ull}, false, 1024, inv2);
    Check(store2.Get(kA) != nullptr && store2.Get(kB) != nullptr, "barrier topo: store2 inicial");
    D3D12_GLOBAL_BARRIER grWrite{};
    grWrite.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
    D3D12_BARRIER_GROUP gWrite{};
    gWrite.Type = D3D12_BARRIER_TYPE_GLOBAL;
    gWrite.NumBarriers = 1;
    gWrite.pGlobalBarriers = &grWrite;
    const uint64_t allBeforeWrite = CurrentInvSnapshot().allGen;
    ScanBarrierGroupsForTest(&gWrite, 1);
    Check(CurrentInvSnapshot().allGen > allBeforeWrite, "barrier topo: GLOBAL write bumps allGen");
    store2.SyncGlobalInvalidations();
    Check(store2.Get(kA) == nullptr && store2.Get(kB) == nullptr, "barrier topo: GLOBAL write invalida todo");
    UnregisterTrackedBuffer(resPtr);
}

void TestTraceClEnvToggle() {
    using namespace mh::proxy_test;
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path(ec) / ("mesh_hybrid_trace_cl_test_" + std::to_string(stamp));
    if (ec) {
        Check(false, "trace: temp_directory_path");
        return;
    }
    fs::remove_all(dir, ec);
    const bool initOk = mh::LogInit(dir.wstring(), false, true, std::wstring(), false);
    Check(initOk, "trace: LogInit con captura off");
    const fs::path capture = dir / "capture.jsonl";
    auto readAll = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    auto runResetSwap = []() {
        auto vtOld = MakeClVtable();
        auto vtNew = MakeClVtable();
        FakeClObj obj{};
        obj.vtbl = vtOld->s;
        obj.caps = kCapGraphics | kCapL4 | kCapL6 | kCapL7;
        obj.swapTo = vtNew->s;
        HookCommandList(&obj);
        using FnReset = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
        auto resetFn = (FnReset)vtOld->s[10];
        Check(resetFn(&obj, nullptr, nullptr) == S_OK, "trace: Reset sintetico S_OK");
    };

    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_CL", L"1");
    ResetTraceClStateForTest();
    runResetSwap();
    const std::string active = readAll(capture);
    Check(active.find("\"type\":\"cl_trace\"") != std::string::npos, "trace: emite tipo cl_trace");
    Check(active.find("\"event\":\"reset_vtable_change\"") != std::string::npos,
          "trace: emite evento reset_vtable_change");
    Check(active.find("\"cl\":\"0x") != std::string::npos &&
              active.find("\"vtable_before\":\"0x") != std::string::npos &&
              active.find("\"vtable_after\":\"0x") != std::string::npos,
          "trace: incluye punteros cl/vtable_before/vtable_after");
    Check(active.find("\"has_list6\":true") != std::string::npos &&
              active.find("\"has_list7\":true") != std::string::npos &&
              active.find("\"hooked\":true") != std::string::npos,
          "trace: incluye flags has_list6/has_list7/hooked");
    const std::string traceLine = FindLineContaining(active, "\"event\":\"reset_vtable_change\"");
    Check(!traceLine.empty(), "trace: linea cl_trace localizada");
    Check(CountNeedle(traceLine, "\"type\":") == 1 && traceLine.find("\"type\":\"cl_trace\"") != std::string::npos,
          "trace: exactamente una clave type (solo type cl_trace)");
    Check(traceLine.find("\"cl_type\":0") != std::string::npos, "trace: clave cl_type con tipo numerico");
    Check(traceLine.find("\"type\":0") == std::string::npos, "trace: sin clave duplicada type numerica");
    Check(active.find("\"type\":\"session_start\"") != std::string::npos,
          "trace: append sobre capture.jsonl existente con captura off");

    // Funcion pura de formateo (paridad Rust cl_trace_line).
    const std::string fmt = mh::proxy_test::FormatClTraceLineForTest(
        "reset_vtable_change", reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234)), 0x1000, 0x2000, 3, true,
        true, true);
    Check(!fmt.empty() && fmt.back() == '\n', "trace: FormatClTraceLine termina en newline");
    Check(CountNeedle(fmt, "\"type\":") == 1 && fmt.find("\"type\":\"cl_trace\"") != std::string::npos,
          "trace: FormatClTraceLine unica clave type cl_trace");
    Check(fmt.find("\"cl_type\":3") != std::string::npos && fmt.find("\"type\":3") == std::string::npos,
          "trace: FormatClTraceLine usa cl_type numerico");

    // Apagado: no debe escribir nuevas lineas.
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_CL", L"0");
    ResetTraceClStateForTest();
    const std::string beforeOff = readAll(capture);
    runResetSwap();
    const std::string afterOff = readAll(capture);
    Check(afterOff == beforeOff, "trace: apagado no escribe nada en capture.jsonl");
    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_CL", nullptr);
    ResetTraceClStateForTest();

    (void)mh::LogInit(L"", false, false, std::wstring(), false);
    fs::remove_all(dir, ec);
}

void TestTraceClConcurrency() {
    using namespace mh::proxy_test;
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path(ec) / ("mesh_hybrid_trace_conc_" + std::to_string(stamp));
    if (ec) {
        Check(false, "trace conc: temp_directory_path");
        return;
    }
    fs::remove_all(dir, ec);
    const bool initOk = mh::LogInit(dir.wstring(), false, true, std::wstring(), false);
    Check(initOk, "trace conc: LogInit");
    const fs::path capture = dir / "capture.jsonl";

    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_CL", L"1");
    ResetTraceClStateForTest();
    constexpr int kLinesPerThread = 120;
    auto worker = [](int tid) {
        for (int i = 0; i < kLinesPerThread; ++i) {
            EmitClTraceForTest(
                "reset_vtable_change",
                reinterpret_cast<void*>(static_cast<uintptr_t>(0x10000 + tid * 0x1000 + i)), 0x100, 0x200,
                static_cast<uint32_t>(tid), true, true, true);
        }
    };
    std::thread t0(worker, 0);
    std::thread t1(worker, 1);
    t0.join();
    t1.join();

    std::ifstream in(capture, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    bool allLinesValid = !text.empty() && text.back() == '\n';
    size_t totalLines = 0;
    size_t clLines = 0;
    size_t clType0 = 0;
    size_t clType1 = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            allLinesValid = false;
            break;
        }
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        ++totalLines;
        if (line.size() < 2 || line.front() != '{' || line.back() != '}') {
            allLinesValid = false;
            continue;
        }
        if (line.find("\"type\":\"cl_trace\"") != std::string::npos) {
            ++clLines;
            if (CountNeedle(line, "\"type\":") != 1 || line.find("\"cl_type\":0") != std::string::npos) ++clType0;
            if (line.find("\"cl_type\":1") != std::string::npos) ++clType1;
            if (CountNeedle(line, "\"type\":") != 1 || line.find("\"cl_type\":") == std::string::npos ||
                line.find("\"event\":\"reset_vtable_change\"") == std::string::npos) {
                allLinesValid = false;
            }
        } else if (line.find("\"type\":") == std::string::npos) {
            allLinesValid = false;
        }
    }
    Check(allLinesValid, "trace conc: todas las lineas completas/JSON valido sin interleaving");
    Check(clLines == static_cast<size_t>(2 * kLinesPerThread) && clType0 == kLinesPerThread &&
              clType1 == kLinesPerThread && totalLines >= static_cast<size_t>(1 + 2 * kLinesPerThread),
          "trace conc: 240 lineas cl_trace completas desde 2 hilos");

    SetEnvironmentVariableW(L"MESH_HYBRID_TRACE_CL", nullptr);
    ResetTraceClStateForTest();
    (void)mh::LogInit(L"", false, false, std::wstring(), false);
    fs::remove_all(dir, ec);
}

}  // namespace

int test_hotfix_v0103_hooks_main() {
    g_failures = 0;
    TestGuidFilters();
    TestList7BarrierNotPatchedWhenQiFails();
    TestClQiFilteringAndReentrancy();
    TestResetCloseAndEnsureRehook();
    TestExecuteCommandListsEnsure();
    TestDeviceQiFilter();
    TestFactoryAndSdkCoverage();
    TestEnhancedBarrierTopoInvalidation();
    TestTraceClEnvToggle();
    TestTraceClConcurrency();
    if (g_failures == 0) {
        std::printf("test_hotfix_v0103_hooks: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_hotfix_v0103_hooks: %d fallo(s)\n", g_failures);
    return 1;
}

int test_hotfix_v0103_gpu_hooks_main() {
    namespace pt = mh::proxy_test;
    g_failures = 0;
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("test_hotfix_v0103_gpu_hooks: SKIP (SystemDirectory no disponible)\n");
        return 0;
    }
    std::wstring path(sys);
    path += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(path.c_str());
    if (!mod) {
        std::printf("test_hotfix_v0103_gpu_hooks: SKIP (System32\\d3d12.dll no cargable)\n");
        return 0;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto createDevice = (FnCreateDevice)GetProcAddress(mod, "D3D12CreateDevice");
    if (!createDevice) {
        FreeLibrary(mod);
        std::printf("test_hotfix_v0103_gpu_hooks: SKIP (sin export D3D12CreateDevice)\n");
        return 0;
    }
    // Agility SDK local opcional (D3D12\D3D12Core.dll junto al exe): necesario
    // para Enhanced Barriers / ID3D12GraphicsCommandList7 en Windows 10 inbox.
    {
        wchar_t exePath[2048] = {};
        const DWORD elen = GetModuleFileNameW(nullptr, exePath, 2048);
        if (elen > 0 && elen < 2048) {
            std::wstring exeDir(exePath, elen);
            const size_t slash = exeDir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                exeDir.resize(slash);
                const std::wstring sdkDir = exeDir + L"\\D3D12";
                const std::wstring corePath = sdkDir + L"\\D3D12Core.dll";
                if (GetFileAttributesW(corePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    using FnGetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
                    auto getInterface = (FnGetInterface)GetProcAddress(mod, "D3D12GetInterface");
                    if (getInterface) {
                        ID3D12SDKConfiguration* cfg = nullptr;
                        if (SUCCEEDED(getInterface(CLSID_D3D12SDKConfiguration, __uuidof(ID3D12SDKConfiguration),
                                                   reinterpret_cast<void**>(&cfg))) &&
                            cfg) {
                            // La ruta del Agility SDK es relativa al directorio del exe/cwd.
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
    void* devRaw = nullptr;
    HRESULT hr = E_FAIL;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1,
                                        D3D_FEATURE_LEVEL_12_0};
    for (D3D_FEATURE_LEVEL fl : levels) {
        hr = createDevice(nullptr, fl, __uuidof(ID3D12Device), &devRaw);
        if (SUCCEEDED(hr) && devRaw) break;
    }
    if (FAILED(hr) || !devRaw) {
        FreeLibrary(mod);
        std::printf("test_hotfix_v0103_gpu_hooks: SKIP (sin dispositivo D3D12, hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    auto* dev = static_cast<ID3D12Device*>(devRaw);
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    pt::HookDevice(dev);

    ID3D12Device4* dev4 = nullptr;
    hr = dev->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4));
    Check(SUCCEEDED(hr) && dev4, "GPU: QI ID3D12Device4");

    ID3D12CommandAllocator* alloc = nullptr;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                     reinterpret_cast<void**>(&alloc));
    Check(SUCCEEDED(hr) && alloc, "GPU: CreateCommandAllocator");

    ID3D12GraphicsCommandList* cl = nullptr;
    if (dev4) {
        hr = dev4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE,
                                      __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cl));
        Check(SUCCEEDED(hr) && cl, "GPU: CreateCommandList1");
    }
    bool skippedList7 = false;
    if (cl) {
        Check(pt::ClCoreHooksInstalled(cl), "GPU: CL hookeada tras CreateCommandList1");
        ID3D12GraphicsCommandList6* l6 = nullptr;
        hr = cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&l6));
        Check(SUCCEEDED(hr) && l6, "GPU: QI ID3D12GraphicsCommandList6");
        ID3D12GraphicsCommandList7* l7 = nullptr;
        hr = cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&l7));
        const bool hasL7 = SUCCEEDED(hr) && l7 != nullptr;
        if (!hasL7) {
            // Windows 10 21H2 inbox carga C:\Windows\System32\D3D12Core.dll aunque
            // no exponga ID3D12GraphicsCommandList7: la presencia del modulo no
            // es senal fiable. SKIP limpio y continuar validando el resto.
            std::printf("GPU: SKIP: ID3D12GraphicsCommandList7 unavailable on inbox D3D12\n");
            skippedList7 = true;
        }
        if (alloc) {
            hr = cl->Reset(alloc, nullptr);
            Check(SUCCEEDED(hr), "GPU: Reset S_OK");
        }
        Check(pt::ClCoreHooksInstalled(cl), "GPU: slots core siguen instalados tras Reset");
        if (hasL7) Check(pt::ClBarrierSlotHooked(cl), "GPU: Barrier slot 80 hookeado tras Reset");
        hr = cl->Close();
        Check(hr == S_OK, "GPU: Close S_OK");
        Check(pt::ClCoreHooksInstalled(cl), "GPU: slots core siguen instalados tras Close");
        if (l7) l7->Release();
        if (l6) l6->Release();
        cl->Release();
    }
    if (alloc) alloc->Release();
    if (dev4) dev4->Release();
    dev->Release();
    FreeLibrary(mod);
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);

    if (g_failures == 0) {
        std::printf("test_hotfix_v0103_gpu_hooks: OK%s\n", skippedList7 ? " (List7 SKIP inbox)" : "");
        return 0;
    }
    std::fprintf(stderr, "test_hotfix_v0103_gpu_hooks: %d fallo(s)\n", g_failures);
    return 1;
}
