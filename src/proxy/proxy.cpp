// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Proxy d3d12.dll de mesh-hybrid -- Hito 1 (captura passthrough).
//
// - Reenvia TODO al System32\d3d12.dll real (cargado dinamicamente; sin enlazar
//   d3d12.lib). Los exports no implementados aqui son thunks MASM (stubs.asm)
//   que saltan a traves de real_<name>; si el runtime no tiene el export,
//   real_<name> apunta a not_here (E_NOTIMPL).
// - Solo se interceptan 4 exports en C++: D3D12CreateDevice, D3D12GetInterface,
//   D3D12SerializeRootSignature y D3D12SerializeVersionedRootSignature.
// - Los objetos COM NO se envuelven: se parchean slots de vtable (SlotTab)
//   una sola vez por vtable, guardando el original por vtable. Toda llamada
//   devuelve el resultado exacto del original y no modifica descs/PSO/RS.
// - Los eventos de captura van a logs/capture.jsonl via mh::Emit (logger
//   asincrono; el render thread nunca hace I/O).
#define INITGUID
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include "crash.h"
#include "emu.h"
#include "log.h"
#include "registry_loader.h"
#include "stream.h"
#include "topo_cache.h"
#include "track.h"

// ---------------------------------------------------------------------------
// Punteros a los exports reales. Cualquier stub cuyo export no exista en el
// runtime llama a not_here (E_NOTIMPL en rax: no lo toma por exito ningun
// caller, sea cual sea la firma en x64).
// ---------------------------------------------------------------------------
static HRESULT WINAPI not_here() { return E_NOTIMPL; }

#include "real_exports.inc"

namespace {

using PFN_CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_GetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
using PFN_SerializeRS =
    HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
using PFN_SerializeVRS = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

HMODULE g_self = nullptr;
HMODULE g_real = nullptr;
std::mutex g_realMu;
std::atomic<int> g_realState{0};  // 0 = no cargado / fallo previo, 2 = listo
std::mutex g_initMu;
std::atomic<bool> g_initDone{false};
bool g_deferredRealLoad = false;  // fijado en DllMain (solo lectura despues)
std::atomic<bool> g_realEventEmitted{false};

PFN_CreateDevice g_createDevice = nullptr;
PFN_GetInterface g_getInterface = nullptr;
PFN_SerializeRS g_serializeRS = nullptr;
PFN_SerializeVRS g_serializeVRS = nullptr;
PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER g_createRsDeser = nullptr;

void pin_self();
void InitLogging(HMODULE self);
bool EnsureProxyInit();

bool IsExecutableAddress(const void* p) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof mbi) != sizeof mbi) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFFu;
    return prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
           prot == PAGE_EXECUTE_WRITECOPY;
}

void ResolveRealExports() {
    if (!g_real) return;
#define MH_REAL_EXPORT(n)                                                                                  \
    do {                                                                                                   \
        void* p_ = (void*)GetProcAddress(g_real, #n);                                                      \
        real_##n = p_ ? p_ : (void*)&not_here;                                                             \
    } while (0)
#define MH_REAL_EXPORT_ORDINAL(n, o)                                                                       \
    do {                                                                                                   \
        void* p_ = (void*)GetProcAddress(g_real, MAKEINTRESOURCEA(o));                                     \
        real_##n = p_ ? p_ : (void*)&not_here;                                                             \
    } while (0)
#include "real_exports_list.inc"
#undef MH_REAL_EXPORT
#undef MH_REAL_EXPORT_ORDINAL

    g_createDevice = (PFN_CreateDevice)GetProcAddress(g_real, "D3D12CreateDevice");
    g_getInterface = (PFN_GetInterface)GetProcAddress(g_real, "D3D12GetInterface");
    g_serializeRS = (PFN_SerializeRS)GetProcAddress(g_real, "D3D12SerializeRootSignature");
    g_serializeVRS = (PFN_SerializeVRS)GetProcAddress(g_real, "D3D12SerializeVersionedRootSignature");
    g_createRsDeser =
        (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)GetProcAddress(
            g_real, "D3D12CreateVersionedRootSignatureDeserializer");
    mh::emu::SetRootSigApi(g_serializeVRS, g_createRsDeser);

    // En Windows 10 19041 D3D12DeviceRemovedExtendedData es un export DATA (no
    // ejecutable). Si no es codigo, el thunk devuelve E_NOTIMPL en vez de saltar
    // a datos; si en el runtime es funcion, se reenvia normal.
    void* dred = (void*)real_D3D12DeviceRemovedExtendedData;
    if (dred == (void*)&not_here || !IsExecutableAddress(dred)) {
        void* p = (void*)GetProcAddress(g_real, "D3D12DeviceRemovedExtendedData");
        real_D3D12DeviceRemovedExtendedData = (p && IsExecutableAddress(p)) ? p : (void*)&not_here;
    }
}

// Carga del d3d12.dll real SIN std::wstring (seguro bajo loader lock). Si
// falla devuelve nullptr sin consumir ningun estado: EnsureRealLoaded reintenta
// en la siguiente llamada (M4).
HMODULE LoadRealModuleRaw() {
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 11 > MAX_PATH) return nullptr;
    if (FAILED(wcscat_s(sys, MAX_PATH, L"\\d3d12.dll"))) return nullptr;
    HMODULE h = LoadLibraryExW(sys, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) h = LoadLibraryW(sys);
    if (!h) return nullptr;
    if (h == g_self || h == GetModuleHandleW(L"d3d12.dll")) {
        // defensa contra recursion: el "real" tiene que ser otro modulo
        FreeLibrary(h);
        return nullptr;
    }
    return h;
}

bool EnsureRealLoaded(bool initLogging = true) {
    if (initLogging) {
        // Fuera del loader lock: inicializa logging y pin del modulo una vez.
        EnsureProxyInit();
    }
    bool loadedNow = false;
    if (g_realState.load(std::memory_order_acquire) != 2) {
        std::lock_guard<std::mutex> lk(g_realMu);
        if (g_realState.load(std::memory_order_relaxed) != 2) {
            HMODULE h = LoadRealModuleRaw();
            if (!h) return false;  // permite reintento posterior (no call_once)
            g_real = h;
            ResolveRealExports();  // resuelve TODOS los thunks antes de publicar ready
            g_realState.store(2, std::memory_order_release);
            loadedNow = true;
        }
    }
    if (initLogging && g_realState.load(std::memory_order_acquire) == 2) {
        bool expected = false;
        if (g_realEventEmitted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            try {
                std::string f;
                mh::JsonAdd(f, "deferred", mh::JsonBool(g_deferredRealLoad));
                mh::JsonAdd(f, "loaded_now", mh::JsonBool(loadedNow));
                mh::Emit("real_loaded", f);
            } catch (...) {
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Logging: directorio y flags de entorno
// ---------------------------------------------------------------------------
std::wstring ModuleDir(HMODULE m) {
    wchar_t p[32768];
    const DWORD n = GetModuleFileNameW(m, p, (DWORD)(sizeof(p) / sizeof(p[0])));
    if (!n || n >= sizeof(p) / sizeof(p[0])) return L"";
    std::wstring s(p, n);
    const size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : s.substr(0, pos);
}

bool EnvFlag(const wchar_t* name) {
    wchar_t v[32];
    const DWORD n = GetEnvironmentVariableW(name, v, (DWORD)(sizeof(v) / sizeof(v[0])));
    if (!n || n >= sizeof(v) / sizeof(v[0])) return false;
    v[n] = 0;
    return _wtoi(v) != 0;
}

void InitLogging(HMODULE self) {
    try {
        const bool dump = EnvFlag(L"MESH_HYBRID_DUMP");
        const bool capture = dump || EnvFlag(L"MESH_HYBRID_CAPTURE");
        std::vector<std::wstring> cands;
        wchar_t buf[32768];
        const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) cands.emplace_back(buf, n);
        const std::wstring proxyDir = ModuleDir(self);
        if (!proxyDir.empty()) cands.push_back(proxyDir + L"\\logs");
        const std::wstring exeDir = ModuleDir(GetModuleHandleW(nullptr));
        if (!exeDir.empty()) {
            bool dup = false;
            for (const std::wstring& c : cands)
                if (_wcsicmp(c.c_str(), (exeDir + L"\\logs").c_str()) == 0) dup = true;
            if (!dup) cands.push_back(exeDir + L"\\logs");
        }
        for (const std::wstring& c : cands) {
            const std::wstring regPath = mh::registry::ResolveRegistryPath(c, proxyDir);
            if (mh::LogInit(c, dump, g_deferredRealLoad, regPath, capture)) {
                try {
                    mh::crash::SetLogDir(c.c_str());
                } catch (...) {
                }
                return;
            }
        }
        mh::LogInit(L"", dump, g_deferredRealLoad, std::wstring(), capture);  // logging desactivado, sin romper la app
    } catch (...) {
        try {
            mh::LogInit(L"", false);
        } catch (...) {
        }
    }
}

// ---------------------------------------------------------------------------
// Marcador temprano en DllMain (Hito 4.1): SOLO Win32 + buffers de pila. Sin
// std::wstring/string, sin CRT pesado, sin hilos, seguro bajo loader lock.
// ---------------------------------------------------------------------------
bool EarlyCreateDirTree(const wchar_t* path) {
    if (!path || !*path) return false;
    wchar_t tmp[2048];
    const size_t len = wcsnlen(path, 2047);
    if (len == 0 || len >= 2048) return false;
    memcpy(tmp, path, (len + 1) * sizeof(wchar_t));
    for (size_t i = 0; i < len; ++i) {
        const wchar_t c = tmp[i];
        if (c != L'\\' && c != L'/') continue;
        if (i == 0) continue;
        if (i == 2 && tmp[1] == L':') continue;
        tmp[i] = L'\0';
        CreateDirectoryW(tmp, nullptr);
        tmp[i] = c;
    }
    CreateDirectoryW(tmp, nullptr);
    const DWORD attrs = GetFileAttributesW(tmp);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

void EarlyModuleDir(HMODULE m, wchar_t* out, size_t cap) {
    out[0] = L'\0';
    wchar_t full[2048];
    const DWORD n = GetModuleFileNameW(m, full, 2048);
    if (n == 0 || n >= 2048) return;
    size_t slash = 0;
    bool found = false;
    for (size_t i = n; i > 0; --i) {
        if (full[i - 1] == L'\\' || full[i - 1] == L'/') {
            slash = i - 1;
            found = true;
            break;
        }
    }
    if (!found || slash + 1 >= cap) return;
    memcpy(out, full, slash * sizeof(wchar_t));
    out[slash] = L'\0';
}

bool EarlyJoinAndTryDir(const wchar_t* base, const wchar_t* suffix, wchar_t* out, size_t cap) {
    if (!base || !*base) return false;
    const size_t b = wcsnlen(base, 2047);
    const size_t s = wcsnlen(suffix, 256);
    if (b == 0 || b + s + 2 >= cap) return false;
    memcpy(out, base, b * sizeof(wchar_t));
    out[b] = L'\0';
    if (s > 0) {
        size_t pos = b;
        if (out[pos - 1] != L'\\' && out[pos - 1] != L'/') out[pos++] = L'\\';
        memcpy(out + pos, suffix, (s + 1) * sizeof(wchar_t));
    }
    return EarlyCreateDirTree(out);
}

bool EarlyResolveLogDir(HMODULE self, wchar_t* out, size_t cap) {
    out[0] = L'\0';
    wchar_t env[2048];
    const DWORD en = GetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", env, 2048);
    if (en > 0 && en < 2048) {
        env[en] = L'\0';
        if (EarlyCreateDirTree(env)) {
            const size_t n = wcsnlen(env, cap - 1);
            if (n < cap) {
                memcpy(out, env, (n + 1) * sizeof(wchar_t));
                return true;
            }
        }
    }
    wchar_t dir[2048];
    EarlyModuleDir(self, dir, 2048);
    if (dir[0] && EarlyJoinAndTryDir(dir, L"logs", out, cap)) return true;
    EarlyModuleDir(GetModuleHandleW(nullptr), dir, 2048);
    if (dir[0] && EarlyJoinAndTryDir(dir, L"logs", out, cap)) return true;
    out[0] = L'\0';
    return false;
}

size_t EarlyAppend(char* buf, size_t cap, size_t len, const char* s, size_t n) {
    if (!s || !n || len >= cap) return len;
    size_t room = cap - len - 1;
    if (n > room) n = room;
    memcpy(buf + len, s, n);
    return len + n;
}

size_t EarlyAppendStr(char* buf, size_t cap, size_t len, const char* s) {
    return s ? EarlyAppend(buf, cap, len, s, strlen(s)) : len;
}

size_t EarlyAppendU64(char* buf, size_t cap, size_t len, uint64_t v) {
    char tmp[32];
    size_t n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v && n < sizeof(tmp)) {
            tmp[n++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    for (size_t i = 0; i < n / 2; ++i) {
        const char t = tmp[i];
        tmp[i] = tmp[n - 1 - i];
        tmp[n - 1 - i] = t;
    }
    return EarlyAppend(buf, cap, len, tmp, n);
}

void EarlyWriteAttachMarker(const wchar_t* logDir, const wchar_t* modulePath, bool deferred) {
    if (!logDir || !*logDir) return;
    wchar_t capture[2048];
    const size_t l = wcsnlen(logDir, 2047);
    if (l + 16 >= 2048) return;
    memcpy(capture, logDir, l * sizeof(wchar_t));
    if (l > 0 && capture[l - 1] != L'\\' && capture[l - 1] != L'/') capture[l] = L'\\', capture[l + 1] = L'\0';
    else capture[l] = L'\0';
    wcsncat_s(capture, 2048, L"capture.jsonl", _TRUNCATE);

    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    const uint64_t qv = static_cast<uint64_t>(qpc.QuadPart);
    const DWORD pid = GetCurrentProcessId();

    char u8[4096];
    int u8n = 0;
    if (modulePath && *modulePath) {
        u8n = WideCharToMultiByte(CP_UTF8, 0, modulePath, -1, u8, static_cast<int>(sizeof(u8)) - 1, nullptr,
                                  nullptr);
        if (u8n > 0) --u8n;
        else u8n = 0;
    }
    char line[12288];
    size_t len = 0;
    len = EarlyAppendStr(line, sizeof(line), len, "{\"time_us\":0,\"qpc\":");
    len = EarlyAppendU64(line, sizeof(line), len, qv);
    len = EarlyAppendStr(line, sizeof(line), len, ",\"type\":\"proxy_attach\",\"pid\":");
    len = EarlyAppendU64(line, sizeof(line), len, pid);
    len = EarlyAppendStr(line, sizeof(line), len, ",\"deferred\":");
    len = EarlyAppendStr(line, sizeof(line), len, deferred ? "true" : "false");
    len = EarlyAppendStr(line, sizeof(line), len, ",\"module\":\"");
    static const char* kHex = "0123456789abcdef";
    for (int i = 0; i < u8n; ++i) {
        const unsigned char c = static_cast<unsigned char>(u8[i]);
        if (c == '"') len = EarlyAppendStr(line, sizeof(line), len, "\\\"");
        else if (c == '\\') len = EarlyAppendStr(line, sizeof(line), len, "\\\\");
        else if (c < 0x20) {
            char esc[7] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 15], 0};
            len = EarlyAppend(line, sizeof(line), len, esc, 6);
        } else {
            len = EarlyAppend(line, sizeof(line), len, reinterpret_cast<const char*>(&c), 1);
        }
    }
    len = EarlyAppendStr(line, sizeof(line), len, "\"}\n");
    line[len] = '\0';

    HANDLE h = CreateFileW(capture, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    {
        std::lock_guard<std::mutex> lk(mh::CaptureFileMutex());
        DWORD written = 0;
        size_t off = 0;
        while (off < len) {
            if (!WriteFile(h, line + off, static_cast<DWORD>(len - off), &written, nullptr) || written == 0)
                break;
            off += written;
        }
        FlushFileBuffers(h);
    }
    CloseHandle(h);
}

// M3: inicializacion perezosa (logging + pin) fuera de DllMain/loader lock.
bool EnsureProxyInit() {
    if (g_initDone.load(std::memory_order_acquire)) return true;
    try {
        std::lock_guard<std::mutex> lk(g_initMu);
        if (g_initDone.load(std::memory_order_relaxed)) return true;
        try {
            pin_self();
        } catch (...) {
        }
        try {
            InitLogging(g_self ? g_self : GetModuleHandleW(nullptr));
        } catch (...) {
            try {
                mh::LogInit(L"", false);
            } catch (...) {
            }
        }
        // Hito 2/3: rutas de cache/fallos + carga perezosa del registro O(1)
        // (fail-safe: ausente/invalido => tabla vacia, nunca bloquea el
        // passthrough). Fuera de DllMain.
        try {
            const std::wstring logDir = mh::LogDir();
            const HMODULE selfMod = g_self ? g_self : GetModuleHandleW(nullptr);
            const std::wstring proxyDir = ModuleDir(selfMod);
            const std::wstring exeDir = ModuleDir(GetModuleHandleW(nullptr));
            mh::emu::Init(proxyDir, exeDir, logDir);
            const mh::registry::RegistryTable* reg =
                mh::registry::LoadRegistryAtStartup(logDir, proxyDir);
            if (mh::CaptureIsEnabled()) {
                if (reg && reg->Loaded()) {
                    std::string msg = "registry cargado: entries=" + std::to_string(reg->EntryCount());
                    if (reg->InvalidEntryCount() != 0) {
                        msg += " invalidas=" + std::to_string(reg->InvalidEntryCount());
                        msg += " bad_crc=" + std::to_string(reg->BadCrcEntryCount());
                    }
                    mh::DiagLog("info", msg);
                } else {
                    std::string msg = "registry no cargado (fallback total)";
                    const std::string& err = mh::registry::GlobalRegistryError();
                    if (!err.empty()) msg += ": " + err;
                    mh::DiagLog("info", msg);
                }
            }
        } catch (...) {
        }
        g_initDone.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

// SCSKiller (proxy.cpp:7165-7173): si el exe declara D3D12SDKPath (Agility SDK)
// aun sin inicializar y el System32\d3d12.dll no estaba cargado, cargar el real
// en DllMain puede fallar. Hito 4.1: en vez de rechazar la carga del proxy
// (FALSE), se mantiene cargado y se difiere SOLO la carga del real al primer
// export local (EnsureRealLoaded).
bool ShouldDeferRealLoad() {
    const HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return false;
    const auto sdkPath = (const char* const*)GetProcAddress(exe, "D3D12SDKPath");
    const bool hasVersion = GetProcAddress(exe, "D3D12SDKVersion") != nullptr;
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n + 11 > MAX_PATH) return false;
    if (FAILED(wcscat_s(sys, MAX_PATH, L"\\d3d12.dll"))) return false;
    return sdkPath && !*sdkPath && hasVersion && !GetModuleHandleW(sys);
}

// ---------------------------------------------------------------------------
// Vtable patching v0.10.4 (paridad Rust slottab.rs, Issue #1):
// - Sin tope de vtables: `canonicalOrig` atomico por slot + mapa dinamico
//   (`vt -> orig`) solo para vtables cuyo original difiere del canonico.
//   `dynamicCount` permite que `OrigFor` no tome el lock en el caso comun.
// - Lecturas/escrituras atomicas reales (std::atomic_ref<void*>) sobre el
//   puntero de vtable del objeto y los slots de la vtable (alineados).
// - `HookSlot`: si el slot ya es el hook no reescribe ni llama VirtualProtect
//   (las copias de plantilla ya parcheada se resuelven via canonicalOrig).
//   Si la pagina es escribible (heap RW por instancia `cl+0x5d8`) se escribe
//   con store atomico sin VirtualProtect; si es read-only (.rdata) se usa
//   VirtualProtect temporal y se restaura la proteccion.
// ---------------------------------------------------------------------------
inline void* LoadPtrAtomic(void* const* p) noexcept {
    return std::atomic_ref<void*>(*const_cast<void**>(p)).load(std::memory_order_acquire);
}

inline void StorePtrAtomic(void** p, void* v) noexcept {
    std::atomic_ref<void*>(*p).store(v, std::memory_order_release);
}

inline void* VtablePtrOf(void* obj) noexcept {
    return obj ? LoadPtrAtomic(reinterpret_cast<void* const*>(obj)) : nullptr;
}

inline bool IsWritablePage(const void* addr) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const DWORD prot = mbi.Protect & 0xFFu;
    return prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY ||
           prot == PAGE_EXECUTE_WRITECOPY;
}

// True cuando `addr` cae en una imagen de modulo (plantilla .rdata/.data
// compartida). Las vtables heap por instancia son MEM_PRIVATE.
inline bool IsImagePage(const void* addr) noexcept {
    if (!addr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    return mbi.Type == MEM_IMAGE;
}

struct SlotTab {
    std::atomic<int> slot{-1};
    std::atomic<void*> hook{nullptr};
    // Primer original observado por slot: fallback canonico para vtables cuyo
    // slot ya contiene el hook (copias de plantilla parcheada / heap reuse).
    std::atomic<void*> canonicalOrig{nullptr};
    // Overrides exactos solo para vtables con original != canonicalOrig.
    std::mutex dynMu;
    std::unordered_map<void*, void*> dynamic;
    std::atomic<uint64_t> dynamicCount{0};
    std::atomic<bool> warnedUnknown{false};
};

std::mutex g_hookMu;
std::atomic<uint64_t> g_virtualProtectCalls{0};

void InsertDynamicLocked(SlotTab& t, void* vt, void* orig) {
    std::lock_guard<std::mutex> lk(t.dynMu);
    t.dynamic[vt] = orig;
    t.dynamicCount.store(static_cast<uint64_t>(t.dynamic.size()), std::memory_order_release);
}

void RemoveDynamicLocked(SlotTab& t, void* vt) {
    std::lock_guard<std::mutex> lk(t.dynMu);
    if (t.dynamic.erase(vt) != 0u)
        t.dynamicCount.store(static_cast<uint64_t>(t.dynamic.size()), std::memory_order_release);
}

void UnregisterVtable(SlotTab& t, void* vt) {
    if (!vt) return;
    std::lock_guard<std::mutex> lk(g_hookMu);
    RemoveDynamicLocked(t, vt);
}

// Filtros de QueryInterface (paridad Rust riid_is_device_qi / riid_is_hookable_cl_qi).
mh::emu::GuidValue ToGuidValue(REFGUID g) noexcept {
    mh::emu::GuidValue v{};
    static_assert(sizeof(v) == sizeof(GUID), "GuidValue debe coincidir con GUID");
    std::memcpy(&v, &g, sizeof v);
    return v;
}

bool RiidIsDeviceQi(REFGUID iid) noexcept { return mh::emu::RiidIsDeviceQi(ToGuidValue(iid)); }
bool RiidIsHookableClQi(REFGUID iid) noexcept { return mh::emu::RiidIsHookableClQi(ToGuidValue(iid)); }

// Guardas de reentrancia thread_local para QueryInterface (paridad Rust
// CL_QI_GUARD / DEV_QI_GUARD).
thread_local bool g_clQiGuard = false;
thread_local bool g_devQiGuard = false;
// Contador de llamadas internas de emulacion a SetPipelineState: permite
// atravesar capas (Debug Layer) cuyos wrappers reenvian por la vtable interna
// tambien hookeada, sin que el filtro de PSOs emulados bloquee el PSO real.
thread_local int g_emuForceForwardSetPso = 0;

struct ThreadBoolGuard {
    bool* flag = nullptr;
    bool prev = false;
    explicit ThreadBoolGuard(bool& f) noexcept : flag(&f), prev(f) { f = true; }
    ~ThreadBoolGuard() {
        if (flag) *flag = prev;
    }
    ThreadBoolGuard(const ThreadBoolGuard&) = delete;
    ThreadBoolGuard& operator=(const ThreadBoolGuard&) = delete;
};

inline void* VtablePtrOfRaw(void* obj) noexcept { return obj ? *reinterpret_cast<void**>(obj) : nullptr; }

inline void ReleaseComRaw(void* obj) noexcept {
    if (!obj) return;
    static_cast<IUnknown*>(obj)->Release();
}

// QI con guarda activa (evita recursion del post-hook de QueryInterface).
void* ClQiGuarded(void* obj, REFIID iid) noexcept {
    if (!obj) return nullptr;
    ThreadBoolGuard guard(g_clQiGuard);
    void* out = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(obj)->QueryInterface(iid, &out)) && out) return out;
    return nullptr;
}

void* DevQiGuarded(void* obj, REFIID iid) noexcept {
    if (!obj) return nullptr;
    ThreadBoolGuard guard(g_devQiGuard);
    void* out = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(obj)->QueryInterface(iid, &out)) && out) return out;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.3: MESH_HYBRID_TRACE_CL=1 (paridad Rust trace_cl_enabled /
// emit_cl_trace). Apagado: solo una carga atomica + rama; sin I/O ni allocs.
// ---------------------------------------------------------------------------
std::atomic<int> g_traceClState{0};  // 0 = sin resolver, 1 = off, 2 = on
std::mutex g_traceClStateMu;

bool TraceClEnabled() noexcept {
    int s = g_traceClState.load(std::memory_order_acquire);
    if (s != 0) return s == 2;
    try {
        std::lock_guard<std::mutex> lk(g_traceClStateMu);
        s = g_traceClState.load(std::memory_order_relaxed);
        if (s == 0) {
            char v[16]{};
            const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TRACE_CL", v, static_cast<DWORD>(sizeof v));
            const bool on = (n == 1 && v[0] == '1');
            s = on ? 2 : 1;
            g_traceClState.store(s, std::memory_order_release);
        }
        return s == 2;
    } catch (...) {
        return false;
    }
}

void ResetTraceClStateForTest() noexcept {
    try {
        std::lock_guard<std::mutex> lk(g_traceClStateMu);
        g_traceClState.store(0, std::memory_order_release);
    } catch (...) {
    }
}

std::string FormatClTraceLine(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type,
                              bool hasList6, bool hasList7, bool hooked) {
    if (!event) return std::string();
    char line[512];
    const int n = std::snprintf(
        line, sizeof line,
        "{\"type\":\"cl_trace\",\"event\":\"%s\",\"cl\":\"0x%llx\",\"vtable_before\":\"0x%llx\","
        "\"vtable_after\":\"0x%llx\",\"cl_type\":%u,\"has_list6\":%s,\"has_list7\":%s,\"hooked\":%s}\n",
        event, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cl)),
        static_cast<unsigned long long>(vtBefore), static_cast<unsigned long long>(vtAfter),
        static_cast<unsigned>(type), hasList6 ? "true" : "false", hasList7 ? "true" : "false",
        hooked ? "true" : "false");
    if (n <= 0 || n >= static_cast<int>(sizeof line)) return std::string();
    return std::string(line, static_cast<size_t>(n));
}

void EmitClTrace(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type, bool hasList6,
                 bool hasList7, bool hooked) noexcept {
    if (!TraceClEnabled() || !event) return;
    try {
        const std::string line = FormatClTraceLine(event, cl, vtBefore, vtAfter, type, hasList6, hasList7, hooked);
        if (line.empty()) return;
        const std::wstring& logDir = mh::LogDir();
        if (logDir.empty()) return;
        std::lock_guard<std::mutex> lk(mh::CaptureFileMutex());
        const std::wstring path = logDir + L"\\capture.jsonl";
        HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        size_t off = 0;
        while (off < line.size()) {
            DWORD wrote = 0;
            if (!WriteFile(h, line.data() + off, static_cast<DWORD>(line.size() - off), &wrote, nullptr) ||
                wrote == 0)
                break;
            off += wrote;
        }
        CloseHandle(h);
    } catch (...) {
    }
}

void* OrigFor(SlotTab& t, void* self) {
    if (!self) return nullptr;
    const int slot = t.slot.load(std::memory_order_acquire);
    void* hook = t.hook.load(std::memory_order_acquire);
    if (slot < 0 || slot >= 512 || !hook) return nullptr;
    void* vt = VtablePtrOf(self);
    if (!vt) return nullptr;
    void* const* vtSlots = static_cast<void* const*>(vt);
    const void* cur = LoadPtrAtomic(vtSlots + slot);
    if (cur != hook) {
        // Vtable no hookeada en este slot (o desconocida): su entrada actual
        // es su propio original real.
        return const_cast<void*>(cur);
    }
    if (t.dynamicCount.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lk(t.dynMu);
        auto it = t.dynamic.find(vt);
        if (it != t.dynamic.end()) return it->second;
    }
    // Copia de plantilla ya parcheada / heap reutilizado: original canonico.
    return t.canonicalOrig.load(std::memory_order_acquire);
}

void HookSlot(SlotTab& t, void* obj, int slot, void* hook) {
    if (!obj || slot < 0 || slot >= 512 || !hook) return;
    if (!VtablePtrOf(obj)) return;
    std::lock_guard<std::mutex> lk(g_hookMu);
    const int curSlot = t.slot.load(std::memory_order_relaxed);
    if (curSlot < 0) {
        t.slot.store(slot, std::memory_order_release);
        t.hook.store(hook, std::memory_order_release);
    } else if (curSlot != slot) {
        return;  // configuracion inconsistente: no parchear
    }
    // Re-leer la vtable bajo lock global (D3D12Core puede cambiarla).
    void* vt = VtablePtrOf(obj);
    if (!vt) return;
    void** entry = static_cast<void**>(vt) + slot;
    void* current = LoadPtrAtomic(entry);
    if (current == hook) {
        // Vtable ya parcheada (p.ej. copia de plantilla): no reescribir ni
        // llamar VirtualProtect. `OrigFor` la resuelve via canonicalOrig.
        return;
    }
    const bool writable = IsWritablePage(entry);
    DWORD oldProt = 0;
    if (!writable) {
        g_virtualProtectCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!VirtualProtect(entry, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) return;
    }
    // Publicar canonicalOrig antes de exponer el hook en el slot. Sigue siendo
    // fallback para copias de plantilla parcheadas que nunca se registraron.
    if (!t.canonicalOrig.load(std::memory_order_acquire)) {
        t.canonicalOrig.store(current, std::memory_order_release);
    }
    // Registrar SIEMPRE el original exacto para esta vtable: una vtable heap
    // reutilizada puede cambiar el contenido del mismo slot (COPY -> DIRECT);
    // sin entrada por-vtable `origFor` caeria al canonico de otro estado/tipo.
    InsertDynamicLocked(t, vt, current);
    StorePtrAtomic(entry, hook);
    if (!writable) {
        DWORD tmp = 0;
        VirtualProtect(entry, sizeof(void*), oldProt, &tmp);
    }
}

#define ORIG(tab, self, Type) ((Type)OrigFor(tab, self))

// Antes de cualquier patch: el codigo de los hooks queda en el runtime/otros
// modulos para toda la vida del proceso; el modulo no debe descargarse.
void pin_self() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&pin_self,
                       &self);
}

// ---------------------------------------------------------------------------
// Slots (verificados con offsetof contra d3d12.h 10.0.26100.0)
// ---------------------------------------------------------------------------
enum DevSlot {
    kDevCreateCommandQueue = 8,  // ID3D12Device::CreateCommandQueue (M1)
    kDevCreateGraphicsPipelineState = 10,
    kDevCreateComputePipelineState = 11,
    kDevCreateCommandList = 12,
    kDevCheckFeatureSupport = 13,
    kDevCreateDescriptorHeap = 14,
    kDevCreateRootSignature = 16,
    kDevCreateConstantBufferView = 17,
    kDevCreateShaderResourceView = 18,
    kDevCreateUnorderedAccessView = 19,
    kDevCreateCommittedResource = 27,
    kDevCreatePlacedResource = 29,
    kDevCreateReservedResource = 30,
    kDevCreateCommandSignature = 41,
    kDevCreatePipelineLibrary = 44,     // ID3D12Device1
    kDevCreatePipelineState = 47,
    kDevCreateCommandList1 = 51,
    kDevCreateCommittedResource1 = 53,  // ID3D12Device4
    kDevCreateCommittedResource2 = 69,  // ID3D12Device8
    kDevCreatePlacedResource1 = 70,     // ID3D12Device8
    kDevCreateCommandQueue1 = 75,       // ID3D12Device9 (M1)
};
static_assert(kDevCreateCommandList1 == 51,
              "ID3D12Device4::CreateCommandList1 debe ser el slot 51 (verificado contra d3d12.h 10.0.26100.0)");
enum ClSlot {
    kClClose = 9,
    kClReset = 10,
    kClClearState = 11,
    kClDrawInstanced = 12,
    kClDrawIndexedInstanced = 13,
    kClDispatch = 14,
    kClCopyBufferRegion = 15,
    kClCopyTextureRegion = 16,
    kClCopyResource = 17,
    kClResolveSubresource = 19,
    kClIASetPrimitiveTopology = 20,
    kClRSSetViewports = 21,
    kClRSSetScissorRects = 22,
    kClOMSetBlendFactor = 23,
    kClOMSetStencilRef = 24,
    kClSetPipelineState = 25,
    kClResourceBarrier = 26,
    kClExecuteBundle = 27,
    kClSetDescriptorHeaps = 28,
    kClSetComputeRootSignature = 29,
    kClSetGraphicsRootSignature = 30,
    kClSetComputeRootDescriptorTable = 31,
    kClSetGraphicsRootDescriptorTable = 32,
    kClSetComputeRoot32BitConstant = 33,
    kClSetGraphicsRoot32BitConstant = 34,
    kClSetComputeRoot32BitConstants = 35,
    kClSetGraphicsRoot32BitConstants = 36,
    kClSetComputeRootConstantBufferView = 37,
    kClSetGraphicsRootConstantBufferView = 38,
    kClSetComputeRootShaderResourceView = 39,
    kClSetGraphicsRootShaderResourceView = 40,
    kClSetComputeRootUnorderedAccessView = 41,
    kClSetGraphicsRootUnorderedAccessView = 42,
    kClIASetIndexBuffer = 43,
    kClIASetVertexBuffers = 44,
    kClOMSetRenderTargets = 46,
    kClClearDepthStencilView = 47,
    kClClearRenderTargetView = 48,
    kClClearUnorderedAccessViewUint = 49,
    kClClearUnorderedAccessViewFloat = 50,
    kClDiscardResource = 51,
    kClBeginQuery = 52,
    kClEndQuery = 53,
    kClResolveQueryData = 54,
    kClSetPredication = 55,
    kClExecuteIndirect = 59,
    kClBeginRenderPass = 68,  // ID3D12GraphicsCommandList4
    kClEndRenderPass = 69,    // ID3D12GraphicsCommandList4
    kClDispatchMesh = 79,     // ID3D12GraphicsCommandList6
    kClBarrier = 80,          // ID3D12GraphicsCommandList7
};
enum PlSlot {
    kPlStorePipeline = 8,
    kPlLoadGraphicsPipeline = 9,
    kPlLoadComputePipeline = 10,
    kPlLoadPipeline = 13,  // ID3D12PipelineLibrary1
};
enum { kUnknownQueryInterface = 0, kUnknownRelease = 2 };  // IUnknown::QueryInterface/Release
enum { kQueueExecuteCommandLists = 10 };
enum { kFactoryCreateDevice = 9, kSdkCreateDeviceFactory = 4 };

SlotTab t_devCreateCommandQueue, t_devCreateGraphicsPipelineState, t_devCreateComputePipelineState,
    t_devCreateCommandList, t_devCheckFeatureSupport, t_devCreateDescriptorHeap, t_devCreateRootSignature,
    t_devCreateConstantBufferView, t_devCreateShaderResourceView, t_devCreateUnorderedAccessView,
    t_devCreateCommittedResource, t_devCreatePlacedResource, t_devCreateReservedResource, t_devCreateCommandSignature,
    t_devCreatePipelineLibrary, t_devCreatePipelineState, t_devCreateCommandList1, t_devCreateCommittedResource1,
    t_devCreateCommittedResource2, t_devCreatePlacedResource1, t_devCreateCommandQueue1, t_qExecuteCommandLists;
SlotTab t_clRelease, t_resRelease, t_clQueryInterface, t_clBarrier, t_devQueryInterface;

SlotTab t_plStorePipeline, t_plLoadGraphicsPipeline, t_plLoadComputePipeline, t_plLoadPipeline;

SlotTab t_clClose, t_clReset, t_clClearState, t_clDrawInstanced, t_clDrawIndexedInstanced, t_clDispatch,
    t_clCopyBufferRegion, t_clCopyTextureRegion, t_clCopyResource, t_clResolveSubresource,
    t_clIASetPrimitiveTopology, t_clRSSetViewports, t_clRSSetScissorRects, t_clOMSetBlendFactor,
    t_clOMSetStencilRef, t_clSetPipelineState, t_clResourceBarrier, t_clExecuteBundle,
    t_clSetDescriptorHeaps, t_clSetComputeRootSignature, t_clSetGraphicsRootSignature, t_clSetRoot[12],
    t_clIASetIndexBuffer, t_clIASetVertexBuffers, t_clOMSetRenderTargets, t_clClearDsv, t_clClearRtv,
    t_clClearUavUint, t_clClearUavFloat, t_clDiscardResource, t_clBeginQuery, t_clEndQuery,
    t_clResolveQueryData, t_clSetPredication, t_clExecuteIndirect, t_clBeginRenderPass, t_clEndRenderPass,
    t_clDispatchMesh;

SlotTab t_facCreateDevice, t_sdkCreateDeviceFactory;

// Elimina overrides dinamicos de una vtable destruida de TODOS los SlotTabs de
// command list (paridad Rust unregister_cl_vtable). Se invoca en Hk_ClRelease
// cuando el refcount llega a 0 (la vtable heap por instancia puede reutilizarse).
void UnregisterClVtable(void* vt) {
    if (!vt) return;
    SlotTab* const tabs[] = {
        &t_clClose, &t_clReset, &t_clClearState, &t_clDrawInstanced, &t_clDrawIndexedInstanced, &t_clDispatch,
        &t_clCopyBufferRegion, &t_clCopyTextureRegion, &t_clCopyResource, &t_clResolveSubresource,
        &t_clIASetPrimitiveTopology, &t_clRSSetViewports, &t_clRSSetScissorRects, &t_clOMSetBlendFactor,
        &t_clOMSetStencilRef, &t_clSetPipelineState, &t_clResourceBarrier, &t_clExecuteBundle,
        &t_clSetDescriptorHeaps, &t_clSetComputeRootSignature, &t_clSetGraphicsRootSignature,
        &t_clIASetIndexBuffer, &t_clIASetVertexBuffers, &t_clOMSetRenderTargets, &t_clClearDsv, &t_clClearRtv,
        &t_clClearUavUint, &t_clClearUavFloat, &t_clDiscardResource, &t_clBeginQuery, &t_clEndQuery,
        &t_clResolveQueryData, &t_clSetPredication, &t_clExecuteIndirect, &t_clBeginRenderPass,
        &t_clEndRenderPass, &t_clDispatchMesh, &t_clBarrier, &t_clRelease, &t_clQueryInterface,
    };
    for (SlotTab* tab : tabs) UnregisterVtable(*tab, vt);
    for (SlotTab& tab : t_clSetRoot) UnregisterVtable(tab, vt);
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.5 (paridad Rust v0.10.6 hooks.rs): propiedad de vtables de
// command list. Las plantillas de imagen (MEM_IMAGE) nunca se parchean
// in-place: se clona una vtable privada por objeto (tamano segun interfaces
// validadas; hasta List10=86 slots, no-graficas 32). Las vtables heap por
// instancia (MEM_PRIVATE) se parchean in-place con originales exactos por
// vtable. `CL_HEAP_VTABLES` recuerda la ultima vtable heap por CL para
// desregistrarla en Release incluso tras swaps de Reset/Close.
// ---------------------------------------------------------------------------
constexpr size_t kPrivateVtMaxSlots = 96;
constexpr size_t kNonGraphicsClVtableSlots = 32;
constexpr size_t kClVtblSlotsBaseGfx = 60;
constexpr size_t kClVtblSlotsList4 = 77;
constexpr size_t kClVtblSlotsList6 = 80;
constexpr size_t kClVtblSlotsList7 = 81;
constexpr size_t kClVtblSlotsList8 = 82;
constexpr size_t kClVtblSlotsList9 = 84;
constexpr size_t kClVtblSlotsList10 = 86;

struct PrivateClVtable {
    uintptr_t obj = 0;
    uintptr_t source = 0;
    uintptr_t buf = 0;
    size_t len = 0;
};

std::mutex g_clVtMu;
std::vector<PrivateClVtable> g_privateClVtables;
std::vector<std::pair<uintptr_t, uintptr_t>> g_clHeapVtables;

size_t ReadablePrefixSlots(uintptr_t addr, size_t maxSlots) noexcept {
    size_t copied = 0;
    while (copied < maxSlots) {
        const uintptr_t cur = addr + copied * sizeof(void*);
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof mbi) != sizeof mbi) break;
        if (mbi.State != MEM_COMMIT) break;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t end = base + static_cast<uintptr_t>(mbi.RegionSize);
        if (end <= cur) break;
        const size_t avail = static_cast<size_t>((end - cur) / sizeof(void*));
        if (avail == 0) break;
        copied += (avail < (maxSlots - copied)) ? avail : (maxSlots - copied);
    }
    return copied;
}

bool IsPrivateClVtable(void* vt) {
    if (!vt) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(vt);
    std::lock_guard<std::mutex> lk(g_clVtMu);
    for (const PrivateClVtable& e : g_privateClVtables) {
        if (e.buf == a) return true;
    }
    return false;
}

void FreePrivateClVtableEntry(const PrivateClVtable& entry) {
    if (entry.buf) {
        try {
            UnregisterClVtable(reinterpret_cast<void*>(entry.buf));
        } catch (...) {
        }
        delete[] reinterpret_cast<uintptr_t*>(entry.buf);
    }
}

// Devuelve la vtable efectiva de `obj` (copia privada si era plantilla de
// imagen; la misma si es heap por instancia); 0 si no se puede asegurar.
void* EnsurePrivateClVtable(void* obj, size_t minSlots) {
    if (!obj) return nullptr;
    void* vtRaw = VtablePtrOf(obj);
    if (!vtRaw) return nullptr;
    const uintptr_t vt = reinterpret_cast<uintptr_t>(vtRaw);
    size_t target = minSlots < 1 ? 1 : minSlots;
    if (target > kPrivateVtMaxSlots) target = kPrivateVtMaxSlots;
    PrivateClVtable oldEntry{};
    bool haveOld = false;
    uintptr_t result = 0;
    {
        std::lock_guard<std::mutex> lk(g_clVtMu);
        auto existing = g_privateClVtables.end();
        for (auto it = g_privateClVtables.begin(); it != g_privateClVtables.end(); ++it) {
            if (it->buf == vt) {
                existing = it;
                break;
            }
        }
        if (existing != g_privateClVtables.end()) {
            if (existing->len < target) {
                const size_t copySlots = ReadablePrefixSlots(existing->source, target);
                if (copySlots > existing->len) {
                    const uintptr_t* src = reinterpret_cast<const uintptr_t*>(existing->source);
                    uintptr_t* dst = reinterpret_cast<uintptr_t*>(existing->buf);
                    for (size_t i = existing->len; i < copySlots; ++i) dst[i] = src[i];
                }
                existing->len = target;
            }
            result = vt;
        } else if (!IsImagePage(vtRaw)) {
            // Vtable heap por instancia: se conserva y parchea in-place.
            result = vt;
        } else {
            // Copia heap privada de la plantilla de imagen (cero inicial,
            // copia del prefijo legible).
            const uintptr_t objAddr = reinterpret_cast<uintptr_t>(obj);
            for (auto it = g_privateClVtables.begin(); it != g_privateClVtables.end(); ++it) {
                if (it->obj == objAddr) {
                    oldEntry = *it;
                    haveOld = true;
                    g_privateClVtables.erase(it);
                    break;
                }
            }
            auto* buf = new (std::nothrow) uintptr_t[kPrivateVtMaxSlots]();
            if (!buf) {
                // No parchear la plantilla de imagen: abortar sin copia.
                if (haveOld) {
                    g_privateClVtables.push_back(oldEntry);
                    haveOld = false;
                }
                result = 0;
            } else {
                const uintptr_t bufAddr = reinterpret_cast<uintptr_t>(buf);
                const size_t copySlots = ReadablePrefixSlots(vt, target);
                if (copySlots > 0) {
                    std::memcpy(buf, reinterpret_cast<const void*>(vt), copySlots * sizeof(uintptr_t));
                }
                g_privateClVtables.push_back(PrivateClVtable{objAddr, vt, bufAddr, target});
                // Publicar la copia privada antes de hookear sus slots.
                StorePtrAtomic(reinterpret_cast<void**>(obj), reinterpret_cast<void*>(bufAddr));
                result = bufAddr;
            }
        }
    }
    if (haveOld) FreePrivateClVtableEntry(oldEntry);
    return reinterpret_cast<void*>(result);
}

void CleanupPrivateClVtable(void* obj) {
    if (!obj) return;
    const uintptr_t objAddr = reinterpret_cast<uintptr_t>(obj);
    PrivateClVtable entry{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_clVtMu);
        for (auto it = g_privateClVtables.begin(); it != g_privateClVtables.end(); ++it) {
            if (it->obj == objAddr) {
                entry = *it;
                found = true;
                g_privateClVtables.erase(it);
                break;
            }
        }
    }
    if (found) FreePrivateClVtableEntry(entry);
}

void RecordClHeapVtable(void* cl, void* vtRaw) {
    if (!cl || !vtRaw) return;
    if (IsImagePage(vtRaw)) return;
    if (IsPrivateClVtable(vtRaw)) return;
    const uintptr_t clAddr = reinterpret_cast<uintptr_t>(cl);
    const uintptr_t vt = reinterpret_cast<uintptr_t>(vtRaw);
    uintptr_t oldVt = 0;
    {
        std::lock_guard<std::mutex> lk(g_clVtMu);
        bool found = false;
        for (auto& e : g_clHeapVtables) {
            if (e.first == clAddr) {
                found = true;
                if (e.second == vt) return;
                oldVt = e.second;
                e.second = vt;
                break;
            }
        }
        if (!found) g_clHeapVtables.emplace_back(clAddr, vt);
    }
    if (oldVt != 0 && IsPrivateClVtable(reinterpret_cast<void*>(oldVt)) == false) {
        // Note: oldVt is a previous heap vtable (non-private) by construction.
        try {
            UnregisterClVtable(reinterpret_cast<void*>(oldVt));
        } catch (...) {
        }
    }
}

void CleanupClHeapVtable(void* cl) {
    if (!cl) return;
    const uintptr_t clAddr = reinterpret_cast<uintptr_t>(cl);
    uintptr_t oldVt = 0;
    {
        std::lock_guard<std::mutex> lk(g_clVtMu);
        for (auto it = g_clHeapVtables.begin(); it != g_clHeapVtables.end(); ++it) {
            if (it->first == clAddr) {
                oldVt = it->second;
                g_clHeapVtables.erase(it);
                break;
            }
        }
    }
    if (oldVt != 0) {
        try {
            UnregisterClVtable(reinterpret_cast<void*>(oldVt));
        } catch (...) {
        }
    }
}

void HookDevice(void* obj);
void HookPipelineLibrary(void* obj);
void HookFactory(void* obj);
void HookSdkConfig(void* obj);
void HookCommandList(void* obj);
bool ClCoreHooksInstalled(void* cl);
HRESULT STDMETHODCALLTYPE Hk_ClQueryInterface(IUnknown* self, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE Hk_DevQueryInterface(IUnknown* self, REFIID riid, void** ppv);
void EnsureCommandListHooked(void* obj);
bool TraceClEnabled() noexcept;
void EmitClTrace(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type, bool hasList6,
                 bool hasList7, bool hooked) noexcept;
void EmitClTraceSample(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type) noexcept;
D3D12_COMMAND_LIST_TYPE ClGetTypeSafe(void* cl) noexcept;

// Hotfix v0.10.5: cache de EmuClOps por (cl, vtable actual) e invalidacion.
mh::emu::EmuClOps GetClOpsCached(ID3D12GraphicsCommandList* self);
void InvalidateClOps(const void* cl) noexcept;

// Valida pDesc/pArgumentDescs con tope 64 argumentos sin leer punteros
// invalidos (paridad Rust desc_has_dispatch_mesh).
bool DescHasDispatchMesh(const D3D12_COMMAND_SIGNATURE_DESC* desc) noexcept {
    constexpr UINT kMaxCommandSignatureArgs = 64;
    if (!desc || !desc->pArgumentDescs || desc->NumArgumentDescs == 0 ||
        desc->NumArgumentDescs > kMaxCommandSignatureArgs) {
        return false;
    }
    for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
        if (desc->pArgumentDescs[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Hito 10 (v0.10.1): hooks de IUnknown::Release (recursos y command lists).
// Solo se limpia el estado del proxy cuando el contador devuelto llega a 0;
// los Release temporales de QueryInterface (contador > 0) son passthrough.
// ---------------------------------------------------------------------------
ULONG STDMETHODCALLTYPE Hk_ResRelease(IUnknown* self) {
    auto o = ORIG(t_resRelease, self, decltype(&Hk_ResRelease));
    if (!o) return 0;
    const ULONG r = o(self);
    if (r == 0) {
        try {
            mh::emu::UnregisterTrackedBuffer(reinterpret_cast<uintptr_t>(self));
        } catch (...) {
        }
    }
    return r;
}

void HookResourceRelease(void* obj) {
    if (!obj) return;
    try {
        pin_self();
        HookSlot(t_resRelease, obj, kUnknownRelease, (void*)&Hk_ResRelease);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// Hooks de device
// ---------------------------------------------------------------------------
// Hito 10 (v0.10.2, paridad Rust): los hooks legacy CreateGraphicsPipelineState/
// CreateComputePipelineState y PipelineLibrary::LoadGraphics/ComputePipeline son
// passthrough puro (sin logging ni JSON en logs/failed). El proxy solo emula
// streams con MS; el resto se reenvia intacto al driver.

HRESULT STDMETHODCALLTYPE Hk_DevCreateComputePipelineState(ID3D12Device* self,
                                                           const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
                                                           REFIID riid, void** ppPipelineState);
HRESULT STDMETHODCALLTYPE Hk_DevCreatePipelineState(ID3D12Device2* self, const D3D12_PIPELINE_STATE_STREAM_DESC* pDesc,
                                                    REFIID riid, void** ppPipelineState);
HRESULT STDMETHODCALLTYPE Hk_DevCreateCommittedResource(ID3D12Device* self, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                                        D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                                        D3D12_RESOURCE_STATES InitialResourceState,
                                                        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                                        REFIID riidResource, void** ppvResource);
HRESULT STDMETHODCALLTYPE Hk_DevCreateRootSignature(ID3D12Device* self, UINT nodeMask,
                                                    const void* pBlobWithRootSignature, SIZE_T blobLengthInBytes,
                                                    REFIID riid, void** ppvRootSignature);
HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandSignature(ID3D12Device* self,
                                                       const D3D12_COMMAND_SIGNATURE_DESC* pDesc,
                                                       ID3D12RootSignature* pRootSignature, REFIID riid,
                                                       void** ppvCommandSignature);

// El SDK 10.0.26100 no define D3D12_FEATURE_MESH_SHADER_TIER (el tier se
// consulta por D3D12_FEATURE_D3D12_OPTIONS7); se soporta tambien el valor
// historico/sentinela si un runtime lo usa.
#ifndef D3D12_FEATURE_MESH_SHADER_TIER
constexpr D3D12_FEATURE kFeatureMeshShaderTier = static_cast<D3D12_FEATURE>(0x4D534854u);
#else
constexpr D3D12_FEATURE kFeatureMeshShaderTier = D3D12_FEATURE_MESH_SHADER_TIER;
#endif

// ---------------------------------------------------------------------------
// Feature support (Hito 3): spoof de mesh shaders/feature level + deteccion
// de native 16-bit ops por dispositivo.
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Hk_DevCheckFeatureSupport(ID3D12Device* self, D3D12_FEATURE f, void* data, UINT size) {
    auto o = ORIG(t_devCheckFeatureSupport, self, decltype(&Hk_DevCheckFeatureSupport));
    if (!o) return E_FAIL;
    HRESULT hr = o(self, f, data, size);
    try {
        if (f == kFeatureMeshShaderTier) {
            if (data && size >= sizeof(D3D12_MESH_SHADER_TIER)) {
                auto* tier = static_cast<D3D12_MESH_SHADER_TIER*>(data);
                const int before = SUCCEEDED(hr) ? static_cast<int>(*tier) : -1;
                if (FAILED(hr) || *tier < D3D12_MESH_SHADER_TIER_1) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "CheckFeatureSupport(MESH_SHADER_TIER): %d -> TIER_1 (emulado)",
                             before);
                    mh::DiagLog("info", msg);
                    *tier = D3D12_MESH_SHADER_TIER_1;
                    hr = S_OK;
                }
            }
            return hr;
        }
        switch (f) {
        case D3D12_FEATURE_D3D12_OPTIONS7:
            if (data && size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7)) {
                auto* o7 = static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS7*>(data);
                if (FAILED(hr)) {
                    memset(data, 0, size);
                    o7->MeshShaderTier = D3D12_MESH_SHADER_TIER_1;
                    hr = S_OK;
                    mh::DiagLog("info", "CheckFeatureSupport(OPTIONS7): fallo real; zero-init MeshShaderTier=TIER_1");
                } else if (o7->MeshShaderTier != D3D12_MESH_SHADER_TIER_1) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "CheckFeatureSupport(OPTIONS7): MeshShaderTier %d -> TIER_1 (emulado)",
                             static_cast<int>(o7->MeshShaderTier));
                    mh::DiagLog("info", msg);
                    o7->MeshShaderTier = D3D12_MESH_SHADER_TIER_1;
                }
            }
            break;
        case D3D12_FEATURE_SHADER_MODEL:
            if (data && size >= sizeof(D3D12_FEATURE_DATA_SHADER_MODEL)) {
                auto* sm = static_cast<D3D12_FEATURE_DATA_SHADER_MODEL*>(data);
                if (FAILED(hr) || sm->HighestShaderModel < D3D_SHADER_MODEL_6_5) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "CheckFeatureSupport(SHADER_MODEL): %x -> 6_5",
                             static_cast<unsigned>(sm->HighestShaderModel));
                    mh::DiagLog("info", msg);
                    sm->HighestShaderModel = D3D_SHADER_MODEL_6_5;
                    hr = S_OK;
                }
            }
            break;
        case D3D12_FEATURE_D3D12_OPTIONS4:
            if (data && size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS4)) {
                auto* o4 = static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS4*>(data);
                if (SUCCEEDED(hr)) {
                    const bool supp = o4->Native16BitShaderOpsSupported != FALSE;
                    mh::emu::SetDeviceNative16(self, supp);
                    mh::DiagLog("info", std::string("CheckFeatureSupport(OPTIONS4): Native16BitShaderOpsSupported=") +
                                           (supp ? "1" : "0"));
                }
            }
            break;
        case D3D12_FEATURE_FEATURE_LEVELS:
            if (data && size >= sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS)) {
                auto* fl = static_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS*>(data);
                bool asks122 = false;
                if (fl->pFeatureLevelsRequested && fl->NumFeatureLevels) {
                    for (UINT i = 0; i < fl->NumFeatureLevels; ++i) {
                        if (fl->pFeatureLevelsRequested[i] == D3D_FEATURE_LEVEL_12_2) {
                            asks122 = true;
                            break;
                        }
                    }
                }
                const D3D_FEATURE_LEVEL best =
                    SUCCEEDED(hr) ? fl->MaxSupportedFeatureLevel : static_cast<D3D_FEATURE_LEVEL>(0);
                if (asks122 && best < D3D_FEATURE_LEVEL_12_2) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "CheckFeatureSupport(FEATURE_LEVELS): %x -> 12_2 (emulado)",
                             static_cast<unsigned>(best));
                    mh::DiagLog("info", msg);
                    fl->MaxSupportedFeatureLevel = D3D_FEATURE_LEVEL_12_2;
                    hr = S_OK;
                }
            }
            break;
        default: break;
        }
    } catch (...) {
    }
    return hr;
}

// Callbacks originales para el modulo de emulacion (evitan hooks recursivos).
HRESULT OrigEmuCreateComputePso(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid,
                                void** out) {
    auto o = ORIG(t_devCreateComputePipelineState, dev, decltype(&Hk_DevCreateComputePipelineState));
    return o ? o(dev, d, riid, out) : E_FAIL;
}
HRESULT OrigEmuCreateGfxPso(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID riid, void** out) {
    auto o = ORIG(t_devCreatePipelineState, dev, decltype(&Hk_DevCreatePipelineState));
    return o ? o(dev, d, riid, out) : E_FAIL;
}
HRESULT OrigEmuCreateRootSignature(ID3D12Device* dev, UINT nodeMask, const void* blob, SIZE_T len, REFIID riid,
                                   void** out) {
    auto o = ORIG(t_devCreateRootSignature, dev, decltype(&Hk_DevCreateRootSignature));
    return o ? o(dev, nodeMask, blob, len, riid, out) : E_FAIL;
}
HRESULT OrigEmuCreateBuffer(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
                            D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
    auto o = ORIG(t_devCreateCommittedResource, dev, decltype(&Hk_DevCreateCommittedResource));
    if (!o) return E_FAIL;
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
    return o(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(out));
}
HRESULT OrigEmuCreateCommandSignature(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                      ID3D12RootSignature* rootSig, REFIID riid, void** out) {
    auto o = ORIG(t_devCreateCommandSignature, dev, decltype(&Hk_DevCreateCommandSignature));
    return o ? o(dev, desc, rootSig, riid, out) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateGraphicsPipelineState(ID3D12Device* self,
                                                            const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
                                                            REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_devCreateGraphicsPipelineState, self, decltype(&Hk_DevCreateGraphicsPipelineState));
    if (!o) return E_FAIL;
    return o(self, pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateComputePipelineState(ID3D12Device* self,
                                                           const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
                                                           REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_devCreateComputePipelineState, self, decltype(&Hk_DevCreateComputePipelineState));
    if (!o) return E_FAIL;
    return o(self, pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE Hk_DevCreatePipelineState(ID3D12Device2* self, const D3D12_PIPELINE_STATE_STREAM_DESC* pDesc,
                                                    REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_devCreatePipelineState, self, decltype(&Hk_DevCreatePipelineState));
    if (!o) return E_FAIL;
    try {
        mh::StreamView sv(pDesc);
        if (sv.ok && sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) != nullptr) {
            mh::emu::EmuDeviceOps eops;
            eops.createComputePso = &OrigEmuCreateComputePso;
            eops.createGfxPso = &OrigEmuCreateGfxPso;
            eops.createBuffer = &OrigEmuCreateBuffer;
            eops.createRootSignature = &OrigEmuCreateRootSignature;
            eops.createCommandSignature = &OrigEmuCreateCommandSignature;
            return mh::emu::HandleCreateMeshPipelineState(self, sv, pDesc, riid, ppPipelineState, eops);
        }
    } catch (...) {
    }
    const HRESULT hr = o(self, pDesc, riid, ppPipelineState);
    // M1: no leer *ppPipelineState si FAILED(hr); en fallo se pasa nullptr y
    // los datos validos del desc para diagnosticar.
    if (FAILED(hr)) {
        mh::emu::LogDriverPsoFailure("create_pipeline_state", "live", hr, self, std::string());
    }
    void* pso = (SUCCEEDED(hr) && ppPipelineState) ? *ppPipelineState : nullptr;
    mh::track::OnPsoCreated(pso, pDesc, hr);
    return hr;
}

// ---------------------------------------------------------------------------
// Hito 6.1: Hooks seguros de ID3D12Device1::CreatePipelineLibrary e
// ID3D12PipelineLibrary / ID3D12PipelineLibrary1.
// Evitan que juegos que usan Pipeline Libraries puenteen la emulacion de Mesh
// Shaders o contaminen el blob serializado con PSOs stand-in.
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Hk_PlStorePipeline(ID3D12PipelineLibrary* self, LPCWSTR pName,
                                             ID3D12PipelineState* pPipeline) {
    auto o = ORIG(t_plStorePipeline, self, decltype(&Hk_PlStorePipeline));
    if (!o) return E_FAIL;
    if (pPipeline && mh::emu::IsEmuPso(pPipeline)) {
        static std::atomic<uint64_t> skipCount{0};
        const uint64_t n = skipCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            mh::DiagLog("info", "PipelineLibrary::StorePipeline omitido para PSO emulado (stand-in), total=" +
                                    std::to_string(n));
        }
        return S_OK;
    }
    return o(self, pName, pPipeline);
}

HRESULT STDMETHODCALLTYPE Hk_PlLoadGraphicsPipeline(ID3D12PipelineLibrary* self, LPCWSTR pName,
                                                    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
                                                    REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_plLoadGraphicsPipeline, self, decltype(&Hk_PlLoadGraphicsPipeline));
    if (!o) return E_FAIL;
    return o(self, pName, pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE Hk_PlLoadComputePipeline(ID3D12PipelineLibrary* self, LPCWSTR pName,
                                                   const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
                                                   REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_plLoadComputePipeline, self, decltype(&Hk_PlLoadComputePipeline));
    if (!o) return E_FAIL;
    return o(self, pName, pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE Hk_PlLoadPipeline(ID3D12PipelineLibrary1* self, LPCWSTR pName,
                                            const D3D12_PIPELINE_STATE_STREAM_DESC* pDesc,
                                            REFIID riid, void** ppPipelineState) {
    auto o = ORIG(t_plLoadPipeline, self, decltype(&Hk_PlLoadPipeline));
    if (!o) return E_FAIL;
    try {
        mh::StreamView sv(pDesc);
        if (sv.ok && sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) != nullptr) {
            ID3D12Device2* dev2 = nullptr;
            if (FAILED(self->GetDevice(IID_PPV_ARGS(&dev2))) || !dev2) {
                if (dev2) dev2->Release();
                mh::DiagLog("warn", "PipelineLibrary1::LoadPipeline(MS): GetDevice(ID3D12Device2) fallo");
                return E_INVALIDARG;
            }
            mh::emu::EmuDeviceOps eops;
            eops.createComputePso = &OrigEmuCreateComputePso;
            eops.createGfxPso = &OrigEmuCreateGfxPso;
            eops.createBuffer = &OrigEmuCreateBuffer;
            eops.createRootSignature = &OrigEmuCreateRootSignature;
            eops.createCommandSignature = &OrigEmuCreateCommandSignature;
            const HRESULT hr =
                mh::emu::HandleCreateMeshPipelineState(dev2, sv, pDesc, riid, ppPipelineState, eops);
            dev2->Release();
            return hr;
        }
    } catch (...) {
        return E_FAIL;
    }
    const HRESULT hr = o(self, pName, pDesc, riid, ppPipelineState);
    void* pso = (SUCCEEDED(hr) && ppPipelineState) ? *ppPipelineState : nullptr;
    mh::track::OnPsoCreated(pso, pDesc, hr);
    return hr;
}

void HookPipelineLibrary(void* obj) {
    if (!obj) return;
    try {
        ID3D12PipelineLibrary* pl = nullptr;
        if (SUCCEEDED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&pl))) && pl) {
            HookSlot(t_plStorePipeline, pl, kPlStorePipeline, (void*)&Hk_PlStorePipeline);
            HookSlot(t_plLoadGraphicsPipeline, pl, kPlLoadGraphicsPipeline, (void*)&Hk_PlLoadGraphicsPipeline);
            HookSlot(t_plLoadComputePipeline, pl, kPlLoadComputePipeline, (void*)&Hk_PlLoadComputePipeline);
            pl->Release();
        }
        ID3D12PipelineLibrary1* pl1 = nullptr;
        if (SUCCEEDED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&pl1))) && pl1) {
            HookSlot(t_plLoadPipeline, pl1, kPlLoadPipeline, (void*)&Hk_PlLoadPipeline);
            pl1->Release();
        }
    } catch (...) {
    }
}

HRESULT STDMETHODCALLTYPE Hk_DevCreatePipelineLibrary(ID3D12Device1* self, const void* pLibraryBlob,
                                                      SIZE_T BlobLength, REFIID riid,
                                                      void** ppPipelineLibrary) {
    auto o = ORIG(t_devCreatePipelineLibrary, self, decltype(&Hk_DevCreatePipelineLibrary));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pLibraryBlob, BlobLength, riid, ppPipelineLibrary);
    if (SUCCEEDED(hr) && ppPipelineLibrary && *ppPipelineLibrary) {
        HookPipelineLibrary(*ppPipelineLibrary);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateRootSignature(ID3D12Device* self, UINT nodeMask,
                                                    const void* pBlobWithRootSignature, SIZE_T blobLengthInBytes,
                                                    REFIID riid, void** ppvRootSignature) {
    auto o = ORIG(t_devCreateRootSignature, self, decltype(&Hk_DevCreateRootSignature));
    if (!o) return E_FAIL;
    // REGLA DE ORO (v0.10.2): siempre crear primero la root signature original
    // del juego con los argumentos exactos del llamante.
    const HRESULT origHr =
        o(self, nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);

    const bool haveBlob = pBlobWithRootSignature && blobLengthInBytes > 0;
    HRESULT hr = origHr;
    void* rsHost = nullptr;

    if (SUCCEEDED(hr)) {
        if (ppvRootSignature) rsHost = *ppvRootSignature;
        if (!rsHost) return hr;
    } else {
        // El driver rechazo el blob original (p.ej. GPU sin MESH). Reintenter
        // UNA vez con el blob saneado para el host, conservando los bytes
        // originales para el registro/identidad de emulacion.
        if (!(origHr < 0 && haveBlob)) return origHr;
        std::vector<uint8_t> hostBlob;
        bool builtHost = false;
        try {
            builtHost = mh::emu::BuildHostRootSignatureBlob(pBlobWithRootSignature, blobLengthInBytes, hostBlob);
        } catch (...) {
            builtHost = false;
        }
        if (!builtHost || hostBlob.empty()) return origHr;
        const HRESULT retryHr =
            o(self, nodeMask, hostBlob.data(), hostBlob.size(), riid, ppvRootSignature);
        if (FAILED(retryHr) || !ppvRootSignature) return origHr;
        rsHost = *ppvRootSignature;
        if (!rsHost) return origHr;
        hr = retryHr;
    }

    mh::emu::RootSigRewrite rw;
    bool rewrite = false;
    if (haveBlob) {
        try {
            rewrite = mh::emu::BuildRootSignatureVariants(pBlobWithRootSignature, blobLengthInBytes, rw,
                                                           /*requireMeshVisibility=*/false);
        } catch (...) {
            rewrite = false;
            rw = mh::emu::RootSigRewrite{};
        }
    }

    const bool planGfx = rewrite && rw.rewriteGfx && !rw.gfxBlob.empty();
    const bool planCompute = planGfx && !rw.computeBlob.empty();
    const mh::emu::RootSigRewrite defaultRw;
    const mh::emu::RootSigRewrite& rwUsed = planGfx ? rw : defaultRw;

    ID3D12RootSignature* gfxAux = nullptr;
    ID3D12RootSignature* computeAux = nullptr;
    bool transferred = false;
    try {
        if (planGfx) {
            // Auxiliares con IID_ID3D12RootSignature, nunca con el riid del
            // llamante ni tocando *ppvRootSignature.
            const HRESULT ghr =
                o(self, nodeMask, rwUsed.gfxBlob.data(), rwUsed.gfxBlob.size(), IID_PPV_ARGS(&gfxAux));
            if (FAILED(ghr) || !gfxAux) {
                if (gfxAux) {
                    gfxAux->Release();
                    gfxAux = nullptr;
                }
            }
            if (planCompute) {
                const HRESULT chr = o(self, nodeMask, rwUsed.computeBlob.data(), rwUsed.computeBlob.size(),
                                      IID_PPV_ARGS(&computeAux));
                if (FAILED(chr) || !computeAux) {
                    if (computeAux) {
                        computeAux->Release();
                        computeAux = nullptr;
                    }
                }
            }
        }
        // RegisterRootSignatureExt adopta una ref de cada aux (o null) y registra
        // rsHost con variantes deshabilitadas si falta alguno.
        transferred = true;
        mh::emu::RegisterRootSignatureExt(rsHost, nodeMask, pBlobWithRootSignature, blobLengthInBytes, rwUsed,
                                          gfxAux, computeAux);
        gfxAux = nullptr;
        computeAux = nullptr;
    } catch (...) {
    }
    if (!transferred) {
        if (gfxAux) gfxAux->Release();
        if (computeAux) computeAux->Release();
    }

    if (SUCCEEDED(hr) && rsHost) {
        try {
            // Identidad canonica: si el juego paso un CSO con root signature
            // embebida, el hash de captura debe coincidir con el que usa emu y
            // mesh_warmer (blob serializado de root signature, no el CSO entero).
            std::vector<uint8_t> canonical;
            if (mh::emu::CanonicalizeRootSignature(pBlobWithRootSignature, blobLengthInBytes, canonical) &&
                !canonical.empty()) {
                mh::track::OnRootSignatureCreated(rsHost, canonical.data(), canonical.size());
            } else {
                mh::track::OnRootSignatureCreated(rsHost, pBlobWithRootSignature, blobLengthInBytes);
            }
        } catch (...) {
            try {
                mh::track::OnRootSignatureCreated(rsHost, pBlobWithRootSignature, blobLengthInBytes);
            } catch (...) {
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandSignature(ID3D12Device* self,
                                                       const D3D12_COMMAND_SIGNATURE_DESC* pDesc,
                                                       ID3D12RootSignature* pRootSignature, REFIID riid,
                                                       void** ppvCommandSignature) {
    auto o = ORIG(t_devCreateCommandSignature, self, decltype(&Hk_DevCreateCommandSignature));
    if (!o) return E_FAIL;
    const bool hasMesh = DescHasDispatchMesh(pDesc);
    HRESULT hr = o(self, pDesc, pRootSignature, riid, ppvCommandSignature);
    if (hasMesh && FAILED(hr)) {
        // El runtime puede rechazar DISPATCH_MESH en GPUs sin mesh shaders; la
        // firma solo se usa como clave (ExecuteIndirect mesh se emula/salta),
        // asi que se reintenta UNA vez con una stand-in DISPATCH con el mismo
        // layout/stride/root signature (patron Rust v0.10.6).
        try {
            std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args(pDesc->pArgumentDescs,
                                                           pDesc->pArgumentDescs + pDesc->NumArgumentDescs);
            for (auto& a : args) {
                if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)
                    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            }
            D3D12_COMMAND_SIGNATURE_DESC d2 = *pDesc;
            d2.pArgumentDescs = args.data();
            const HRESULT hr2 = o(self, &d2, pRootSignature, riid, ppvCommandSignature);
            char msg[192];
            snprintf(msg, sizeof msg,
                     "emu: CreateCommandSignature(DISPATCH_MESH) rechazado hr=0x%08x; stand-in DISPATCH -> 0x%08x",
                     (unsigned)hr, (unsigned)hr2);
            mh::DiagLog("warn", msg);
            if (SUCCEEDED(hr2)) hr = hr2;
        } catch (...) {
        }
    }
    // M1: nunca leer *ppvCommandSignature en fallo; registrar como mesh solo si
    // has_mesh && SUCCEEDED(hr).
    void* sig = (SUCCEEDED(hr) && ppvCommandSignature) ? *ppvCommandSignature : nullptr;
    try {
        // Hito 6: registrar layout completo + pRootSignature (tambien cuando la
        // firma original se sustituyo por el stand-in DISPATCH).
        mh::emu::RegisterCommandSignature(sig, pDesc, pRootSignature, hasMesh && SUCCEEDED(hr));
    } catch (...) {
    }
    mh::track::OnCommandSignatureCreated(sig, pDesc, hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandList(ID3D12Device* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                  ID3D12CommandAllocator* pCommandAllocator,
                                                  ID3D12PipelineState* pInitialState, REFIID riid,
                                                  void** ppCommandList) {
    auto o = ORIG(t_devCreateCommandList, self, decltype(&Hk_DevCreateCommandList));
    if (!o) return E_FAIL;
    // Hito 8A/v0.10.2: nunca pasar un PSO emulado/stand-in al driver D3D12 real.
    const bool initIsEmu = pInitialState && mh::emu::IsEmuPso(pInitialState);
    auto* realInit = static_cast<ID3D12PipelineState*>(
        mh::emu::SanitizeInitialPsoForDriver(pInitialState, initIsEmu));
    const HRESULT hr = o(self, nodeMask, type, pCommandAllocator, realInit, riid, ppCommandList);
    if (SUCCEEDED(hr) && ppCommandList && *ppCommandList) {
        const bool trace = TraceClEnabled();
        const uintptr_t beforeVt =
            trace ? reinterpret_cast<uintptr_t>(VtablePtrOf(*ppCommandList)) : 0u;
        // Todos los tipos se ofrecen a HookCommandList; decide capacidades por QI.
        HookCommandList(*ppCommandList);
        InvalidateClOps(*ppCommandList);
        RecordClHeapVtable(*ppCommandList, VtablePtrOf(*ppCommandList));
        mh::track::OnCmdReset(*ppCommandList, pInitialState);
        if (trace) {
            EmitClTraceSample("create_command_list", *ppCommandList, beforeVt,
                              reinterpret_cast<uintptr_t>(VtablePtrOf(*ppCommandList)),
                              static_cast<uint32_t>(type));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandList1(ID3D12Device4* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                   D3D12_COMMAND_LIST_FLAGS flags, REFIID riid,
                                                   void** ppCommandList) {
    auto o = ORIG(t_devCreateCommandList1, self, decltype(&Hk_DevCreateCommandList1));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, nodeMask, type, flags, riid, ppCommandList);
    if (SUCCEEDED(hr) && ppCommandList && *ppCommandList) {
        const bool trace = TraceClEnabled();
        const uintptr_t beforeVt =
            trace ? reinterpret_cast<uintptr_t>(VtablePtrOf(*ppCommandList)) : 0u;
        // Todos los tipos se ofrecen a HookCommandList; decide capacidades por QI.
        HookCommandList(*ppCommandList);
        InvalidateClOps(*ppCommandList);
        RecordClHeapVtable(*ppCommandList, VtablePtrOf(*ppCommandList));
        mh::track::OnCmdReset(*ppCommandList, nullptr);
        if (trace) {
            EmitClTraceSample("create_command_list1", *ppCommandList, beforeVt,
                              reinterpret_cast<uintptr_t>(VtablePtrOf(*ppCommandList)),
                              static_cast<uint32_t>(type));
        }
    }
    return hr;
}

// Hito 9 (Hito 6 Rust): registra buffers para el bus de invalidacion del
// TopologyCache (VA + tamano + heap; permite detectar CBVs en UPLOAD).
void TrackBufferForTopo(ID3D12Resource* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap) {
    if (!res || !desc) return;
    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc->Width == 0) return;
    const D3D12_GPU_VIRTUAL_ADDRESS va = res->GetGPUVirtualAddress();
    mh::emu::RegisterTrackedBuffer(reinterpret_cast<uintptr_t>(res), static_cast<uint64_t>(va),
                                   static_cast<uint64_t>(desc->Width), heap == D3D12_HEAP_TYPE_UPLOAD);
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommittedResource(ID3D12Device* self, const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                                        D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                                        D3D12_RESOURCE_STATES InitialResourceState,
                                                        const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                                        REFIID riidResource, void** ppvResource) {
    auto o = ORIG(t_devCreateCommittedResource, self, decltype(&Hk_DevCreateCommittedResource));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pHeapProperties, HeapFlags, pDesc, InitialResourceState, pOptimizedClearValue,
                         riidResource, ppvResource);
    if (SUCCEEDED(hr) && ppvResource && *ppvResource) {
        ID3D12Resource* res = nullptr;
        if (SUCCEEDED(((IUnknown*)*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            const D3D12_HEAP_TYPE heap =
                pHeapProperties ? pHeapProperties->Type : D3D12_HEAP_TYPE_DEFAULT;
            mh::track::OnResourceCreated(res, pDesc, heap);
            try {
                TrackBufferForTopo(res, pDesc, heap);
            } catch (...) {
            }
            res->Release();
        }
        HookResourceRelease(*ppvResource);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreatePlacedResource(ID3D12Device* self, ID3D12Heap* pHeap, UINT64 HeapOffset,
                                                     const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState,
                                                     const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid,
                                                     void** ppvResource) {
    auto o = ORIG(t_devCreatePlacedResource, self, decltype(&Hk_DevCreatePlacedResource));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    if (SUCCEEDED(hr) && ppvResource && *ppvResource) {
        ID3D12Resource* res = nullptr;
        if (SUCCEEDED(((IUnknown*)*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
            if (pHeap) {
                const D3D12_HEAP_DESC hd = pHeap->GetDesc();
                heapType = hd.Properties.Type;
            }
            mh::track::OnResourceCreated(res, pDesc, heapType);
            try {
                TrackBufferForTopo(res, pDesc, heapType);
            } catch (...) {
            }
            res->Release();
        }
        HookResourceRelease(*ppvResource);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateReservedResource(ID3D12Device* self, const D3D12_RESOURCE_DESC* pDesc,
                                                       D3D12_RESOURCE_STATES InitialState,
                                                       const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid,
                                                       void** ppvResource) {
    auto o = ORIG(t_devCreateReservedResource, self, decltype(&Hk_DevCreateReservedResource));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    if (SUCCEEDED(hr) && ppvResource && *ppvResource) {
        ID3D12Resource* res = nullptr;
        if (SUCCEEDED(((IUnknown*)*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            mh::track::OnResourceCreated(res, pDesc, D3D12_HEAP_TYPE_DEFAULT);
            res->Release();
        }
        HookResourceRelease(*ppvResource);
    }
    return hr;
}

// Helper de tracking para las variantes *1/*2 (B9). Nunca propaga excepciones.
void TrackResourceOut(void** ppvResource, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap,
                      bool trackTopo = true) {
    try {
        if (!ppvResource || !*ppvResource) return;
        ID3D12Resource* res = nullptr;
        if (SUCCEEDED(((IUnknown*)*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            mh::track::OnResourceCreated(res, desc, heap);
            if (trackTopo) {
                try {
                    TrackBufferForTopo(res, desc, heap);
                } catch (...) {
                }
            }
            res->Release();
        }
        HookResourceRelease(*ppvResource);
    } catch (...) {
    }
}

D3D12_RESOURCE_DESC DescFromDesc1(const D3D12_RESOURCE_DESC1& d1) {
    static_assert(sizeof(D3D12_RESOURCE_DESC) <= sizeof(D3D12_RESOURCE_DESC1),
                  "D3D12_RESOURCE_DESC debe ser prefijo de D3D12_RESOURCE_DESC1");
    D3D12_RESOURCE_DESC d{};
    std::memcpy(&d, &d1, sizeof d);
    return d;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommittedResource1(ID3D12Device4* self,
                                                         const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                                         D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc,
                                                         D3D12_RESOURCE_STATES InitialResourceState,
                                                         const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                                         ID3D12ProtectedResourceSession* pProtectedSession,
                                                         REFIID riidResource, void** ppvResource) {
    auto o = ORIG(t_devCreateCommittedResource1, self, decltype(&Hk_DevCreateCommittedResource1));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pHeapProperties, HeapFlags, pDesc, InitialResourceState, pOptimizedClearValue,
                         pProtectedSession, riidResource, ppvResource);
    if (SUCCEEDED(hr)) {
        TrackResourceOut(ppvResource, pDesc,
                         pHeapProperties ? pHeapProperties->Type : D3D12_HEAP_TYPE_DEFAULT);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommittedResource2(ID3D12Device8* self,
                                                         const D3D12_HEAP_PROPERTIES* pHeapProperties,
                                                         D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1* pDesc,
                                                         D3D12_RESOURCE_STATES InitialResourceState,
                                                         const D3D12_CLEAR_VALUE* pOptimizedClearValue,
                                                         ID3D12ProtectedResourceSession* pProtectedSession,
                                                         REFIID riidResource, void** ppvResource) {
    auto o = ORIG(t_devCreateCommittedResource2, self, decltype(&Hk_DevCreateCommittedResource2));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pHeapProperties, HeapFlags, pDesc, InitialResourceState, pOptimizedClearValue,
                         pProtectedSession, riidResource, ppvResource);
    if (SUCCEEDED(hr) && pDesc) {
        const D3D12_RESOURCE_DESC d = DescFromDesc1(*pDesc);
        TrackResourceOut(ppvResource, &d, pHeapProperties ? pHeapProperties->Type : D3D12_HEAP_TYPE_DEFAULT);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreatePlacedResource1(ID3D12Device8* self, ID3D12Heap* pHeap, UINT64 HeapOffset,
                                                      const D3D12_RESOURCE_DESC1* pDesc,
                                                      D3D12_RESOURCE_STATES InitialState,
                                                      const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid,
                                                      void** ppvResource) {
    auto o = ORIG(t_devCreatePlacedResource1, self, decltype(&Hk_DevCreatePlacedResource1));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
    if (SUCCEEDED(hr) && pDesc) {
        D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
        if (pHeap) {
            try {
                const D3D12_HEAP_DESC hd = pHeap->GetDesc();
                heapType = hd.Properties.Type;
            } catch (...) {
            }
        }
        const D3D12_RESOURCE_DESC d = DescFromDesc1(*pDesc);
        // Hito 10 (v0.10.1): hardening intencional; placed resources tambien se
        // registran en el bus de invalidacion del TopologyCache.
        TrackResourceOut(ppvResource, &d, heapType, true);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateDescriptorHeap(ID3D12Device* self, const D3D12_DESCRIPTOR_HEAP_DESC* pDesc,
                                                     REFIID riid, void** ppvHeap) {
    auto o = ORIG(t_devCreateDescriptorHeap, self, decltype(&Hk_DevCreateDescriptorHeap));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pDesc, riid, ppvHeap);
    if (SUCCEEDED(hr) && ppvHeap && *ppvHeap) {
        ID3D12DescriptorHeap* heap = nullptr;
        if (SUCCEEDED(((IUnknown*)*ppvHeap)->QueryInterface(IID_PPV_ARGS(&heap))) && heap) {
            mh::track::OnDescriptorHeapCreated(self, heap, pDesc);
            heap->Release();
        }
    }
    return hr;
}

void STDMETHODCALLTYPE Hk_DevCreateConstantBufferView(ID3D12Device* self,
                                                      const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
    mh::emu::NotifyDescriptorMutated();
    auto o = ORIG(t_devCreateConstantBufferView, self, decltype(&Hk_DevCreateConstantBufferView));
    if (!o) return;
    o(self, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE Hk_DevCreateShaderResourceView(ID3D12Device* self, ID3D12Resource* pResource,
                                                      const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
    mh::emu::NotifyDescriptorMutated();
    auto o = ORIG(t_devCreateShaderResourceView, self, decltype(&Hk_DevCreateShaderResourceView));
    if (!o) return;
    o(self, pResource, pDesc, DestDescriptor);
    mh::track::OnSrvCreated(pResource, pDesc, DestDescriptor, pDesc != nullptr);
}

void STDMETHODCALLTYPE Hk_DevCreateUnorderedAccessView(ID3D12Device* self, ID3D12Resource* pResource,
                                                       ID3D12Resource* pCounterResource,
                                                       const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
    mh::emu::NotifyDescriptorMutated();
    auto o = ORIG(t_devCreateUnorderedAccessView, self, decltype(&Hk_DevCreateUnorderedAccessView));
    if (!o) return;
    o(self, pResource, pCounterResource, pDesc, DestDescriptor);
    mh::track::OnUavCreated(pResource, pDesc, DestDescriptor, pDesc != nullptr);
}

// ---------------------------------------------------------------------------
// Hooks de command list (passthrough + captura de estado + Barrier Fusion)
// ---------------------------------------------------------------------------
inline void MaybeFlushPending(ID3D12GraphicsCommandList* self) {
    if (mh::track::AnyPendingDispatches()) {
        mh::emu::FlushPendingDispatches(self, GetClOpsCached(self));
    }
}

// Hotfix v0.10.6 (paridad Rust v0.10.7): restaura el estado del host cuando
// la emulacion dejo dirty compute y/o graphics antes de trackear/reenviar.
inline void RestoreHostStateIfEmuActive(ID3D12GraphicsCommandList* self, bool graphics, bool compute) {
    if (!self || !mh::track::AnyEmuActive()) return;
    const mh::emu::EmuClOps ops = GetClOpsCached(self);
    if (compute) mh::emu::RestoreHostComputeStateIfDirty(self, ops);
    if (graphics) mh::emu::RestoreHostGraphicsStateIfDirty(self, ops);
}

inline void TraceHostRoot(bool graphics, UINT idx, const char* kind, ID3D12GraphicsCommandList* cl) {
    if (mh::emu::TraceRootsEnabled()) {
        mh::emu::TraceHostRootParam(graphics, idx, kind, reinterpret_cast<uintptr_t>(cl));
    }
}

inline void TraceHostRootSignature(ID3D12GraphicsCommandList* cl, bool graphics, ID3D12RootSignature* rs) {
    if (mh::emu::TraceRootsEnabled()) {
        mh::emu::TraceClRsEvent(reinterpret_cast<uintptr_t>(cl), graphics ? "host_gfx_rs" : "host_cs_rs",
                                graphics, reinterpret_cast<uintptr_t>(rs));
    }
}

HRESULT STDMETHODCALLTYPE Hk_ClClose(ID3D12GraphicsCommandList* self) {
    MaybeFlushPending(self);
    RestoreHostStateIfEmuActive(self, true, true);
    const bool trace = TraceClEnabled();
    const uintptr_t beforeVt = trace ? reinterpret_cast<uintptr_t>(VtablePtrOf(self)) : 0u;
    auto o = ORIG(t_clClose, self, decltype(&Hk_ClClose));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self);
    InvalidateClOps(self);
    if (SUCCEEDED(hr)) mh::track::OnCmdClose(self);
    // D3D12Core puede cambiar la vtable en OPEN -> CLOSED: re-hook inmediato.
    HookCommandList(self);
    RecordClHeapVtable(self, VtablePtrOf(self));
    if (trace) {
        const uintptr_t afterVt = reinterpret_cast<uintptr_t>(VtablePtrOf(self));
        if (beforeVt != afterVt) {
            EmitClTraceSample("close_vtable_change", self, beforeVt, afterVt,
                              static_cast<uint32_t>(ClGetTypeSafe(self)));
        }
    }
    return hr;
}

// Hito 10 (v0.10.1): limpieza de estado al destruir una CL sin haberla enviado.
// Solo cuando Release devuelve 0 (los releases temporales de QI no limpian).
ULONG STDMETHODCALLTYPE Hk_ClRelease(IUnknown* self) {
    void* const vt = VtablePtrOf(self);
    auto o = ORIG(t_clRelease, self, decltype(&Hk_ClRelease));
    if (!o) return 0;
    const ULONG r = o(self);
    InvalidateClOps(self);
    if (r == 0) {
        try {
            // Paridad Rust v0.10.6: liberar copia privada y ultima vtable heap;
            // solo desregistrar vt si es heap por instancia (las plantillas de
            // imagen no se parchean in-place y no deben tocarse).
            CleanupPrivateClVtable(self);
            CleanupClHeapVtable(self);
            if (vt != nullptr && !IsImagePage(vt)) UnregisterClVtable(vt);
        } catch (...) {
        }
        try {
            mh::emu::OnClDestroyed(self);
        } catch (...) {
        }
        try {
            mh::track::OnCmdDestroyed(self);
        } catch (...) {
        }
    }
    return r;
}

HRESULT STDMETHODCALLTYPE Hk_ClReset(ID3D12GraphicsCommandList* self, ID3D12CommandAllocator* pAllocator,
                                     ID3D12PipelineState* pInitialState) {
    const bool trace = TraceClEnabled();
    const uintptr_t beforeVt = trace ? reinterpret_cast<uintptr_t>(VtablePtrOf(self)) : 0u;
    auto o = ORIG(t_clReset, self, decltype(&Hk_ClReset));
    if (!o) return E_FAIL;
    // Hito 8A/v0.10.2: nunca pasar un PSO emulado/stand-in al driver D3D12 real.
    const bool initIsEmu = pInitialState && mh::emu::IsEmuPso(pInitialState);
    auto* realInit = static_cast<ID3D12PipelineState*>(
        mh::emu::SanitizeInitialPsoForDriver(pInitialState, initIsEmu));
    const HRESULT hr = o(self, pAllocator, realInit);
    InvalidateClOps(self);
    if (SUCCEEDED(hr)) {
        try {
            mh::emu::OnClReset(self);
        } catch (...) {
        }
        mh::track::OnCmdReset(self, pInitialState);
        // D3D12Core puede cambiar la vtable en CLOSED -> OPEN: re-hook inmediato.
        HookCommandList(self);
        RecordClHeapVtable(self, VtablePtrOf(self));
        if (trace) {
            const uintptr_t afterVt = reinterpret_cast<uintptr_t>(VtablePtrOf(self));
            if (beforeVt != afterVt) {
                EmitClTraceSample("reset_vtable_change", self, beforeVt, afterVt,
                                  static_cast<uint32_t>(ClGetTypeSafe(self)));
            }
        }
    }
    return hr;
}

void STDMETHODCALLTYPE Hk_ClClearState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pInitialState) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clClearState, self, decltype(&Hk_ClClearState));
    if (!o) return;
    // Hito 8A/v0.10.2: nunca pasar un PSO emulado/stand-in al driver D3D12 real.
    const bool initIsEmu = pInitialState && mh::emu::IsEmuPso(pInitialState);
    auto* realInit = static_cast<ID3D12PipelineState*>(
        mh::emu::SanitizeInitialPsoForDriver(pInitialState, initIsEmu));
    o(self, realInit);
    InvalidateClOps(self);
    mh::track::OnCmdClearState(self, pInitialState);
}

void STDMETHODCALLTYPE Hk_ClSetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pPipelineState) {
    const bool isEmu = (pPipelineState != nullptr) && mh::emu::IsEmuPso(pPipelineState);
    if (!isEmu) {
        MaybeFlushPending(self);
        RestoreHostStateIfEmuActive(self, true, true);
    }
    mh::track::OnCmdSetPso(self, pPipelineState);
    if (!mh::emu::ShouldForwardSetPipelineState(isEmu) && g_emuForceForwardSetPso == 0) {
        return;  // PSOs emulados/stand-in nunca se enlazan directamente en GPU.
    }
    auto o = ORIG(t_clSetPipelineState, self, decltype(&Hk_ClSetPipelineState));
    if (!o) return;
    o(self, pPipelineState);
}

// Wrapper usado por EmuClOps::setPipelineState: marca el hilo como emulacion
// interna para que el filtro anterior no bloquee el enlace del PSO gfx real
// cuando el Debug Layer reenvia la llamada a traves de otra vtable hookeada.
void STDMETHODCALLTYPE EmuSetPipelineStateForward(ID3D12GraphicsCommandList* self,
                                                ID3D12PipelineState* pPipelineState) {
    auto o = ORIG(t_clSetPipelineState, self, decltype(&EmuSetPipelineStateForward));
    if (!o) return;
    struct ForceForwardGuard {
        ForceForwardGuard() noexcept { ++g_emuForceForwardSetPso; }
        ~ForceForwardGuard() { --g_emuForceForwardSetPso; }
    } guard;
    o(self, pPipelineState);
}

void STDMETHODCALLTYPE Hk_ClCopyBufferRegion(ID3D12GraphicsCommandList* self, ID3D12Resource* pDstBuffer,
                                             UINT64 DstOffset, ID3D12Resource* pSrcBuffer, UINT64 SrcOffset,
                                             UINT64 NumBytes) {
    MaybeFlushPending(self);
    mh::emu::NotifyResourceMutated(reinterpret_cast<uintptr_t>(pDstBuffer));
    auto o = ORIG(t_clCopyBufferRegion, self, decltype(&Hk_ClCopyBufferRegion));
    if (!o) return;
    o(self, pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
    mh::track::OnCmdWrite(self, pDstBuffer, mh::track::kWkCopyBufferRegion);
}

void STDMETHODCALLTYPE Hk_ClCopyTextureRegion(ID3D12GraphicsCommandList* self,
                                              const D3D12_TEXTURE_COPY_LOCATION* pDst, UINT DstX, UINT DstY, UINT DstZ,
                                              const D3D12_TEXTURE_COPY_LOCATION* pSrc, const D3D12_BOX* pSrcBox) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clCopyTextureRegion, self, decltype(&Hk_ClCopyTextureRegion));
    if (!o) return;
    o(self, pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
    if (pDst && pDst->pResource) mh::track::OnCmdWrite(self, pDst->pResource, mh::track::kWkCopyTextureRegion);
}

void STDMETHODCALLTYPE Hk_ClCopyResource(ID3D12GraphicsCommandList* self, ID3D12Resource* pDstResource,
                                         ID3D12Resource* pSrcResource) {
    MaybeFlushPending(self);
    mh::emu::NotifyResourceMutated(reinterpret_cast<uintptr_t>(pDstResource));
    auto o = ORIG(t_clCopyResource, self, decltype(&Hk_ClCopyResource));
    if (!o) return;
    o(self, pDstResource, pSrcResource);
    mh::track::OnCmdWrite(self, pDstResource, mh::track::kWkCopyResource);
}

void STDMETHODCALLTYPE Hk_ClResolveSubresource(ID3D12GraphicsCommandList* self, ID3D12Resource* pDstResource,
                                               UINT DstSubresource, ID3D12Resource* pSrcResource,
                                               UINT SrcSubresource, DXGI_FORMAT Format) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clResolveSubresource, self, decltype(&Hk_ClResolveSubresource));
    if (!o) return;
    o(self, pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
}

void STDMETHODCALLTYPE Hk_ClRSSetViewports(ID3D12GraphicsCommandList* self, UINT NumViewports,
                                           const D3D12_VIEWPORT* pViewports) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clRSSetViewports, self, decltype(&Hk_ClRSSetViewports));
    if (!o) return;
    o(self, NumViewports, pViewports);
}

void STDMETHODCALLTYPE Hk_ClRSSetScissorRects(ID3D12GraphicsCommandList* self, UINT NumRects,
                                              const D3D12_RECT* pRects) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clRSSetScissorRects, self, decltype(&Hk_ClRSSetScissorRects));
    if (!o) return;
    o(self, NumRects, pRects);
}

void STDMETHODCALLTYPE Hk_ClOMSetBlendFactor(ID3D12GraphicsCommandList* self, const FLOAT BlendFactor[4]) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clOMSetBlendFactor, self, decltype(&Hk_ClOMSetBlendFactor));
    if (!o) return;
    o(self, BlendFactor);
}

void STDMETHODCALLTYPE Hk_ClOMSetStencilRef(ID3D12GraphicsCommandList* self, UINT StencilRef) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clOMSetStencilRef, self, decltype(&Hk_ClOMSetStencilRef));
    if (!o) return;
    o(self, StencilRef);
}

void STDMETHODCALLTYPE Hk_ClExecuteBundle(ID3D12GraphicsCommandList* self, ID3D12GraphicsCommandList* pCommandList) {
    MaybeFlushPending(self);
    const bool bundleIsEmu = pCommandList != nullptr &&
                             mh::emu::IsEmuPso(static_cast<void*>(pCommandList));
    if (!mh::emu::ShouldForwardExecuteBundle(static_cast<void*>(pCommandList), bundleIsEmu)) {
        // Nunca reenviar nullptr ni un PSO emulado/stand-in a ExecuteBundle real.
        return;
    }
    auto o = ORIG(t_clExecuteBundle, self, decltype(&Hk_ClExecuteBundle));
    if (!o) return;
    o(self, pCommandList);
}

void STDMETHODCALLTYPE Hk_ClSetDescriptorHeaps(ID3D12GraphicsCommandList* self, UINT NumDescriptorHeaps,
                                               ID3D12DescriptorHeap* const* ppDescriptorHeaps) {
    MaybeFlushPending(self);
    RestoreHostStateIfEmuActive(self, true, true);
    auto o = ORIG(t_clSetDescriptorHeaps, self, decltype(&Hk_ClSetDescriptorHeaps));
    if (!o) return;
    o(self, NumDescriptorHeaps, ppDescriptorHeaps);
}

void STDMETHODCALLTYPE Hk_ClOMSetRenderTargets(ID3D12GraphicsCommandList* self, UINT NumRenderTargetDescriptors,
                                               const D3D12_CPU_DESCRIPTOR_HANDLE* pRenderTargetDescriptors,
                                               BOOL RTsSingleHandleToDescriptorRange,
                                               const D3D12_CPU_DESCRIPTOR_HANDLE* pDepthStencilDescriptor) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clOMSetRenderTargets, self, decltype(&Hk_ClOMSetRenderTargets));
    if (!o) return;
    o(self, NumRenderTargetDescriptors, pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange,
      pDepthStencilDescriptor);
}

void STDMETHODCALLTYPE Hk_ClClearDsv(ID3D12GraphicsCommandList* self,
                                     D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView,
                                     D3D12_CLEAR_FLAGS ClearFlags, FLOAT Depth, UINT8 Stencil,
                                     UINT NumRects, const D3D12_RECT* pRects) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clClearDsv, self, decltype(&Hk_ClClearDsv));
    if (!o) return;
    o(self, DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
}

void STDMETHODCALLTYPE Hk_ClClearRtv(ID3D12GraphicsCommandList* self,
                                     D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView,
                                     const FLOAT ColorRGBA[4], UINT NumRects, const D3D12_RECT* pRects) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clClearRtv, self, decltype(&Hk_ClClearRtv));
    if (!o) return;
    o(self, RenderTargetView, ColorRGBA, NumRects, pRects);
}

void STDMETHODCALLTYPE Hk_ClDiscardResource(ID3D12GraphicsCommandList* self, ID3D12Resource* pResource,
                                            const D3D12_DISCARD_REGION* pRegion) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clDiscardResource, self, decltype(&Hk_ClDiscardResource));
    if (!o) return;
    o(self, pResource, pRegion);
}

void STDMETHODCALLTYPE Hk_ClBeginQuery(ID3D12GraphicsCommandList* self, ID3D12QueryHeap* pQueryHeap,
                                       D3D12_QUERY_TYPE Type, UINT Index) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clBeginQuery, self, decltype(&Hk_ClBeginQuery));
    if (!o) return;
    o(self, pQueryHeap, Type, Index);
}

void STDMETHODCALLTYPE Hk_ClEndQuery(ID3D12GraphicsCommandList* self, ID3D12QueryHeap* pQueryHeap,
                                     D3D12_QUERY_TYPE Type, UINT Index) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clEndQuery, self, decltype(&Hk_ClEndQuery));
    if (!o) return;
    o(self, pQueryHeap, Type, Index);
}

void STDMETHODCALLTYPE Hk_ClResolveQueryData(ID3D12GraphicsCommandList* self, ID3D12QueryHeap* pQueryHeap,
                                             D3D12_QUERY_TYPE Type, UINT StartIndex, UINT NumQueries,
                                             ID3D12Resource* pDestinationBuffer,
                                             UINT64 AlignedDestinationBufferOffset) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clResolveQueryData, self, decltype(&Hk_ClResolveQueryData));
    if (!o) return;
    o(self, pQueryHeap, Type, StartIndex, NumQueries, pDestinationBuffer, AlignedDestinationBufferOffset);
}

void STDMETHODCALLTYPE Hk_ClSetPredication(ID3D12GraphicsCommandList* self, ID3D12Resource* pBuffer,
                                           UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Operation) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clSetPredication, self, decltype(&Hk_ClSetPredication));
    if (!o) return;
    o(self, pBuffer, AlignedBufferOffset, Operation);
}

void STDMETHODCALLTYPE Hk_ClBeginRenderPass(ID3D12GraphicsCommandList4* self, UINT NumRenderTargets,
                                            const D3D12_RENDER_PASS_RENDER_TARGET_DESC* pRenderTargets,
                                            const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* pDepthStencil,
                                            D3D12_RENDER_PASS_FLAGS Flags) {
    MaybeFlushPending(static_cast<ID3D12GraphicsCommandList*>(self));
    auto o = ORIG(t_clBeginRenderPass, self, decltype(&Hk_ClBeginRenderPass));
    if (!o) return;
    o(self, NumRenderTargets, pRenderTargets, pDepthStencil, Flags);
}

void STDMETHODCALLTYPE Hk_ClEndRenderPass(ID3D12GraphicsCommandList4* self) {
    MaybeFlushPending(static_cast<ID3D12GraphicsCommandList*>(self));
    auto o = ORIG(t_clEndRenderPass, self, decltype(&Hk_ClEndRenderPass));
    if (!o) return;
    o(self);
}

void STDMETHODCALLTYPE Hk_ClIASetPrimitiveTopology(ID3D12GraphicsCommandList* self,
                                                   D3D12_PRIMITIVE_TOPOLOGY Topology) {
    MaybeFlushPending(self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdTopology(self, Topology);
    auto o = ORIG(t_clIASetPrimitiveTopology, self, decltype(&Hk_ClIASetPrimitiveTopology));
    if (!o) return;
    o(self, Topology);
}

void STDMETHODCALLTYPE Hk_ClResourceBarrier(ID3D12GraphicsCommandList* self, UINT NumBarriers,
                                            const D3D12_RESOURCE_BARRIER* pBarriers) {
    MaybeFlushPending(self);
    if (NumBarriers > 0 && pBarriers) {
        for (UINT i = 0; i < NumBarriers; ++i) {
            const D3D12_RESOURCE_BARRIER& b = pBarriers[i];
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                mh::emu::NotifyResourceMutated(reinterpret_cast<uintptr_t>(b.UAV.pResource));
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                const uint32_t mutableStates = static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
                                               static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST);
                if ((static_cast<uint32_t>(b.Transition.StateBefore) & mutableStates) != 0u) {
                    mh::emu::NotifyResourceMutated(
                        reinterpret_cast<uintptr_t>(b.Transition.pResource));
                }
            }
        }
    }
    auto o = ORIG(t_clResourceBarrier, self, decltype(&Hk_ClResourceBarrier));
    if (!o) return;
    o(self, NumBarriers, pBarriers);
    if (!pBarriers || !NumBarriers) return;
    for (UINT i = 0; i < NumBarriers; ++i) {
        if (pBarriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && pBarriers[i].UAV.pResource)
            mh::track::OnCmdWrite(self, pBarriers[i].UAV.pResource, mh::track::kWkResourceBarrier);
    }
}

// Enhanced barriers (ID3D12GraphicsCommandList7): invalida TopologyCache ante
// escrituras globales/buffers, igual que scan_barrier_groups en Rust.
constexpr uint32_t kBarrierWriteAccessMask =
    D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
    D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_STREAM_OUTPUT |
    D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_RESOLVE_DEST |
    D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE |
    D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE | D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE |
    D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE;

void ScanBarrierGroups(const D3D12_BARRIER_GROUP* groups, UINT numGroups) noexcept {
    if (!groups || numGroups == 0) return;
    for (UINT gi = 0; gi < numGroups; ++gi) {
        const D3D12_BARRIER_GROUP& g = groups[gi];
        if (g.Type == D3D12_BARRIER_TYPE_GLOBAL) {
            if (g.NumBarriers == 0 || !g.pGlobalBarriers) continue;
            bool globalWrite = false;
            for (UINT i = 0; i < g.NumBarriers; ++i) {
                if ((static_cast<uint32_t>(g.pGlobalBarriers[i].AccessAfter) & kBarrierWriteAccessMask) != 0u) {
                    globalWrite = true;
                    break;
                }
            }
            if (globalWrite) mh::emu::NotifyResourceMutated(0);
        } else if (g.Type == D3D12_BARRIER_TYPE_BUFFER) {
            if (g.NumBarriers == 0 || !g.pBufferBarriers) continue;
            for (UINT i = 0; i < g.NumBarriers; ++i) {
                if (g.pBufferBarriers[i].pResource)
                    mh::emu::NotifyResourceMutated(reinterpret_cast<uintptr_t>(g.pBufferBarriers[i].pResource));
            }
        }
    }
}

void STDMETHODCALLTYPE Hk_ClBarrier(ID3D12GraphicsCommandList7* self, UINT NumBarrierGroups,
                                    const D3D12_BARRIER_GROUP* pBarrierGroups) {
    MaybeFlushPending(static_cast<ID3D12GraphicsCommandList*>(self));
    // Marcar la CL para que TopologyCache entre en fail-safe (no mezclar
    // Enhanced Barriers con ResourceBarrier legacy en la misma CL).
    mh::track::OnClEnhancedBarrier(self);
    if (mh::track::AnyEmuActive())
        mh::emu::FlushEmuStateIfActive(static_cast<ID3D12GraphicsCommandList*>(self),
                                       GetClOpsCached(static_cast<ID3D12GraphicsCommandList*>(self)));
    try {
        ScanBarrierGroups(pBarrierGroups, NumBarrierGroups);
    } catch (...) {
    }
    auto o = ORIG(t_clBarrier, self, decltype(&Hk_ClBarrier));
    if (!o) return;
    o(self, NumBarrierGroups, pBarrierGroups);
}

void STDMETHODCALLTYPE Hk_ClSetGraphicsRootSignature(ID3D12GraphicsCommandList* self,
                                                     ID3D12RootSignature* pRootSignature) {
    MaybeFlushPending(self);
    TraceHostRootSignature(self, true, pRootSignature);
    if (mh::track::AnyEmuActive()) {
        const mh::emu::EmuClOps ops = GetClOpsCached(self);
        mh::emu::PrepareNewGraphicsRootSignature(self, ops);
    }
    mh::track::OnCmdSetRootSignature(self, true, pRootSignature);
    auto o = ORIG(t_clSetGraphicsRootSignature, self, decltype(&Hk_ClSetGraphicsRootSignature));
    if (!o) return;
    o(self, pRootSignature);
}

void STDMETHODCALLTYPE Hk_ClSetComputeRootSignature(ID3D12GraphicsCommandList* self,
                                                    ID3D12RootSignature* pRootSignature) {
    MaybeFlushPending(self);
    TraceHostRootSignature(self, false, pRootSignature);
    if (mh::track::AnyEmuActive()) {
        const mh::emu::EmuClOps ops = GetClOpsCached(self);
        mh::emu::PrepareNewComputeRootSignature(self, ops);
    }
    mh::track::OnCmdSetRootSignature(self, false, pRootSignature);
    auto o = ORIG(t_clSetComputeRootSignature, self, decltype(&Hk_ClSetComputeRootSignature));
    if (!o) return;
    o(self, pRootSignature);
}

void STDMETHODCALLTYPE Hk_CSetTable(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                    D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRootDescriptorTable", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootTable(self, false, RootParameterIndex, (uint64_t)BaseDescriptor.ptr);
    auto o = ORIG(t_clSetRoot[0], self, decltype(&Hk_CSetTable));
    if (!o) return;
    o(self, RootParameterIndex, BaseDescriptor);
}
void STDMETHODCALLTYPE Hk_GSetTable(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                    D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRootDescriptorTable", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootTable(self, true, RootParameterIndex, (uint64_t)BaseDescriptor.ptr);
    auto o = ORIG(t_clSetRoot[1], self, decltype(&Hk_GSetTable));
    if (!o) return;
    o(self, RootParameterIndex, BaseDescriptor);
}
void STDMETHODCALLTYPE Hk_CSetC1(ID3D12GraphicsCommandList* self, UINT RootParameterIndex, UINT SrcData,
                                 UINT DestOffsetIn32BitValues) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRoot32BitConstant", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootConst1(self, false, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    auto o = ORIG(t_clSetRoot[2], self, decltype(&Hk_CSetC1));
    if (!o) return;
    o(self, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}
void STDMETHODCALLTYPE Hk_GSetC1(ID3D12GraphicsCommandList* self, UINT RootParameterIndex, UINT SrcData,
                                 UINT DestOffsetIn32BitValues) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRoot32BitConstant", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootConst1(self, true, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
    auto o = ORIG(t_clSetRoot[3], self, decltype(&Hk_GSetC1));
    if (!o) return;
    o(self, RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}
void STDMETHODCALLTYPE Hk_CSetCN(ID3D12GraphicsCommandList* self, UINT RootParameterIndex, UINT Num32BitValuesToSet,
                                 const void* pSrcData, UINT DestOffsetIn32BitValues) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRoot32BitConstants", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootConstN(self, false, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                               DestOffsetIn32BitValues);
    auto o = ORIG(t_clSetRoot[4], self, decltype(&Hk_CSetCN));
    if (!o) return;
    o(self, RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
}
void STDMETHODCALLTYPE Hk_GSetCN(ID3D12GraphicsCommandList* self, UINT RootParameterIndex, UINT Num32BitValuesToSet,
                                 const void* pSrcData, UINT DestOffsetIn32BitValues) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRoot32BitConstants", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootConstN(self, true, RootParameterIndex, Num32BitValuesToSet, pSrcData,
                               DestOffsetIn32BitValues);
    auto o = ORIG(t_clSetRoot[5], self, decltype(&Hk_GSetCN));
    if (!o) return;
    o(self, RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
}
void STDMETHODCALLTYPE Hk_CSetCbv(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRootConstantBufferView", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootVa(self, false, mh::track::kVaCbv, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[6], self, decltype(&Hk_CSetCbv));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}
void STDMETHODCALLTYPE Hk_GSetCbv(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRootConstantBufferView", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootVa(self, true, mh::track::kVaCbv, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[7], self, decltype(&Hk_GSetCbv));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}
void STDMETHODCALLTYPE Hk_CSetSrv(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRootShaderResourceView", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootVa(self, false, mh::track::kVaSrv, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[8], self, decltype(&Hk_CSetSrv));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}
void STDMETHODCALLTYPE Hk_GSetSrv(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRootShaderResourceView", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootVa(self, true, mh::track::kVaSrv, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[9], self, decltype(&Hk_GSetSrv));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}
void STDMETHODCALLTYPE Hk_CSetUav(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(false, RootParameterIndex, "SetComputeRootUnorderedAccessView", self);
    RestoreHostStateIfEmuActive(self, false, true);
    mh::track::OnCmdRootVa(self, false, mh::track::kVaUav, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[10], self, decltype(&Hk_CSetUav));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}
void STDMETHODCALLTYPE Hk_GSetUav(ID3D12GraphicsCommandList* self, UINT RootParameterIndex,
                                  D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) {
    MaybeFlushPending(self);
    TraceHostRoot(true, RootParameterIndex, "SetGraphicsRootUnorderedAccessView", self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdRootVa(self, true, mh::track::kVaUav, RootParameterIndex, (uint64_t)BufferLocation);
    auto o = ORIG(t_clSetRoot[11], self, decltype(&Hk_GSetUav));
    if (!o) return;
    o(self, RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Hk_ClIASetIndexBuffer(ID3D12GraphicsCommandList* self, const D3D12_INDEX_BUFFER_VIEW* pView) {
    MaybeFlushPending(self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdIndexBuffer(self, pView);
    auto o = ORIG(t_clIASetIndexBuffer, self, decltype(&Hk_ClIASetIndexBuffer));
    if (!o) return;
    o(self, pView);
}

void STDMETHODCALLTYPE Hk_ClIASetVertexBuffers(ID3D12GraphicsCommandList* self, UINT StartSlot, UINT NumViews,
                                               const D3D12_VERTEX_BUFFER_VIEW* pViews) {
    MaybeFlushPending(self);
    RestoreHostStateIfEmuActive(self, true, false);
    mh::track::OnCmdVertexBuffers(self, StartSlot, NumViews, pViews);
    auto o = ORIG(t_clIASetVertexBuffers, self, decltype(&Hk_ClIASetVertexBuffers));
    if (!o) return;
    o(self, StartSlot, NumViews, pViews);
}

void STDMETHODCALLTYPE Hk_ClClearUavUint(ID3D12GraphicsCommandList* self,
                                         D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
                                         D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource* pResource,
                                         const UINT Values[4], UINT NumRects, const D3D12_RECT* pRects) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clClearUavUint, self, decltype(&Hk_ClClearUavUint));
    if (!o) return;
    o(self, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
    mh::track::OnCmdWrite(self, pResource, mh::track::kWkClearUavUint);
}

void STDMETHODCALLTYPE Hk_ClClearUavFloat(ID3D12GraphicsCommandList* self,
                                          D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
                                          D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource* pResource,
                                          const FLOAT Values[4], UINT NumRects, const D3D12_RECT* pRects) {
    MaybeFlushPending(self);
    auto o = ORIG(t_clClearUavFloat, self, decltype(&Hk_ClClearUavFloat));
    if (!o) return;
    o(self, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values, NumRects, pRects);
    mh::track::OnCmdWrite(self, pResource, mh::track::kWkClearUavFloat);
}

mh::emu::EmuClOps MakeClOps(ID3D12GraphicsCommandList* self) {
    mh::emu::EmuClOps o;
    void* s = self;
    o.resourceBarrier = ORIG(t_clResourceBarrier, s, decltype(o.resourceBarrier));
    o.setPipelineState = &EmuSetPipelineStateForward;
    o.setComputeRootSignature = ORIG(t_clSetComputeRootSignature, s, decltype(o.setComputeRootSignature));
    o.setGraphicsRootSignature = ORIG(t_clSetGraphicsRootSignature, s, decltype(o.setGraphicsRootSignature));
    o.setComputeRootDescriptorTable = ORIG(t_clSetRoot[0], s, decltype(o.setComputeRootDescriptorTable));
    o.setGraphicsRootDescriptorTable = ORIG(t_clSetRoot[1], s, decltype(o.setGraphicsRootDescriptorTable));
    o.setComputeRoot32BitConstants = ORIG(t_clSetRoot[4], s, decltype(o.setComputeRoot32BitConstants));
    o.setGraphicsRoot32BitConstants = ORIG(t_clSetRoot[5], s, decltype(o.setGraphicsRoot32BitConstants));
    o.setComputeRootConstantBufferView = ORIG(t_clSetRoot[6], s, decltype(o.setComputeRootConstantBufferView));
    o.setGraphicsRootConstantBufferView = ORIG(t_clSetRoot[7], s, decltype(o.setGraphicsRootConstantBufferView));
    o.setComputeRootShaderResourceView = ORIG(t_clSetRoot[8], s, decltype(o.setComputeRootShaderResourceView));
    o.setGraphicsRootShaderResourceView = ORIG(t_clSetRoot[9], s, decltype(o.setGraphicsRootShaderResourceView));
    o.setComputeRootUnorderedAccessView = ORIG(t_clSetRoot[10], s, decltype(o.setComputeRootUnorderedAccessView));
    o.setGraphicsRootUnorderedAccessView = ORIG(t_clSetRoot[11], s, decltype(o.setGraphicsRootUnorderedAccessView));
    o.iasetIndexBuffer = ORIG(t_clIASetIndexBuffer, s, decltype(o.iasetIndexBuffer));
    o.iasetPrimitiveTopology = ORIG(t_clIASetPrimitiveTopology, s, decltype(o.iasetPrimitiveTopology));
    o.dispatch = ORIG(t_clDispatch, s, decltype(o.dispatch));
    o.drawInstanced = ORIG(t_clDrawInstanced, s, decltype(o.drawInstanced));
    o.drawIndexedInstanced = ORIG(t_clDrawIndexedInstanced, s, decltype(o.drawIndexedInstanced));
    o.executeIndirect = ORIG(t_clExecuteIndirect, s, decltype(o.executeIndirect));
    o.copyBufferRegion = ORIG(t_clCopyBufferRegion, s, decltype(o.copyBufferRegion));
    o.endQuery = ORIG(t_clEndQuery, s, decltype(o.endQuery));
    o.resolveQueryData = ORIG(t_clResolveQueryData, s, decltype(o.resolveQueryData));
    o.createBuffer = &OrigEmuCreateBuffer;
    o.createCommandSignature = &OrigEmuCreateCommandSignature;
    o.createComputePso = &OrigEmuCreateComputePso;
    o.createGfxPso = &OrigEmuCreateGfxPso;
    o.createRootSignature = &OrigEmuCreateRootSignature;
    return o;
}

// Hotfix v0.10.5 (paridad Rust v0.10.6): cache de EmuClOps por
// (cl_addr, vtable actual). D3D12Core puede reutilizar la misma direccion de
// vtable heap (cl + 0x5d8) cambiando de estado/tipo (COPY <-> DIRECT); incluir
// el puntero de vtable en la clave y invalidar en Release/Reset/Close/ClearState
// evita devolver originales obsoletos de otra command list/estado.
namespace {
constexpr size_t kClOpsCacheCap = 256;
struct ClOpsCacheEntry {
    const void* cl = nullptr;
    const void* vtbl = nullptr;
    mh::emu::EmuClOps ops{};
};
std::mutex g_clOpsMu;
std::vector<ClOpsCacheEntry> g_clOpsCache;
}  // namespace

void InvalidateClOps(const void* cl) noexcept {
    if (!cl) return;
    try {
        std::lock_guard<std::mutex> lk(g_clOpsMu);
        g_clOpsCache.erase(std::remove_if(g_clOpsCache.begin(), g_clOpsCache.end(),
                                          [cl](const ClOpsCacheEntry& e) { return e.cl == cl; }),
                           g_clOpsCache.end());
    } catch (...) {
    }
}

mh::emu::EmuClOps GetClOpsCached(ID3D12GraphicsCommandList* self) {
    if (!self) return mh::emu::EmuClOps{};
    void* sp = self;
    const void* vtbl = *reinterpret_cast<void**>(sp);
    const void* cl = sp;
    if (vtbl) {
        try {
            std::lock_guard<std::mutex> lk(g_clOpsMu);
            for (const ClOpsCacheEntry& e : g_clOpsCache) {
                if (e.cl == cl && e.vtbl == vtbl) return e.ops;
            }
        } catch (...) {
        }
    }
    mh::emu::EmuClOps ops = MakeClOps(self);
    if (vtbl) {
        try {
            std::lock_guard<std::mutex> lk(g_clOpsMu);
            bool found = false;
            for (ClOpsCacheEntry& e : g_clOpsCache) {
                if (e.cl == cl && e.vtbl == vtbl) {
                    e.ops = ops;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (g_clOpsCache.size() >= kClOpsCacheCap) g_clOpsCache.erase(g_clOpsCache.begin());
                ClOpsCacheEntry entry;
                entry.cl = cl;
                entry.vtbl = vtbl;
                entry.ops = ops;
                g_clOpsCache.push_back(entry);
            }
        } catch (...) {
        }
    }
    return ops;
}

void STDMETHODCALLTYPE Hk_ClDrawInstanced(ID3D12GraphicsCommandList* self, UINT VertexCountPerInstance,
                                          UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) {
    MaybeFlushPending(self);
    if (mh::track::AnyEmuActive() || mh::track::AnyPendingDispatches())
        mh::emu::FlushEmuStateIfActive(self, GetClOpsCached(self));
    auto o = ORIG(t_clDrawInstanced, self, decltype(&Hk_ClDrawInstanced));
    if (!o) return;
    o(self, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE Hk_ClDrawIndexedInstanced(ID3D12GraphicsCommandList* self, UINT IndexCountPerInstance,
                                                 UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
                                                 UINT StartInstanceLocation) {
    MaybeFlushPending(self);
    if (mh::track::AnyEmuActive() || mh::track::AnyPendingDispatches())
        mh::emu::FlushEmuStateIfActive(self, GetClOpsCached(self));
    auto o = ORIG(t_clDrawIndexedInstanced, self, decltype(&Hk_ClDrawIndexedInstanced));
    if (!o) return;
    o(self, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE Hk_ClDispatch(ID3D12GraphicsCommandList* self, UINT ThreadGroupCountX, UINT ThreadGroupCountY,
                                     UINT ThreadGroupCountZ) {
    MaybeFlushPending(self);
    if (mh::track::AnyEmuActive() || mh::track::AnyPendingDispatches())
        mh::emu::FlushEmuStateIfActive(self, GetClOpsCached(self));
    auto o = ORIG(t_clDispatch, self, decltype(&Hk_ClDispatch));
    if (!o) return;
    o(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
}

void STDMETHODCALLTYPE Hk_ClExecuteIndirect(ID3D12GraphicsCommandList* self, ID3D12CommandSignature* pCommandSignature,
                                            UINT MaxCommandCount, ID3D12Resource* pArgumentBuffer,
                                            UINT64 ArgumentBufferOffset, ID3D12Resource* pCountBuffer,
                                            UINT64 CountBufferOffset) {
    MaybeFlushPending(self);
    if (!pCommandSignature) {
        // Fail-safe: nunca reenviar una command signature nula al ExecuteIndirect
        // nativo (el driver NVIDIA desreferencia rcx=-1 y crashea).
        try {
            mh::DiagLog("warn", "emu: ExecuteIndirect(sig=null) omitido (fail-safe)");
        } catch (...) {
        }
        return;
    }
    if (mh::emu::IsMeshCommandSignature(pCommandSignature)) {
        // Seguridad: nunca ejecutar un DISPATCH_MESH real en GPU sin mesh shaders.
        // Hito 5B: se emula (compute via {DISPATCH} + draw via {DRAW_INDEXED});
        // si no es posible, se salta el draw fail-safe sin llamar al original.
        bool emulated = false;
        try {
            ID3D12GraphicsCommandList6* self6 = nullptr;
            if (SUCCEEDED(static_cast<IUnknown*>(self)->QueryInterface(IID_PPV_ARGS(&self6))) && self6) {
                const mh::emu::EmuClOps& ops = GetClOpsCached(self6);
                emulated = mh::emu::HandleExecuteIndirectMesh(self6, pCommandSignature, MaxCommandCount,
                                                              pArgumentBuffer, ArgumentBufferOffset, pCountBuffer,
                                                              CountBufferOffset, ops);
                self6->Release();
            }
        } catch (...) {
        }
        try {
            if (emulated) {
                static std::atomic<uint64_t> emulatedCount{0};
                const uint64_t n = emulatedCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8 || (n % 1024ull) == 0) {
                    mh::DiagLog("info", "ExecuteIndirect(DISPATCH_MESH) emulado total=" + std::to_string(n));
                }
            } else {
                static std::atomic<uint64_t> skipped{0};
                const uint64_t n = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 8 || (n % 1024ull) == 0) {
                    mh::DiagLog("warn", "ExecuteIndirect(DISPATCH_MESH) saltado (fail-safe), total=" +
                                            std::to_string(n));
                }
            }
        } catch (...) {
        }
        mh::track::OnCmdExecuteIndirect(self, pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset,
                                        pCountBuffer, CountBufferOffset);
        return;
    }
    if (mh::track::AnyEmuActive() || mh::track::AnyPendingDispatches())
        mh::emu::FlushEmuStateIfActive(self, GetClOpsCached(self));
    auto o = ORIG(t_clExecuteIndirect, self, decltype(&Hk_ClExecuteIndirect));
    if (!o) return;
    o(self, pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset, pCountBuffer,
      CountBufferOffset);
    mh::track::OnCmdExecuteIndirect(self, pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset,
                                pCountBuffer, CountBufferOffset);
}

void STDMETHODCALLTYPE Hk_ClDispatchMesh(ID3D12GraphicsCommandList6* self, UINT ThreadGroupCountX,
                                         UINT ThreadGroupCountY, UINT ThreadGroupCountZ) {
    // Nunca llamar al DispatchMesh original con MS real: se emula en compute+draw
    // o se salta el draw (fail-safe) si la emulacion no esta lista.
    bool emulated = false;
    try {
        const mh::emu::EmuClOps& ops = GetClOpsCached(self);
        emulated = mh::emu::HandleDispatchMesh(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ, ops);
    } catch (...) {
    }
    mh::track::OnCmdDispatchMesh(self, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ, emulated);
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.3: hooks de IUnknown::QueryInterface (slot 0) en CommandList y
// Device, con guardas thread_local de reentrancia y filtros de IID (paridad
// Rust hk_cl_query_interface / hk_dev_query_interface).
// ---------------------------------------------------------------------------
inline bool ClTypeExpectsGraphicsQi(D3D12_COMMAND_LIST_TYPE typ) noexcept {
    return typ == D3D12_COMMAND_LIST_TYPE_DIRECT || typ == D3D12_COMMAND_LIST_TYPE_BUNDLE ||
           typ == D3D12_COMMAND_LIST_TYPE_COMPUTE;
}

HRESULT STDMETHODCALLTYPE Hk_ClQueryInterface(IUnknown* self, REFIID riid, void** ppv) {
    auto o = ORIG(t_clQueryInterface, self, decltype(&Hk_ClQueryInterface));
    if (!o) return E_NOINTERFACE;
    const HRESULT hr = o(self, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && !g_clQiGuard && RiidIsHookableClQi(riid)) {
        // Post-hook idempotente: el caller posee la referencia devuelta y no se
        // hace Release del out. Solo se reengancha si faltan los hooks core.
        if (!ClCoreHooksInstalled(*ppv)) HookCommandList(*ppv);
    }
    return hr;
}

inline bool DeviceDirectHooksInstalled(void* dev) noexcept {
    if (!dev) return false;
    void* vtRaw = VtablePtrOf(dev);
    if (!vtRaw) return false;
    void** vt = static_cast<void**>(vtRaw);
    return LoadPtrAtomic(vt + kUnknownQueryInterface) == reinterpret_cast<void*>(&Hk_DevQueryInterface) &&
           LoadPtrAtomic(vt + kDevCreateCommandList) == reinterpret_cast<void*>(&Hk_DevCreateCommandList);
}

HRESULT STDMETHODCALLTYPE Hk_DevQueryInterface(IUnknown* self, REFIID riid, void** ppv) {
    auto o = ORIG(t_devQueryInterface, self, decltype(&Hk_DevQueryInterface));
    if (!o) return E_NOINTERFACE;
    const HRESULT hr = o(self, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && !g_devQiGuard && RiidIsDeviceQi(riid)) {
        // Solo interfaces Device0..17; nunca DXGI/subobjetos. Sin Release del out.
        // Post-hook idempotente (paridad Rust device_direct_hooks_installed).
        if (!DeviceDirectHooksInstalled(*ppv)) HookDevice(*ppv);
    }
    return hr;
}

bool ClCoreHooksInstalled(void* cl) {
    if (!cl) return false;
    void** vt = static_cast<void**>(VtablePtrOf(cl));
    if (!vt) return false;
    if (LoadPtrAtomic(vt + kUnknownQueryInterface) != reinterpret_cast<void*>(&Hk_ClQueryInterface) ||
        LoadPtrAtomic(vt + kUnknownRelease) != reinterpret_cast<void*>(&Hk_ClRelease))
        return false;
    void* g = ClQiGuarded(cl, IID_ID3D12GraphicsCommandList);
    if (!g) {
        // No enmascarar como no-grafica una lista DIRECT/BUNDLE/COMPUTE cuyo QI
        // falla (paridad Rust cl_type_expects_graphics_qi). Solo COPY/VIDEO_*
        // legitimamente no implementan ID3D12GraphicsCommandList.
        return !ClTypeExpectsGraphicsQi(ClGetTypeSafe(cl));
    }
    ReleaseComRaw(g);
    return LoadPtrAtomic(vt + kClClose) == reinterpret_cast<void*>(&Hk_ClClose) &&
           LoadPtrAtomic(vt + kClExecuteIndirect) == reinterpret_cast<void*>(&Hk_ClExecuteIndirect);
}

D3D12_COMMAND_LIST_TYPE ClGetTypeSafe(void* cl) noexcept {
    if (!cl) return static_cast<D3D12_COMMAND_LIST_TYPE>(UINT_MAX);
    void** vt = static_cast<void**>(VtablePtrOf(cl));
    if (!vt) return static_cast<D3D12_COMMAND_LIST_TYPE>(UINT_MAX);
    using FnGetType = D3D12_COMMAND_LIST_TYPE(STDMETHODCALLTYPE*)(void*);
    auto fn = (FnGetType)vt[8];  // ID3D12CommandList::GetType
    if (!fn) return static_cast<D3D12_COMMAND_LIST_TYPE>(UINT_MAX);
    return fn(cl);
}

void ClTraceFlags(void* cl, bool& hasList6, bool& hasList7, bool& hooked) noexcept {
    hasList6 = false;
    hasList7 = false;
    hooked = false;
    if (!cl) return;
    try {
        void* q6 = ClQiGuarded(cl, IID_ID3D12GraphicsCommandList6);
        hasList6 = q6 != nullptr;
        if (q6) ReleaseComRaw(q6);
        void* q7 = ClQiGuarded(cl, IID_ID3D12GraphicsCommandList7);
        hasList7 = q7 != nullptr;
        if (q7) ReleaseComRaw(q7);
        hooked = ClCoreHooksInstalled(cl);
    } catch (...) {
    }
}

void EmitClTraceSample(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type) noexcept {
    if (!TraceClEnabled()) return;
    bool hasList6 = false;
    bool hasList7 = false;
    bool hooked = false;
    ClTraceFlags(cl, hasList6, hasList7, hooked);
    EmitClTrace(event, cl, vtBefore, vtAfter, type, hasList6, hasList7, hooked);
}

void EnsureCommandListHooked(void* obj) {
    if (!obj) return;
    try {
        if (!ClCoreHooksInstalled(obj)) HookCommandList(obj);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// M1: hooks de command queue (ExecuteCommandLists) para senalar la fence que
// libera slots del upload ring al completarse la GPU.
// ---------------------------------------------------------------------------
void STDMETHODCALLTYPE Hk_QExecuteCommandLists(ID3D12CommandQueue* self, UINT NumCommandLists,
                                               ID3D12CommandList* const* ppCommandLists);
HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* pDesc,
                                                   REFIID riid, void** ppCommandQueue);

void HookQueue(void* obj, D3D12_COMMAND_LIST_TYPE type) {
    (void)type;
    if (!obj) return;
    try {
        ID3D12CommandQueue* q = nullptr;
        if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&q))) || !q) return;
        pin_self();
        HookSlot(t_qExecuteCommandLists, q, kQueueExecuteCommandLists, (void*)&Hk_QExecuteCommandLists);
        q->Release();
    } catch (...) {
    }
}

void STDMETHODCALLTYPE Hk_QExecuteCommandLists(ID3D12CommandQueue* self, UINT NumCommandLists,
                                               ID3D12CommandList* const* ppCommandLists) {
    auto o = ORIG(t_qExecuteCommandLists, self, decltype(&Hk_QExecuteCommandLists));
    if (!o) return;
    try {
        // Red de seguridad: re-enlaza hooks si D3D12Core cambio la vtable tras
        // Reset/Close/reutilizacion antes de enviar las CLs a la GPU.
        if (ppCommandLists && NumCommandLists > 0) {
            for (UINT i = 0; i < NumCommandLists; ++i) {
                if (ppCommandLists[i]) EnsureCommandListHooked(ppCommandLists[i]);
            }
        }
        mh::emu::HandleExecuteCommandLists(self, NumCommandLists, ppCommandLists, o);
        return;
    } catch (...) {
        try {
            o(self, NumCommandLists, ppCommandLists);
        } catch (...) {
        }
    }
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* pDesc,
                                                   REFIID riid, void** ppCommandQueue) {
    auto o = ORIG(t_devCreateCommandQueue, self, decltype(&Hk_DevCreateCommandQueue));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pDesc, riid, ppCommandQueue);
    if (SUCCEEDED(hr) && ppCommandQueue && *ppCommandQueue)
        HookQueue(*ppCommandQueue, pDesc ? pDesc->Type : D3D12_COMMAND_LIST_TYPE_DIRECT);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_DevCreateCommandQueue1(ID3D12Device9* self, const D3D12_COMMAND_QUEUE_DESC* pDesc,
                                                    REFIID creatorID, REFIID riid, void** ppCommandQueue) {
    auto o = ORIG(t_devCreateCommandQueue1, self, decltype(&Hk_DevCreateCommandQueue1));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, pDesc, creatorID, riid, ppCommandQueue);
    if (SUCCEEDED(hr) && ppCommandQueue && *ppCommandQueue)
        HookQueue(*ppCommandQueue, pDesc ? pDesc->Type : D3D12_COMMAND_LIST_TYPE_DIRECT);
    return hr;
}

void HookBaseClSlots(void* obj) {
    HookSlot(t_clClose, obj, kClClose, (void*)&Hk_ClClose);
    HookSlot(t_clReset, obj, kClReset, (void*)&Hk_ClReset);
    HookSlot(t_clClearState, obj, kClClearState, (void*)&Hk_ClClearState);
    HookSlot(t_clDrawInstanced, obj, kClDrawInstanced, (void*)&Hk_ClDrawInstanced);
    HookSlot(t_clDrawIndexedInstanced, obj, kClDrawIndexedInstanced, (void*)&Hk_ClDrawIndexedInstanced);
    HookSlot(t_clDispatch, obj, kClDispatch, (void*)&Hk_ClDispatch);
    HookSlot(t_clCopyBufferRegion, obj, kClCopyBufferRegion, (void*)&Hk_ClCopyBufferRegion);
    HookSlot(t_clCopyTextureRegion, obj, kClCopyTextureRegion, (void*)&Hk_ClCopyTextureRegion);
    HookSlot(t_clCopyResource, obj, kClCopyResource, (void*)&Hk_ClCopyResource);
    HookSlot(t_clResolveSubresource, obj, kClResolveSubresource, (void*)&Hk_ClResolveSubresource);
    HookSlot(t_clIASetPrimitiveTopology, obj, kClIASetPrimitiveTopology, (void*)&Hk_ClIASetPrimitiveTopology);
    HookSlot(t_clRSSetViewports, obj, kClRSSetViewports, (void*)&Hk_ClRSSetViewports);
    HookSlot(t_clRSSetScissorRects, obj, kClRSSetScissorRects, (void*)&Hk_ClRSSetScissorRects);
    HookSlot(t_clOMSetBlendFactor, obj, kClOMSetBlendFactor, (void*)&Hk_ClOMSetBlendFactor);
    HookSlot(t_clOMSetStencilRef, obj, kClOMSetStencilRef, (void*)&Hk_ClOMSetStencilRef);
    HookSlot(t_clSetPipelineState, obj, kClSetPipelineState, (void*)&Hk_ClSetPipelineState);
    HookSlot(t_clResourceBarrier, obj, kClResourceBarrier, (void*)&Hk_ClResourceBarrier);
    HookSlot(t_clExecuteBundle, obj, kClExecuteBundle, (void*)&Hk_ClExecuteBundle);
    HookSlot(t_clSetDescriptorHeaps, obj, kClSetDescriptorHeaps, (void*)&Hk_ClSetDescriptorHeaps);
    HookSlot(t_clSetComputeRootSignature, obj, kClSetComputeRootSignature, (void*)&Hk_ClSetComputeRootSignature);
    HookSlot(t_clSetGraphicsRootSignature, obj, kClSetGraphicsRootSignature, (void*)&Hk_ClSetGraphicsRootSignature);
    void* setters[12] = {(void*)&Hk_CSetTable, (void*)&Hk_GSetTable, (void*)&Hk_CSetC1,  (void*)&Hk_GSetC1,
                         (void*)&Hk_CSetCN,    (void*)&Hk_GSetCN,    (void*)&Hk_CSetCbv, (void*)&Hk_GSetCbv,
                         (void*)&Hk_CSetSrv,   (void*)&Hk_GSetSrv,   (void*)&Hk_CSetUav, (void*)&Hk_GSetUav};
    for (int i = 0; i < 12; ++i) HookSlot(t_clSetRoot[i], obj, 31 + i, setters[i]);
    HookSlot(t_clIASetIndexBuffer, obj, kClIASetIndexBuffer, (void*)&Hk_ClIASetIndexBuffer);
    HookSlot(t_clIASetVertexBuffers, obj, kClIASetVertexBuffers, (void*)&Hk_ClIASetVertexBuffers);
    HookSlot(t_clOMSetRenderTargets, obj, kClOMSetRenderTargets, (void*)&Hk_ClOMSetRenderTargets);
    HookSlot(t_clClearDsv, obj, kClClearDepthStencilView, (void*)&Hk_ClClearDsv);
    HookSlot(t_clClearRtv, obj, kClClearRenderTargetView, (void*)&Hk_ClClearRtv);
    HookSlot(t_clClearUavUint, obj, kClClearUnorderedAccessViewUint, (void*)&Hk_ClClearUavUint);
    HookSlot(t_clClearUavFloat, obj, kClClearUnorderedAccessViewFloat, (void*)&Hk_ClClearUavFloat);
    HookSlot(t_clDiscardResource, obj, kClDiscardResource, (void*)&Hk_ClDiscardResource);
    HookSlot(t_clBeginQuery, obj, kClBeginQuery, (void*)&Hk_ClBeginQuery);
    HookSlot(t_clEndQuery, obj, kClEndQuery, (void*)&Hk_ClEndQuery);
    HookSlot(t_clResolveQueryData, obj, kClResolveQueryData, (void*)&Hk_ClResolveQueryData);
    HookSlot(t_clSetPredication, obj, kClSetPredication, (void*)&Hk_ClSetPredication);
    HookSlot(t_clExecuteIndirect, obj, kClExecuteIndirect, (void*)&Hk_ClExecuteIndirect);
}

inline void HookClReleaseSlot(void* obj) {
    if (!obj) return;
    HookSlot(t_clRelease, obj, kUnknownRelease, (void*)&Hk_ClRelease);
}

inline void HookClQueryInterfaceSlot(void* obj) {
    if (!obj) return;
    HookSlot(t_clQueryInterface, obj, kUnknownQueryInterface, (void*)&Hk_ClQueryInterface);
}

inline void HookClRenderPassSlots(void* obj) {
    if (!obj) return;
    HookSlot(t_clBeginRenderPass, obj, kClBeginRenderPass, (void*)&Hk_ClBeginRenderPass);
    HookSlot(t_clEndRenderPass, obj, kClEndRenderPass, (void*)&Hk_ClEndRenderPass);
}

inline void HookClDispatchMeshSlot(void* obj) {
    if (!obj) return;
    HookSlot(t_clDispatchMesh, obj, kClDispatchMesh, (void*)&Hk_ClDispatchMesh);
}

inline void HookClBarrierSlot(void* obj) {
    if (!obj) return;
    HookSlot(t_clBarrier, obj, kClBarrier, (void*)&Hk_ClBarrier);
}

// Parches de la cadena grafica completa limitados a las interfaces validadas
// por QI positivo (paridad Rust hook_graphics_cl_ptr). Antes de parchear
// asegura una copia privada por objeto si la vtable es una plantilla de imagen.
void HookGraphicsClPtr(void* ptr, bool hasList4, bool hasList6, bool hasList7, size_t vtSlots) {
    if (!ptr) return;
    if (!EnsurePrivateClVtable(ptr, vtSlots)) return;
    HookClQueryInterfaceSlot(ptr);
    HookClReleaseSlot(ptr);
    HookBaseClSlots(ptr);
    if (hasList4) HookClRenderPassSlots(ptr);
    if (hasList6) HookClDispatchMeshSlot(ptr);
    if (hasList7) HookClBarrierSlot(ptr);
}

void HookCommandList(void* obj) {
    if (!obj) return;
    try {
        pin_self();
        ThreadBoolGuard guard(g_clQiGuard);

        // Validar cada interfaz antes de tocar sus slots (paridad Rust
        // hook_command_list_locked). QI con guarda para evitar recursion.
        // Primero se sondea sobre la vtable original/actual para no mutar una
        // plantilla compartida antes de decidir si se clona.
        void* l = ClQiGuarded(obj, IID_ID3D12GraphicsCommandList);
        if (!l) {
            // COPY/VIDEO_*: clonar plantilla de imagen antes de hookear IUnknown.
            if (!EnsurePrivateClVtable(obj, kNonGraphicsClVtableSlots)) return;
            HookClQueryInterfaceSlot(obj);
            HookClReleaseSlot(obj);
            return;
        }

        void* l4 = ClQiGuarded(obj, IID_ID3D12GraphicsCommandList4);
        void* l6 = ClQiGuarded(obj, IID_ID3D12GraphicsCommandList6);
        void* l7 = ClQiGuarded(obj, IID_ID3D12GraphicsCommandList7);
        // Sondear List8/9/10 solo para dimensionar la copia privada; liberar
        // inmediatamente las referencias temporales.
        void* l8 = ClQiGuarded(obj, __uuidof(ID3D12GraphicsCommandList8));
        const bool hasL8 = l8 != nullptr;
        if (l8) ReleaseComRaw(l8);
        void* l9 = ClQiGuarded(obj, __uuidof(ID3D12GraphicsCommandList9));
        const bool hasL9 = l9 != nullptr;
        if (l9) ReleaseComRaw(l9);
        void* l10 = ClQiGuarded(obj, __uuidof(ID3D12GraphicsCommandList10));
        const bool hasL10 = l10 != nullptr;
        if (l10) ReleaseComRaw(l10);
        const bool hasL7 = l7 != nullptr;
        const bool hasL6 = l6 != nullptr || hasL7;
        const bool hasL4 = l4 != nullptr || hasL6;
        const size_t vtSlots = hasL10   ? kClVtblSlotsList10
                               : hasL9  ? kClVtblSlotsList9
                               : hasL8  ? kClVtblSlotsList8
                               : hasL7  ? kClVtblSlotsList7
                               : hasL6  ? kClVtblSlotsList6
                               : hasL4  ? kClVtblSlotsList4
                                        : kClVtblSlotsBaseGfx;
        // Solo parchear slots graficos en obj si el QI GraphicsCommandList
        // comparte puntero/vtable validada; si no, solo en los QI devueltos.
        // Se calcula antes de clonar para preservar la identidad de plantilla.
        const bool directGraphicsOk = l == obj || VtablePtrOf(l) == VtablePtrOf(obj);
        if (directGraphicsOk) {
            HookGraphicsClPtr(obj, hasL4, hasL6, hasL7, vtSlots);
        } else {
            HookGraphicsClPtr(l, false, false, false, vtSlots);
        }
        if (l4) {
            HookGraphicsClPtr(l4, true, false, false, vtSlots);
            ReleaseComRaw(l4);
        }
        if (l6) {
            HookGraphicsClPtr(l6, true, true, false, vtSlots);
            ReleaseComRaw(l6);
        }
        if (l7) {
            HookGraphicsClPtr(l7, true, true, true, vtSlots);
            ReleaseComRaw(l7);
        }
        ReleaseComRaw(l);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// Hooks de device (paridad Rust hook_device_locked / hook_device*_slots)
// ---------------------------------------------------------------------------
const GUID kIidId3d12Device15 = {0x76cff76f, 0x1e9b, 0x4450, {0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b}};
const GUID kIidId3d12Device16 = {0xb34a50dd, 0xe102, 0x428f, {0x82, 0xa0, 0x82, 0x29, 0x4a, 0x27, 0xbb, 0xe6}};
const GUID kIidId3d12Device17 = {0x42f64b44, 0x6264, 0x4a04, {0xb6, 0x44, 0x34, 0xff, 0x8d, 0x28, 0x0c, 0x1a}};

inline void HookDevQueryInterfaceSlot(void* obj) {
    if (!obj) return;
    HookSlot(t_devQueryInterface, obj, kUnknownQueryInterface, (void*)&Hk_DevQueryInterface);
}

void HookDevBaseSlots(void* ptr) {
    if (!ptr) return;
    HookSlot(t_devCreateCommandQueue, ptr, kDevCreateCommandQueue, (void*)&Hk_DevCreateCommandQueue);
    HookSlot(t_devCreateGraphicsPipelineState, ptr, kDevCreateGraphicsPipelineState,
             (void*)&Hk_DevCreateGraphicsPipelineState);
    HookSlot(t_devCreateComputePipelineState, ptr, kDevCreateComputePipelineState,
             (void*)&Hk_DevCreateComputePipelineState);
    HookSlot(t_devCreateCommandList, ptr, kDevCreateCommandList, (void*)&Hk_DevCreateCommandList);
    HookSlot(t_devCheckFeatureSupport, ptr, kDevCheckFeatureSupport, (void*)&Hk_DevCheckFeatureSupport);
    HookSlot(t_devCreateDescriptorHeap, ptr, kDevCreateDescriptorHeap, (void*)&Hk_DevCreateDescriptorHeap);
    HookSlot(t_devCreateRootSignature, ptr, kDevCreateRootSignature, (void*)&Hk_DevCreateRootSignature);
    HookSlot(t_devCreateConstantBufferView, ptr, kDevCreateConstantBufferView,
             (void*)&Hk_DevCreateConstantBufferView);
    HookSlot(t_devCreateShaderResourceView, ptr, kDevCreateShaderResourceView, (void*)&Hk_DevCreateShaderResourceView);
    HookSlot(t_devCreateUnorderedAccessView, ptr, kDevCreateUnorderedAccessView,
             (void*)&Hk_DevCreateUnorderedAccessView);
    HookSlot(t_devCreateCommittedResource, ptr, kDevCreateCommittedResource, (void*)&Hk_DevCreateCommittedResource);
    HookSlot(t_devCreatePlacedResource, ptr, kDevCreatePlacedResource, (void*)&Hk_DevCreatePlacedResource);
    HookSlot(t_devCreateReservedResource, ptr, kDevCreateReservedResource, (void*)&Hk_DevCreateReservedResource);
    HookSlot(t_devCreateCommandSignature, ptr, kDevCreateCommandSignature, (void*)&Hk_DevCreateCommandSignature);
}

void HookDev1Slots(void* ptr) {
    if (!ptr) return;
    HookDevBaseSlots(ptr);
    HookSlot(t_devCreatePipelineLibrary, ptr, kDevCreatePipelineLibrary, (void*)&Hk_DevCreatePipelineLibrary);
}

void HookDev2Slots(void* ptr) {
    if (!ptr) return;
    HookDev1Slots(ptr);
    HookSlot(t_devCreatePipelineState, ptr, kDevCreatePipelineState, (void*)&Hk_DevCreatePipelineState);
}

void HookDev4Slots(void* ptr) {
    if (!ptr) return;
    HookDev2Slots(ptr);
    HookSlot(t_devCreateCommandList1, ptr, kDevCreateCommandList1, (void*)&Hk_DevCreateCommandList1);
    HookSlot(t_devCreateCommittedResource1, ptr, kDevCreateCommittedResource1,
             (void*)&Hk_DevCreateCommittedResource1);
}

void HookDev8Slots(void* ptr) {
    if (!ptr) return;
    HookDev4Slots(ptr);
    HookSlot(t_devCreateCommittedResource2, ptr, kDevCreateCommittedResource2,
             (void*)&Hk_DevCreateCommittedResource2);
    HookSlot(t_devCreatePlacedResource1, ptr, kDevCreatePlacedResource1, (void*)&Hk_DevCreatePlacedResource1);
}

void HookDev9Slots(void* ptr) {
    if (!ptr) return;
    HookDev8Slots(ptr);
    HookSlot(t_devCreateCommandQueue1, ptr, kDevCreateCommandQueue1, (void*)&Hk_DevCreateCommandQueue1);
}

void HookDevice(void* obj) {
    if (!obj) return;
    try {
        ThreadBoolGuard guard(g_devQiGuard);
        ID3D12Device* dev = nullptr;
        if (FAILED(static_cast<IUnknown*>(obj)->QueryInterface(IID_PPV_ARGS(&dev))) || !dev) return;
        pin_self();
        // Nunca parchear la vtable de obj como device si el QI validado no
        // comparte puntero/vtable (interfaces DXGI/subobjetos intactas).
        const bool directOk = static_cast<void*>(dev) == obj || VtablePtrOf(dev) == VtablePtrOf(obj);

        HookDevQueryInterfaceSlot(dev);
        HookDevBaseSlots(dev);
        if (directOk) {
            HookDevQueryInterfaceSlot(obj);
            HookDevBaseSlots(obj);
        }

        ID3D12Device1* dev1 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev1))) && dev1) {
            HookDevQueryInterfaceSlot(dev1);
            HookDev1Slots(dev1);
            if (directOk) HookDev1Slots(obj);
            dev1->Release();
        }
        ID3D12Device2* dev2 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2) {
            HookDevQueryInterfaceSlot(dev2);
            HookDev2Slots(dev2);
            if (directOk) HookDev2Slots(obj);
            dev2->Release();
        }
        ID3D12Device4* dev4 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev4))) && dev4) {
            HookDevQueryInterfaceSlot(dev4);
            HookDev4Slots(dev4);
            if (directOk) HookDev4Slots(obj);
            dev4->Release();
        }
        ID3D12Device8* dev8 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev8))) && dev8) {
            HookDevQueryInterfaceSlot(dev8);
            HookDev8Slots(dev8);
            if (directOk) HookDev8Slots(obj);
            dev8->Release();
        }
        ID3D12Device9* dev9 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev9))) && dev9) {
            HookDevQueryInterfaceSlot(dev9);
            HookDev9Slots(dev9);
            if (directOk) HookDev9Slots(obj);
            dev9->Release();
        }
        // DirectX-Headers / Agility SDK Device10..17; heredan Device9.
        const GUID* devIids[] = {
            &IID_ID3D12Device10,          &IID_ID3D12Device11,          &IID_ID3D12Device12,
            &IID_ID3D12Device13,          &IID_ID3D12Device14,          &kIidId3d12Device15,
            &kIidId3d12Device16,          &kIidId3d12Device17,
        };
        for (const GUID* iid : devIids) {
            void* dq = nullptr;
            if (SUCCEEDED(static_cast<IUnknown*>(dev)->QueryInterface(*iid, &dq)) && dq) {
                HookDevQueryInterfaceSlot(dq);
                HookDev9Slots(dq);
                if (directOk) HookDev9Slots(obj);
                ReleaseComRaw(dq);
            }
        }

        // Deteccion de capacidades reales del dispositivo (para Lower16Bytecode del PS).
        try {
            auto cf = ORIG(t_devCheckFeatureSupport, dev, decltype(&Hk_DevCheckFeatureSupport));
            if (cf) {
                D3D12_FEATURE_DATA_SHADER_MODEL sm{};
                sm.HighestShaderModel = D3D_SHADER_MODEL_6_5;
                const HRESULT qsm = cf(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
                const unsigned smv = SUCCEEDED(qsm) ? static_cast<unsigned>(sm.HighestShaderModel) : 0u;
                char smMsg[160];
                snprintf(smMsg, sizeof smMsg, "GPU: shader model detectado=0x%x (consulta 6.5, hr=0x%08x)", smv,
                         static_cast<unsigned>(qsm));
                mh::DiagLog("info", smMsg);
                D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4{};
                const HRESULT qhr = cf(dev, D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4));
                const bool supp = SUCCEEDED(qhr) && o4.Native16BitShaderOpsSupported != FALSE;
                mh::emu::SetDeviceNative16(dev, supp);
                mh::DiagLog("info", std::string("GPU: Native16BitShaderOpsSupported=") + (supp ? "1" : "0"));
            }
        } catch (...) {
        }
        // Hito 7 Fase 2: precargar pso_cache.bin v2 y pipeline_lib.bin en RAM.
        mh::emu::OnDeviceCreated(dev);
        dev->Release();
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// ID3D12DeviceFactory / ID3D12SDKConfiguration1 (rutas de creacion sin pasar
// por D3D12CreateDevice; patron refs/SCSKiller/proxy/proxy.cpp:6507-6599).
// ---------------------------------------------------------------------------
void HookSdkConfig(void* obj);

HRESULT STDMETHODCALLTYPE Hk_FactoryCreateDevice(ID3D12DeviceFactory* self, IUnknown* adapter,
                                                 D3D_FEATURE_LEVEL FeatureLevel, REFIID riid, void** ppvDevice) {
    auto o = ORIG(t_facCreateDevice, self, decltype(&Hk_FactoryCreateDevice));
    if (!o) return E_FAIL;
    HRESULT hr = o(self, adapter, FeatureLevel, riid, ppvDevice);
    if (FAILED(hr) && FeatureLevel == D3D_FEATURE_LEVEL_12_2) {
        const HRESULT hr121 = o(self, adapter, D3D_FEATURE_LEVEL_12_1, riid, ppvDevice);
        char msg[160];
        snprintf(msg, sizeof msg, "DeviceFactory::CreateDevice(12_2) fallo 0x%08x, reintento 12_1 -> 0x%08x",
                 (unsigned)hr, (unsigned)hr121);
        mh::DiagLog("warn", msg);
        if (SUCCEEDED(hr121)) {
            hr = hr121;
            mh::emu::SetSpoof122(true);
        }
    }
    if (SUCCEEDED(hr) && ppvDevice && *ppvDevice) HookDevice(*ppvDevice);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hk_SdkCreateDeviceFactory(ID3D12SDKConfiguration1* self, UINT SDKVersion, LPCSTR SDKPath,
                                                    REFIID riid, void** ppvFactory) {
    auto o = ORIG(t_sdkCreateDeviceFactory, self, decltype(&Hk_SdkCreateDeviceFactory));
    if (!o) return E_FAIL;
    const HRESULT hr = o(self, SDKVersion, SDKPath, riid, ppvFactory);
    if (SUCCEEDED(hr) && ppvFactory && *ppvFactory) HookFactory(*ppvFactory);
    return hr;
}

void HookFactory(void* obj) {
    if (!obj) return;
    try {
        ID3D12DeviceFactory* f = nullptr;
        if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&f))) || !f) return;
        pin_self();
        HookSlot(t_facCreateDevice, f, kFactoryCreateDevice, (void*)&Hk_FactoryCreateDevice);
        if (obj == static_cast<void*>(f) || VtablePtrOf(obj) == VtablePtrOf(f))
            HookSlot(t_facCreateDevice, obj, kFactoryCreateDevice, (void*)&Hk_FactoryCreateDevice);
        f->Release();
    } catch (...) {
    }
}

void HookSdkConfig(void* obj) {
    if (!obj) return;
    try {
        ID3D12SDKConfiguration1* c = nullptr;
        if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&c))) || !c) return;
        pin_self();
        HookSlot(t_sdkCreateDeviceFactory, c, kSdkCreateDeviceFactory, (void*)&Hk_SdkCreateDeviceFactory);
        if (obj == static_cast<void*>(c) || VtablePtrOf(obj) == VtablePtrOf(c))
            HookSlot(t_sdkCreateDeviceFactory, obj, kSdkCreateDeviceFactory, (void*)&Hk_SdkCreateDeviceFactory);
        c->Release();
    } catch (...) {
    }
}

}  // namespace

#ifdef MESH_HYBRID_TEST_HOOK_API
// API de pruebas unitarias sin GPU (solo se compila en mesh_registry_tests):
// expone los hooks reales de proxy.cpp para validar paridad Rust.
namespace mh::proxy_test {

namespace {
SlotTab g_testSlotTab;
}

void HookCommandList(void* obj) { ::HookCommandList(obj); }
void HookDevice(void* obj) { ::HookDevice(obj); }
void HookQueue(void* obj) { ::HookQueue(obj, D3D12_COMMAND_LIST_TYPE_DIRECT); }
void HookFactory(void* obj) { ::HookFactory(obj); }
void HookSdkConfig(void* obj) { ::HookSdkConfig(obj); }
void EnsureCommandListHooked(void* obj) { ::EnsureCommandListHooked(obj); }
void HookDevQueryInterfaceSlot(void* obj) { ::HookDevQueryInterfaceSlot(obj); }
bool ClCoreHooksInstalled(void* obj) { return ::ClCoreHooksInstalled(obj); }
bool ClBarrierSlotHooked(void* obj) {
    if (!obj) return false;
    void** vt = static_cast<void**>(::VtablePtrOf(obj));
    return vt && ::LoadPtrAtomic(vt + ::kClBarrier) == reinterpret_cast<void*>(&::Hk_ClBarrier);
}
bool RiidIsDeviceQi(const GUID& g) { return ::RiidIsDeviceQi(g); }
bool RiidIsHookableClQi(const GUID& g) { return ::RiidIsHookableClQi(g); }
void ScanBarrierGroupsForTest(const D3D12_BARRIER_GROUP* groups, UINT numGroups) {
    ::ScanBarrierGroups(groups, numGroups);
}
void ResetTraceClStateForTest() { ::ResetTraceClStateForTest(); }
std::string FormatClTraceLineForTest(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter,
                                     uint32_t type, bool hasList6, bool hasList7, bool hooked) {
    return ::FormatClTraceLine(event, cl, vtBefore, vtAfter, type, hasList6, hasList7, hooked);
}
void EmitClTraceForTest(const char* event, void* cl, uintptr_t vtBefore, uintptr_t vtAfter, uint32_t type,
                        bool hasList6, bool hasList7, bool hooked) {
    ::EmitClTrace(event, cl, vtBefore, vtAfter, type, hasList6, hasList7, hooked);
}

void HookSlotTest(void* obj, int slot, void* hook) { HookSlot(g_testSlotTab, obj, slot, hook); }
void* OrigForTest(void* obj) { return OrigFor(g_testSlotTab, obj); }
void HookDevCreateCommandSignatureSlotForTest(void* obj) {
    if (!obj) return;
    HookSlot(t_devCreateCommandSignature, obj, kDevCreateCommandSignature,
             (void*)&::Hk_DevCreateCommandSignature);
}
void HookClExecuteIndirectSlotForTest(void* obj) {
    if (!obj) return;
    HookSlot(t_clExecuteIndirect, obj, kClExecuteIndirect, (void*)&::Hk_ClExecuteIndirect);
}
mh::emu::EmuClOps GetClOpsForTest(void* cl) {
    return ::GetClOpsCached(static_cast<ID3D12GraphicsCommandList*>(cl));
}
void InvalidateClOpsForTest(void* cl) { ::InvalidateClOps(cl); }
int SlotTabDynamicCount() {
    return static_cast<int>(g_testSlotTab.dynamicCount.load(std::memory_order_acquire));
}
bool SlotTabHookPublished() {
    return g_testSlotTab.hook.load(std::memory_order_acquire) != nullptr &&
           g_testSlotTab.canonicalOrig.load(std::memory_order_acquire) != nullptr;
}
uint64_t VirtualProtectCallCount() { return ::g_virtualProtectCalls.load(std::memory_order_acquire); }
void ResetVirtualProtectCallCount() { ::g_virtualProtectCalls.store(0, std::memory_order_release); }
void UnregisterVtableTest(void* vt) { UnregisterVtable(g_testSlotTab, vt); }
void UnregisterClVtableTest(void* vt) { ::UnregisterClVtable(vt); }
void ResetSlotTabTest() {
    std::lock_guard<std::mutex> lk(::g_hookMu);
    {
        std::lock_guard<std::mutex> dlk(g_testSlotTab.dynMu);
        g_testSlotTab.dynamic.clear();
    }
    g_testSlotTab.slot.store(-1, std::memory_order_relaxed);
    g_testSlotTab.hook.store(nullptr, std::memory_order_relaxed);
    g_testSlotTab.canonicalOrig.store(nullptr, std::memory_order_relaxed);
    g_testSlotTab.dynamicCount.store(0, std::memory_order_release);
    g_testSlotTab.warnedUnknown.store(false, std::memory_order_relaxed);
}

}  // namespace mh::proxy_test
#endif

// ---------------------------------------------------------------------------
// Exports implementados localmente (el resto son thunks MASM)
// ---------------------------------------------------------------------------
extern "C" HRESULT WINAPI Proxy_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel,
                                                  REFIID riid, void** ppDevice) {
    if (!EnsureRealLoaded() || !g_createDevice) return E_NOTIMPL;
    HRESULT hr = g_createDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice);
    if (FAILED(hr) && MinimumFeatureLevel == D3D_FEATURE_LEVEL_12_2) {
        const HRESULT hr121 = g_createDevice(pAdapter, D3D_FEATURE_LEVEL_12_1, riid, ppDevice);
        char msg[200];
        snprintf(msg, sizeof msg, "D3D12CreateDevice(12_2) fallo 0x%08x, reintento 12_1 -> 0x%08x", (unsigned)hr,
                 (unsigned)hr121);
        mh::DiagLog("warn", msg);
        if (hr == E_INVALIDARG) {
            mh::DiagLog("warn",
                        "D3D12 runtime no conoce feature level 12_2 (Windows antiguo o Agility SDK no cargado)");
        }
        if (SUCCEEDED(hr121)) {
            hr = hr121;
            mh::emu::SetSpoof122(true);
        }
    }
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) HookDevice(*ppDevice);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_D3D12GetInterface(REFCLSID rclsid, REFIID riid, void** ppvDebug) {
    if (!EnsureRealLoaded() || !g_getInterface) return E_NOINTERFACE;
    const HRESULT hr = g_getInterface(rclsid, riid, ppvDebug);
    if (FAILED(hr) || !ppvDebug || !*ppvDebug) return hr;
    if (IsEqualCLSID(rclsid, CLSID_D3D12DeviceFactory)) {
        HookFactory(*ppvDebug);
    } else if (IsEqualCLSID(rclsid, CLSID_D3D12SDKConfiguration)) {
        HookSdkConfig(*ppvDebug);
    }
    return hr;
}

extern "C" HRESULT WINAPI Proxy_D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* pRootSignature,
                                                            D3D_ROOT_SIGNATURE_VERSION Version, ID3DBlob** ppBlob,
                                                            ID3DBlob** ppErrorBlob) {
    if (!EnsureRealLoaded() || !g_serializeRS) return E_NOTIMPL;
    const HRESULT hr = g_serializeRS(pRootSignature, Version, ppBlob, ppErrorBlob);
    if (SUCCEEDED(hr) && pRootSignature && ppBlob && *ppBlob) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC v{};
        v.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        v.Desc_1_0 = *pRootSignature;
        mh::track::OnSignatureBlobSerialized((*ppBlob)->GetBufferPointer(), (*ppBlob)->GetBufferSize(), &v);
    }
    return hr;
}

extern "C" HRESULT WINAPI Proxy_D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* pRootSignature, ID3DBlob** ppBlob, ID3DBlob** ppErrorBlob) {
    if (!EnsureRealLoaded() || !g_serializeVRS) return E_NOTIMPL;
    const HRESULT hr = g_serializeVRS(pRootSignature, ppBlob, ppErrorBlob);
    if (SUCCEEDED(hr) && pRootSignature && ppBlob && *ppBlob)
        mh::track::OnSignatureBlobSerialized((*ppBlob)->GetBufferPointer(), (*ppBlob)->GetBufferSize(), pRootSignature);
    return hr;
}

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------
BOOL WINAPI DllMain(HMODULE mod, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        g_self = mod;
        // Hito 4.1: ShouldDeferRealLoad ya NO rechaza la carga del proxy (FALSE);
        // solo difiere la carga del System32\d3d12.dll al primer export.
        g_deferredRealLoad = ShouldDeferRealLoad();

        // Marcador temprano sincrono (solo Win32 + stack): deja evidencia en
        // capture.jsonl aunque el proceso muera antes de cualquier export.
        wchar_t logDir[2048];
        wchar_t modulePath[2048];
        const bool haveLogDir = EarlyResolveLogDir(mod, logDir, 2048);
        modulePath[0] = L'\0';
        GetModuleFileNameW(mod, modulePath, 2048);
        if (haveLogDir) {
            mh::crash::SetLogDir(logDir);
            EarlyWriteAttachMarker(logDir, modulePath, g_deferredRealLoad);
        } else {
            mh::crash::SetLogDir(L"");
        }
        // Crash handler en DLL_PROCESS_ATTACH (MESH_HYBRID_NO_CRASH_HANDLER=1 lo desactiva).
        mh::crash::InstallCrashHandler();

        if (!g_deferredRealLoad) {
            // Carga real + resolucion de TODOS los exports sin inicializar
            // logging (evita std::wstring/file I/O bajo loader lock).
            EnsureRealLoaded(false);
        }
        return TRUE;
    }
    if (reason == DLL_PROCESS_DETACH) {
        // M3: flush best-effort y stop sin join ni locks bajo loader lock.
        mh::LogShutdownNoJoin();
    }
    return TRUE;
}
