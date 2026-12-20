// Pruebas hotfix v0.10.4:
//  - SlotTab sin tope (paridad Rust slottab.rs): >300 vtables heap, canonicalOrig,
//    mapa dinamico solo para originales no canonicos, VirtualProtect solo en
//    paginas read-only (contador), desconocidas devuelven su propio slot,
//    UnregisterVtable / UnregisterClVtable.
//  - GPU real: swap chain + command queue + allocator + CreateCommandList1 +
//    Reset/Close/ExecuteCommandLists/wait + allocator Reset (Issue #1).
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace mh::proxy_test {
void HookSlotTest(void* obj, int slot, void* hook);
void* OrigForTest(void* obj);
int SlotTabDynamicCount();
bool SlotTabHookPublished();
uint64_t VirtualProtectCallCount();
void ResetVirtualProtectCallCount();
void UnregisterVtableTest(void* vt);
void UnregisterClVtableTest(void* vt);
void ResetSlotTabTest();
void HookCommandList(void* obj);
void HookDevice(void* obj);
void HookQueue(void* obj);
bool ClCoreHooksInstalled(void* obj);
}  // namespace mh::proxy_test

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL v0104_vtable: %s\n", what);
        ++g_failures;
    }
}

// Cuerpos distintos para evitar ICF (/OPT:ICF) en Release: los punteros deben
// ser direcciones unicas (orig A/B, hook, slot sin usar).
int FakeUnusedSlot() { return 1; }
int FakeOrigA() { return 2; }
int FakeOrigB() { return 3; }
int FakeHook() { return 4; }

struct DummyTable {
    void* s[4];
};
struct DummyObj {
    void** vtbl;
};

void FillTable(DummyTable& t, void* fn) {
    for (void*& p : t.s) p = fn;
}

void TestHundredsOfHeapVtablesWithoutLimit() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    ResetVirtualProtectCallCount();
    constexpr int kCount = 320;
    std::vector<std::unique_ptr<DummyTable>> tables;
    std::vector<DummyObj> objs;
    tables.reserve(kCount);
    objs.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        tables.push_back(std::make_unique<DummyTable>());
        FillTable(*tables.back(), reinterpret_cast<void*>(&FakeOrigA));
        objs.push_back(DummyObj{tables.back()->s});
    }
    const uint64_t vpBefore = VirtualProtectCallCount();
    for (int i = 0; i < kCount; ++i) {
        HookSlotTest(&objs[static_cast<size_t>(i)], 2, reinterpret_cast<void*>(&FakeHook));
        DummyTable& t = *tables[static_cast<size_t>(i)];
        Check(t.s[2] == reinterpret_cast<void*>(&FakeHook), "320 vtables: slot2 hookeado");
        Check(t.s[0] == reinterpret_cast<void*>(&FakeOrigA), "320 vtables: slot0 intacto");
        Check(OrigForTest(&objs[static_cast<size_t>(i)]) == reinterpret_cast<void*>(&FakeOrigA),
              "320 vtables: OrigFor devuelve el original");
    }
    Check(SlotTabHookPublished(), "SlotTab: hook/canonical publicados");
    Check(SlotTabDynamicCount() == kCount,
          "SlotTab: registra el original exacto de cada vtable parcheada (sin tope)");
    Check(VirtualProtectCallCount() == vpBefore, "SlotTab: heap RW no llama VirtualProtect");
}

void TestCopiedPatchedVtableResolvesCanonical() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    void* vt1[4];
    void* vt2[4];
    for (void*& p : vt1) p = reinterpret_cast<void*>(&FakeOrigA);
    for (void*& p : vt2) p = reinterpret_cast<void*>(&FakeOrigA);
    DummyObj obj1{vt1};
    DummyObj obj2{vt2};
    HookSlotTest(&obj1, 2, reinterpret_cast<void*>(&FakeHook));
    Check(vt1[2] == reinterpret_cast<void*>(&FakeHook), "copia: vt1 parcheada");
    std::memcpy(vt2, vt1, sizeof(vt1));
    const uint64_t vpBefore = VirtualProtectCallCount();
    HookSlotTest(&obj2, 2, reinterpret_cast<void*>(&FakeHook));
    Check(vt2[2] == reinterpret_cast<void*>(&FakeHook), "copia: vt2 conserva el hook");
    Check(VirtualProtectCallCount() == vpBefore, "copia plantilla: no llama VirtualProtect");
    Check(OrigForTest(&obj2) == reinterpret_cast<void*>(&FakeOrigA), "copia plantilla: canonicalOrig resuelto");
}

void TestHeapRwVtableNoVirtualProtect() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    ResetVirtualProtectCallCount();
    auto table = std::make_unique<DummyTable>();
    FillTable(*table, reinterpret_cast<void*>(&FakeOrigA));
    DummyObj obj{table->s};
    MEMORY_BASIC_INFORMATION before{};
    Check(VirtualQuery(table->s, &before, sizeof before) == sizeof before, "heap RW: VirtualQuery before");
    HookSlotTest(&obj, 2, reinterpret_cast<void*>(&FakeHook));
    Check(table->s[2] == reinterpret_cast<void*>(&FakeHook), "heap RW: slot parcheado");
    Check(VirtualProtectCallCount() == 0, "heap RW: contador VirtualProtect == 0");
    MEMORY_BASIC_INFORMATION after{};
    Check(VirtualQuery(table->s, &after, sizeof after) == sizeof after, "heap RW: VirtualQuery after");
    Check(before.Protect == after.Protect, "heap RW: proteccion de pagina sin cambios");
    Check(OrigForTest(&obj) == reinterpret_cast<void*>(&FakeOrigA), "heap RW: original correcto");
}

void TestReadOnlyVtableUsesVirtualProtect() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    void* base = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    Check(base != nullptr, "read-only: VirtualAlloc");
    if (!base) return;
    auto* vt = static_cast<void**>(base);
    for (int i = 0; i < 4; ++i) vt[i] = reinterpret_cast<void*>(&FakeOrigA);
    DWORD oldProt = 0;
    Check(VirtualProtect(base, 4096, PAGE_READONLY, &oldProt) != 0, "read-only: marcar PAGE_READONLY");
    DummyObj obj{vt};
    ResetVirtualProtectCallCount();
    HookSlotTest(&obj, 2, reinterpret_cast<void*>(&FakeHook));
    Check(VirtualProtectCallCount() == 1, "read-only: VirtualProtect llamado 1 vez (sin contar restore)");
    Check(vt[2] == reinterpret_cast<void*>(&FakeHook), "read-only: slot parcheado");
    Check(OrigForTest(&obj) == reinterpret_cast<void*>(&FakeOrigA), "read-only: original correcto");
    MEMORY_BASIC_INFORMATION mbi{};
    Check(VirtualQuery(base, &mbi, sizeof mbi) == sizeof mbi, "read-only: VirtualQuery tras hook");
    Check((mbi.Protect & 0xFFu) == PAGE_READONLY, "read-only: proteccion PAGE_READONLY restaurada");
    VirtualFree(base, 0, MEM_RELEASE);
}

void TestDynamicOriginalsAndUnregister() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    DummyTable ta, tb;
    FillTable(ta, reinterpret_cast<void*>(&FakeOrigA));
    FillTable(tb, reinterpret_cast<void*>(&FakeOrigB));
    DummyObj oa{ta.s};
    DummyObj ob{tb.s};
    HookSlotTest(&oa, 2, reinterpret_cast<void*>(&FakeHook));
    HookSlotTest(&ob, 2, reinterpret_cast<void*>(&FakeHook));
    Check(OrigForTest(&oa) == reinterpret_cast<void*>(&FakeOrigA), "dinamico: A resuelve canonical");
    Check(OrigForTest(&ob) == reinterpret_cast<void*>(&FakeOrigB), "dinamico: B resuelve override");
    Check(SlotTabDynamicCount() == 2, "dinamico: original exacto registrado por vtable (2)");
    UnregisterVtableTest(tb.s);
    Check(SlotTabDynamicCount() == 1, "unregister_vtable: solo elimina la entrada de tb");
    Check(OrigForTest(&ob) == reinterpret_cast<void*>(&FakeOrigA),
          "unregister_vtable: cae a canonicalOrig");
    Check(tb.s[2] == reinterpret_cast<void*>(&FakeHook), "unregister_vtable: slot sigue hookeado");
}

void TestReusedVtableUpdatesExactOriginal() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    DummyTable vt;
    FillTable(vt, reinterpret_cast<void*>(&FakeOrigA));
    DummyObj obj{vt.s};
    HookSlotTest(&obj, 2, reinterpret_cast<void*>(&FakeHook));
    Check(OrigForTest(&obj) == reinterpret_cast<void*>(&FakeOrigA), "reuso: original A inicial");
    Check(SlotTabDynamicCount() == 1, "reuso: entrada exacta registrada");

    // Misma direccion de vtable reutilizada (COPY -> DIRECT) con contenido nuevo.
    vt.s[2] = reinterpret_cast<void*>(&FakeOrigB);
    HookSlotTest(&obj, 2, reinterpret_cast<void*>(&FakeHook));
    Check(vt.s[2] == reinterpret_cast<void*>(&FakeHook), "reuso: slot re-parcheado");
    Check(OrigForTest(&obj) == reinterpret_cast<void*>(&FakeOrigB),
          "reuso: resuelve el original exacto nuevo B");
    Check(SlotTabDynamicCount() == 1, "reuso: actualiza entrada (no duplica)");

    // Tras unregister y reescritura fresca no debe resolver el original obsoleto.
    UnregisterVtableTest(vt.s);
    Check(SlotTabDynamicCount() == 0, "reuso: unregister limpia la entrada");
    vt.s[2] = reinterpret_cast<void*>(&FakeOrigA);
    HookSlotTest(&obj, 2, reinterpret_cast<void*>(&FakeHook));
    Check(OrigForTest(&obj) == reinterpret_cast<void*>(&FakeOrigA),
          "reuso: tras unregister+reescritura resuelve A");
    Check(SlotTabDynamicCount() == 1, "reuso: re-registra original exacto");
}

void TestUnknownVtableReturnsOwnSlot() {
    using namespace mh::proxy_test;
    ResetSlotTabTest();
    void* vta[4];
    void* vtc[4];
    for (void*& p : vta) p = reinterpret_cast<void*>(&FakeOrigA);
    for (void*& p : vtc) p = reinterpret_cast<void*>(&FakeOrigB);
    DummyObj oa{vta};
    DummyObj oc{vtc};
    HookSlotTest(&oa, 2, reinterpret_cast<void*>(&FakeHook));
    Check(OrigForTest(&oc) == reinterpret_cast<void*>(&FakeOrigB),
          "desconocida: devuelve el original de su propio slot");
}

// ---------------------------------------------------------------------------
// Fakes command list para UnregisterClVtable y ClCoreHooksInstalled
// ---------------------------------------------------------------------------
struct Vt81 {
    void* s[81];
};

struct FakeClObj {
    void** vtbl = nullptr;
    bool qiFails = false;
};

HRESULT STDMETHODCALLTYPE FakeClQi(IUnknown* self, REFIID riid, void** ppv) {
    if (!ppv) return E_FAIL;
    *ppv = nullptr;
    auto* o = reinterpret_cast<FakeClObj*>(self);
    if (o && o->qiFails) return E_NOINTERFACE;
    if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList)) ||
        IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList4)) ||
        IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList6)) ||
        IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList7))) {
        *ppv = self;
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE FakeClAddRef(IUnknown*) { return 2; }
int g_releaseACalls = 0;
int g_releaseBCalls = 0;
bool g_releaseBReturnsZero = false;

ULONG STDMETHODCALLTYPE FakeClReleaseA(IUnknown*) {
    ++g_releaseACalls;
    return 1;
}

ULONG STDMETHODCALLTYPE FakeClReleaseB(IUnknown*) {
    ++g_releaseBCalls;
    return g_releaseBReturnsZero ? 0u : 1u;
}

D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE FakeClGetType(void*) { return D3D12_COMMAND_LIST_TYPE_DIRECT; }

void MakeClTable(Vt81& vt, void* releaseFn) {
    for (void*& p : vt.s) p = reinterpret_cast<void*>(&FakeUnusedSlot);
    vt.s[0] = reinterpret_cast<void*>(&FakeClQi);
    vt.s[1] = reinterpret_cast<void*>(&FakeClAddRef);
    vt.s[2] = releaseFn;
    vt.s[8] = reinterpret_cast<void*>(&FakeClGetType);
}

void TestUnregisterClVtableOnReleaseZero() {
    using namespace mh::proxy_test;
    Vt81 vt1, vt2;
    MakeClTable(vt1, reinterpret_cast<void*>(&FakeClReleaseA));
    MakeClTable(vt2, reinterpret_cast<void*>(&FakeClReleaseB));
    FakeClObj obj1{vt1.s, false};
    FakeClObj obj2{vt2.s, false};
    HookCommandList(&obj1);
    HookCommandList(&obj2);
    Check(vt1.s[2] == vt2.s[2], "Release hook: ambos comparten Hk_ClRelease");
    Check(vt2.s[2] != reinterpret_cast<void*>(&FakeClReleaseB), "Release hook: slot2 parcheado");
    using FnRelease = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
    auto rel2 = reinterpret_cast<FnRelease>(vt2.s[2]);
    g_releaseBCalls = 0;
    g_releaseBReturnsZero = true;
    // vt2 tiene original no canonico (FakeClReleaseB -> 0): Hk_ClRelease lo
    // invoca, desregistra la vtable de los SlotTab de CL y devuelve 0.
    const ULONG r1 = rel2(reinterpret_cast<IUnknown*>(&obj2));
    g_releaseBReturnsZero = false;
    Check(r1 == 0, "Release==0: propaga 0 del original");
    Check(g_releaseBCalls == 1, "Release==0: override dinamico invocado una vez");
    // Tras UnregisterClVtable el override desaparece: cae al canonical (A, no 0).
    const ULONG r2 = rel2(reinterpret_cast<IUnknown*>(&obj2));
    Check(r2 != 0, "Release==0: tras unregister cae a canonicalOrig");
    Check(g_releaseBCalls == 1, "Release==0: override no se vuelve a invocar");
    // Uso directo del helper (misma via publica).
    UnregisterClVtableTest(vt2.s);
}

void TestClCoreHooksInstalledFailsForGraphicsListQiFailure() {
    using namespace mh::proxy_test;
    Vt81 vt;
    MakeClTable(vt, reinterpret_cast<void*>(&FakeClReleaseA));
    FakeClObj obj{vt.s, true};
    HookCommandList(&obj);
    Check(vt.s[0] != reinterpret_cast<void*>(&FakeClQi), "QI fail: slot0 hookeado");
    Check(vt.s[2] != reinterpret_cast<void*>(&FakeClReleaseA), "QI fail: slot2 hookeado");
    Check(!ClCoreHooksInstalled(&obj), "ClCoreHooksInstalled=false en DIRECT si falla QI(GraphicsCommandList)");
}

// ---------------------------------------------------------------------------
// GPU real: swap chain + allocator reset (Issue #1)
// ---------------------------------------------------------------------------
int TestGpuSwapchain() {
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 12 >= MAX_PATH) {
        std::printf("test_v0104_swapchain_gpu: SKIP (SystemDirectory)\n");
        return 0;
    }
    std::wstring path(sys);
    path += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(path.c_str());
    if (!mod) {
        std::printf("test_v0104_swapchain_gpu: SKIP (System32\\d3d12.dll no cargable)\n");
        return 0;
    }
    using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    auto createDevice = reinterpret_cast<FnCreateDevice>(reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateDevice")));
    if (!createDevice) {
        FreeLibrary(mod);
        std::printf("test_v0104_swapchain_gpu: SKIP (sin D3D12CreateDevice)\n");
        return 0;
    }
    // Agility SDK local opcional (D3D12\D3D12Core.dll junto al exe), igual que --gpu-hooks.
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
                    auto getInterface =
                        reinterpret_cast<FnGetInterface>(reinterpret_cast<void*>(GetProcAddress(mod, "D3D12GetInterface")));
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
        std::printf("test_v0104_swapchain_gpu: SKIP (sin dispositivo D3D12, hr=0x%08x)\n",
                    static_cast<unsigned>(hr));
        return 0;
    }
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12Device> dev;
    dev.Attach(static_cast<ID3D12Device*>(devRaw));
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", L"1");
    mh::proxy_test::HookDevice(dev.Get());

    ID3D12Device4* dev4 = nullptr;
    hr = dev->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4));
    Check(SUCCEEDED(hr) && dev4, "GPU swapchain: QI ID3D12Device4");

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const wchar_t* clsName = L"MeshHybridTestSwapchainClass";
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hinst;
    wc.lpszClassName = clsName;
    const ATOM atom = RegisterClassW(&wc);
    HWND hwnd = nullptr;
    if (atom) {
        hwnd = CreateWindowExW(0, clsName, L"mesh-hybrid-test", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr,
                               nullptr, hinst, nullptr);
    }
    Check(hwnd != nullptr, "GPU swapchain: ventana oculta creada");

    ID3D12CommandQueue* queue = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    Check(SUCCEEDED(hr) && queue, "GPU swapchain: CreateCommandQueue S_OK");
    if (queue) mh::proxy_test::HookQueue(queue);

    ComPtr<IDXGIFactory2> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        struct SwapchainAttempt {
            UINT buffers;
            DXGI_SWAP_EFFECT effect;
        };
        const SwapchainAttempt attempts[] = {{2, DXGI_SWAP_EFFECT_FLIP_DISCARD}, {1, DXGI_SWAP_EFFECT_DISCARD}};
        ComPtr<IDXGISwapChain1> selected;
        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = 64;
        scd.Height = 64;
        scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        scd.SampleDesc = {1, 0};
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        for (const SwapchainAttempt& a : attempts) {
            scd.BufferCount = a.buffers;
            scd.SwapEffect = a.effect;
            selected.ReleaseAndGetAddressOf();
            hr = factory->CreateSwapChainForHwnd(queue, hwnd, &scd, nullptr, nullptr,
                                                 selected.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr) && selected) break;
        }
        Check(selected != nullptr, "GPU swapchain: CreateSwapChainForHwnd S_OK (FLIP_DISCARD o DEFAULT)");
    } else {
        Check(false, "GPU swapchain: CreateDXGIFactory1");
    }

    ID3D12CommandAllocator* alloc = nullptr;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    Check(SUCCEEDED(hr) && alloc, "GPU swapchain: CreateCommandAllocator");
    ID3D12GraphicsCommandList* cl = nullptr;
    if (dev4) {
        hr = dev4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE,
                                      IID_PPV_ARGS(&cl));
        Check(SUCCEEDED(hr) && cl, "GPU swapchain: CreateCommandList1");
    }
    if (cl) {
        mh::proxy_test::HookCommandList(cl);
        Check(mh::proxy_test::ClCoreHooksInstalled(cl), "GPU swapchain: CL hookeada");
        hr = cl->Reset(alloc, nullptr);
        Check(SUCCEEDED(hr), "GPU swapchain: Reset S_OK");
        Check(mh::proxy_test::ClCoreHooksInstalled(cl), "GPU swapchain: hooks tras Reset");
        hr = cl->Close();
        Check(SUCCEEDED(hr), "GPU swapchain: Close S_OK");
        Check(mh::proxy_test::ClCoreHooksInstalled(cl), "GPU swapchain: hooks tras Close");
        ID3D12CommandList* lists[] = {cl};
        queue->ExecuteCommandLists(1, lists);
    }
    ID3D12Fence* fence = nullptr;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    Check(SUCCEEDED(hr) && fence, "GPU swapchain: CreateFence");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Check(ev != nullptr, "GPU swapchain: CreateEvent");
    if (queue && fence && ev) {
        hr = queue->Signal(fence, 1);
        Check(SUCCEEDED(hr), "GPU swapchain: Signal S_OK");
        hr = fence->SetEventOnCompletion(1, ev);
        Check(SUCCEEDED(hr), "GPU swapchain: SetEventOnCompletion S_OK");
        if (SUCCEEDED(hr)) {
            const DWORD w = WaitForSingleObject(ev, 30000);
            Check(w == WAIT_OBJECT_0, "GPU swapchain: fence esperada");
        }
    }
    if (alloc) {
        hr = alloc->Reset();
        Check(SUCCEEDED(hr), "GPU swapchain: CommandAllocator::Reset S_OK");
    }
    Check(SUCCEEDED(dev->GetDeviceRemovedReason()), "GPU swapchain: device no removido");
    if (ev) CloseHandle(ev);
    if (fence) fence->Release();
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    if (queue) queue->Release();
    if (dev4) dev4->Release();
    if (hwnd) DestroyWindow(hwnd);
    if (atom) UnregisterClassW(clsName, hinst);
    dev.Reset();
    FreeLibrary(mod);
    SetEnvironmentVariableW(L"MESH_HYBRID_NO_PSO_CACHE", nullptr);
    return g_failures == 0 ? 0 : 1;
}

}  // namespace

int test_v0104_vtable_main() {
    g_failures = 0;
    TestHundredsOfHeapVtablesWithoutLimit();
    TestCopiedPatchedVtableResolvesCanonical();
    TestHeapRwVtableNoVirtualProtect();
    TestReadOnlyVtableUsesVirtualProtect();
    TestDynamicOriginalsAndUnregister();
    TestReusedVtableUpdatesExactOriginal();
    TestUnknownVtableReturnsOwnSlot();
    TestUnregisterClVtableOnReleaseZero();
    TestClCoreHooksInstalledFailsForGraphicsListQiFailure();
    if (g_failures == 0) {
        std::printf("test_v0104_vtable: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0104_vtable: %d fallo(s)\n", g_failures);
    return 1;
}

int test_v0104_swapchain_gpu_main() {
    g_failures = 0;
    const int rc = TestGpuSwapchain();
    if (rc == 0 && g_failures == 0) {
        std::printf("test_v0104_swapchain_gpu: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_v0104_swapchain_gpu: %d fallo(s)\n", g_failures);
    return 1;
}
