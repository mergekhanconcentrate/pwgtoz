// free signals: https://194-242-56-10.sslip.io/m/gh
// src/dxil/dxc_com.cpp — carga de dxcompiler.dll/dxil.dll por COM.
// Autodeteccion: MESH_HYBRID_DXC_DIR, dir del modulo, dir del exe host,
// LoadLibraryW("dxcompiler.dll") y fallbacks (third_party\dxc + Windows Kits).
#include "dxc_com.h"

#include <windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <oaidl.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <system_error>

#ifdef MESH_HYBRID_WITH_DXC
#include <dxcapi.h>
#endif

namespace mh::dxil::dxc {
namespace {

constexpr std::int32_t kHrFail = static_cast<std::int32_t>(0x80004005L);

std::string FormatHr(std::int32_t hr) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned int>(hr));
    return buf;
}

#ifdef MESH_HYBRID_WITH_DXC

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    ~Com() {
        if (p) p->Release();
    }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    T* operator->() const { return p; }
    T* get() const { return p; }
    T** put() { return &p; }
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
};

std::wstring GetEnvW(const wchar_t* name) {
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need <= 1) return L"";
    std::wstring v(static_cast<size_t>(need), L'\0');
    const DWORD got = GetEnvironmentVariableW(name, v.data(), need);
    if (got == 0 || got >= need) return L"";
    v.resize(static_cast<size_t>(got));
    return v;
}

std::wstring LowerPathKey(std::wstring s) {
    if (s.empty()) return s;
    const int n = static_cast<int>(s.size());
    const int need = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.c_str(), n, nullptr, 0,
                                   nullptr, nullptr, 0);
    if (need <= 0) return s;
    std::wstring out(static_cast<size_t>(need), L'\0');
    const int got = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.c_str(), n, out.data(), need,
                                  nullptr, nullptr, 0);
    if (got <= 0) return s;
    out.resize(static_cast<size_t>(got));
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::wstring NormalizeDir(const std::wstring& dir) {
    if (dir.empty()) return L"";
    const DWORD need = GetFullPathNameW(dir.c_str(), 0, nullptr, nullptr);
    std::wstring full;
    if (need != 0) {
        std::vector<wchar_t> buf(static_cast<size_t>(need), L'\0');
        const DWORD got = GetFullPathNameW(dir.c_str(), need, buf.data(), nullptr);
        if (got != 0 && got < need) full.assign(buf.data(), static_cast<size_t>(got));
    }
    if (full.empty()) full = dir;
    for (wchar_t& ch : full) {
        if (ch == L'/') ch = L'\\';
    }
    while (full.size() > 1 && full.back() == L'\\') {
        if (full.size() == 3 && full[1] == L':') break;  // "C:\"
        full.pop_back();
    }
    return full;
}

std::wstring DirKey(const std::wstring& dir) {
    return LowerPathKey(NormalizeDir(dir));
}

std::wstring JoinPathW(const std::wstring& dir, const wchar_t* leaf) {
    if (dir.empty()) return leaf ? std::wstring(leaf) : std::wstring();
    std::wstring out = dir;
    if (out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    if (leaf) out += leaf;
    return out;
}

bool FileExistsW(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

HMODULE LoadDllW(const std::wstring& path) {
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) m = LoadLibraryW(path.c_str());
    return m;
}

std::wstring ModuleDirOf(HMODULE module) {
    wchar_t buf[32768];
    const DWORD cap = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    const DWORD n = GetModuleFileNameW(module, buf, cap);
    if (n == 0 || n >= cap) return L"";
    std::wstring s(buf, static_cast<size_t>(n));
    const size_t slash = s.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"";
    if (slash == 0) return L"\\";
    if (slash == 2 && s[1] == L':') return s.substr(0, slash + 1);  // "C:\"
    return s.substr(0, slash);
}

std::wstring CurrentModuleDirW() {
    HMODULE self = nullptr;
    const BOOL ok = GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(reinterpret_cast<const void*>(&CurrentModuleDirW)), &self);
    if (!ok || !self) return L"";
    return ModuleDirOf(self);
}

std::vector<std::wstring> WindowsKitsDirs() {
    std::vector<std::wstring> found;
    auto collectBin = [&](const std::wstring& binRoot) {
        if (binRoot.empty()) return;
        std::error_code ec;
        std::filesystem::directory_iterator it(std::filesystem::path(binRoot), ec);
        if (ec) return;
        const std::filesystem::directory_iterator end;
        while (it != end) {
            std::error_code dirEc;
            if (it->is_directory(dirEc) && !dirEc) {
                const std::wstring cand = (it->path() / L"x64").wstring();
                if (FileExistsW(JoinPathW(cand, L"dxcompiler.dll"))) found.push_back(cand);
            }
            it.increment(ec);
            if (ec) break;
        }
    };
    const std::wstring sdkDir = GetEnvW(L"WindowsSdkDir");
    if (!sdkDir.empty()) collectBin(JoinPathW(NormalizeDir(sdkDir), L"bin"));
    const std::wstring pf86 = GetEnvW(L"ProgramFiles(x86)");
    if (!pf86.empty()) {
        const std::wstring kitsBin = JoinPathW(JoinPathW(NormalizeDir(pf86), L"Windows Kits"), L"10\\bin");
        collectBin(kitsBin);
    }
    std::sort(found.begin(), found.end(),
              [](const std::wstring& a, const std::wstring& b) { return a > b; });
    found.erase(std::unique(found.begin(), found.end()), found.end());
    // Fallback fijo de Windows Kits usado por los scripts de benchmark.
    found.push_back(L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64");
    return found;
}

struct DxcModules {
    HMODULE comp = nullptr;
    HMODULE dxil = nullptr;
    DxcCreateInstanceProc create_comp = nullptr;
    DxcCreateInstanceProc create_dxil = nullptr;
    bool loaded = false;
    std::string err;
};

std::once_flag g_loadOnce;
DxcModules g_mods;

void LoadModules() {
    try {
        const std::wstring envDir = GetEnvW(L"MESH_HYBRID_DXC_DIR");
        const std::wstring moduleDir = CurrentModuleDirW();
        const std::wstring exeDir = ModuleDirOf(nullptr);

        std::vector<std::wstring> attempted;
        std::string lastErr = "no dxcompiler.dll candidate found";

        auto tryDir = [&](const std::wstring& rawDir) -> bool {
            const std::wstring key = DirKey(rawDir);
            if (key.empty()) return false;
            for (const std::wstring& a : attempted) {
                if (a == key) return false;
            }
            attempted.push_back(key);
            const std::wstring dir = NormalizeDir(rawDir);
            const std::wstring compPath = JoinPathW(dir, L"dxcompiler.dll");
            if (!FileExistsW(compPath)) return false;

            HMODULE dxil = nullptr;
            const std::wstring dxilPath = JoinPathW(dir, L"dxil.dll");
            if (FileExistsW(dxilPath)) dxil = LoadDllW(dxilPath);  // opcional, no fatal
            HMODULE comp = LoadDllW(compPath);
            if (!comp) {
                if (dxil) FreeLibrary(dxil);
                lastErr = "failed to load dxcompiler.dll";
                return false;
            }
            FARPROC pc = GetProcAddress(comp, "DxcCreateInstance");
            if (!pc) {
                if (dxil) FreeLibrary(dxil);
                FreeLibrary(comp);
                lastErr = "dxcompiler.dll has no DxcCreateInstance";
                return false;
            }
            DxcCreateInstanceProc createComp = reinterpret_cast<DxcCreateInstanceProc>(pc);
            DxcCreateInstanceProc createDxil = createComp;
            if (dxil) {
                FARPROC pd = GetProcAddress(dxil, "DxcCreateInstance");
                if (pd) createDxil = reinterpret_cast<DxcCreateInstanceProc>(pd);
            }
            g_mods.comp = comp;
            g_mods.dxil = dxil;
            g_mods.create_comp = createComp;
            g_mods.create_dxil = createDxil;
            g_mods.loaded = true;
            g_mods.err.clear();
            return true;
        };

        // Pasos 1-3: MESH_HYBRID_DXC_DIR, directorio del modulo y del exe host.
        std::vector<std::wstring> early;
        if (!envDir.empty()) early.push_back(envDir);
        if (!moduleDir.empty()) early.push_back(moduleDir);
        if (!exeDir.empty()) early.push_back(exeDir);
        for (const std::wstring& dir : early) {
            if (tryDir(dir)) return;
        }

        // Paso 4: LoadLibraryW("dxcompiler.dll") con busqueda estandar (PATH/CWD).
        HMODULE probe = LoadLibraryW(L"dxcompiler.dll");
        if (probe) {
            const std::wstring loadedDir = ModuleDirOf(probe);
            const std::wstring key = DirKey(loadedDir);
            bool duplicate = key.empty();
            if (!duplicate) {
                for (const std::wstring& a : attempted) {
                    if (a == key) {
                        duplicate = true;
                        break;
                    }
                }
            }
            if (duplicate) {
                FreeLibrary(probe);
            } else {
                attempted.push_back(key);
                const std::wstring dir = NormalizeDir(loadedDir);
                HMODULE dxil = nullptr;
                const std::wstring dxilPath = JoinPathW(dir, L"dxil.dll");
                if (FileExistsW(dxilPath)) dxil = LoadDllW(dxilPath);
                FARPROC pc = GetProcAddress(probe, "DxcCreateInstance");
                if (!pc) {
                    if (dxil) FreeLibrary(dxil);
                    FreeLibrary(probe);
                    lastErr = "dxcompiler.dll has no DxcCreateInstance";
                } else {
                    DxcCreateInstanceProc createComp = reinterpret_cast<DxcCreateInstanceProc>(pc);
                    DxcCreateInstanceProc createDxil = createComp;
                    if (dxil) {
                        FARPROC pd = GetProcAddress(dxil, "DxcCreateInstance");
                        if (pd) createDxil = reinterpret_cast<DxcCreateInstanceProc>(pd);
                    }
                    g_mods.comp = probe;
                    g_mods.dxil = dxil;
                    g_mods.create_comp = createComp;
                    g_mods.create_dxil = createDxil;
                    g_mods.loaded = true;
                    g_mods.err.clear();
                    return;
                }
            }
        }

        // Paso 5: fallbacks third_party\dxc y Windows Kits (version descendente).
        std::vector<std::wstring> late;
        late.push_back(L"third_party\\dxc\\bin\\x64");
        late.push_back(L"third_party\\dxc\\bin");
        late.push_back(L"third_party\\dxc");
        for (const std::wstring& dir : WindowsKitsDirs()) late.push_back(dir);
        for (const std::wstring& dir : late) {
            if (tryDir(dir)) return;
        }

        g_mods.loaded = false;
        g_mods.err = lastErr;
    } catch (...) {
        g_mods.err = "exception loading dxcompiler.dll";
        g_mods.loaded = false;
    }
}

const DxcModules* Mods(std::string* err) {
    std::call_once(g_loadOnce, []() { LoadModules(); });
    if (!g_mods.loaded) {
        if (err) *err = g_mods.err.empty() ? "dxcompiler.dll unavailable" : g_mods.err;
        return nullptr;
    }
    return &g_mods;
}

template <class T>
bool CreateInstance(DxcCreateInstanceProc fn, REFCLSID clsid, REFIID iid, Com<T>& out,
                    std::int32_t* out_hr, std::string* err, const char* what) {
    if (!fn) {
        if (out_hr) *out_hr = kHrFail;
        if (err) *err = std::string("DxcCreateInstance unavailable for ") + what;
        return false;
    }
    void* p = nullptr;
    HRESULT hr = fn(clsid, iid, &p);
    if (FAILED(hr) || !p) {
        if (p) static_cast<IUnknown*>(p)->Release();
        if (out_hr) *out_hr = FAILED(hr) ? static_cast<std::int32_t>(hr) : kHrFail;
        if (err) *err = std::string("DxcCreateInstance(") + what + ") failed " + FormatHr(*out_hr);
        return false;
    }
    out.p = static_cast<T*>(p);
    return true;
}

std::string BlobText(IDxcBlob* blob) {
    if (!blob) return {};
    const char* p = static_cast<const char*>(blob->GetBufferPointer());
    size_t n = blob->GetBufferSize();
    if (!p || n == 0) return {};
    while (n > 0 && p[n - 1] == '\0') --n;
    return std::string(p, n);
}

std::vector<uint8_t> BlobBytes(IDxcBlob* blob) {
    std::vector<uint8_t> out;
    if (!blob) return out;
    const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    size_t n = blob->GetBufferSize();
    if (p && n) out.assign(p, p + n);
    return out;
}

std::string ErrorsOf(IDxcOperationResult* op) {
    if (!op) return {};
    Com<IDxcBlobEncoding> errBlob;
    if (SUCCEEDED(op->GetErrorBuffer(errBlob.put())) && errBlob.get()) return BlobText(errBlob.get());
    return {};
}

std::int32_t CheckOpStatus(IDxcOperationResult* op, std::string* err, const char* what) {
    if (!op) {
        if (err) *err = std::string(what) + ": null operation result";
        return kHrFail;
    }
    HRESULT callHr = S_OK;
    HRESULT st = S_OK;
    callHr = op->GetStatus(&st);
    if (FAILED(callHr)) st = callHr;
    if (SUCCEEDED(st)) return 0;
    std::int32_t hr = static_cast<std::int32_t>(st);
    std::string text = ErrorsOf(op);
    if (err) {
        if (!text.empty())
            *err = text;
        else
            *err = std::string(what) + " failed " + FormatHr(hr);
    }
    return hr;
}

std::int32_t GetResultBlob(IDxcOperationResult* op, Com<IDxcBlob>& out, std::string* err, const char* what) {
    std::int32_t hr = CheckOpStatus(op, err, what);
    if (hr != 0) return hr;
    HRESULT r = op->GetResult(out.put());
    if (FAILED(r) || !out.get()) {
        if (err) *err = std::string(what) + ": no result blob";
        return FAILED(r) ? static_cast<std::int32_t>(r) : kHrFail;
    }
    return 0;
}

#endif  // MESH_HYBRID_WITH_DXC

}  // namespace

std::int32_t Disassemble(const std::vector<uint8_t>& container, std::string* out_ll, std::string* err) {
    if (out_ll) out_ll->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        if (container.empty()) {
            if (err) *err = "disassemble: empty bytecode";
            return static_cast<std::int32_t>(0x80070057L);
        }
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        Com<IDxcCompiler3> comp;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), comp, &hr, err,
                            "compiler3"))
            return hr;
        DxcBuffer buf{};
        buf.Ptr = container.data();
        buf.Size = container.size();
        buf.Encoding = 0;
        Com<IDxcResult> res;
        HRESULT callHr = comp->Disassemble(&buf, __uuidof(IDxcResult), reinterpret_cast<void**>(res.put()));
        if (FAILED(callHr) || !res.get()) {
            if (err) *err = "Disassemble failed " + FormatHr(static_cast<std::int32_t>(callHr));
            return FAILED(callHr) ? static_cast<std::int32_t>(callHr) : kHrFail;
        }
        Com<IDxcBlob> blob;
        hr = GetResultBlob(static_cast<IDxcOperationResult*>(res.get()), blob, err, "disassemble");
        if (hr != 0) return hr;
        if (out_ll) *out_ll = BlobText(blob.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in Disassemble";
        return kHrFail;
    }
#else
    (void)container;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

std::int32_t Assemble(const std::string& ll, std::vector<uint8_t>* out_blob, std::string* err) {
    if (out_blob) out_blob->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        if (ll.size() > 0xFFFFFFFFull) {
            if (err) *err = "assemble: LLVM text too large";
            return static_cast<std::int32_t>(0x80070057L);
        }
        Com<IDxcLibrary> lib;
        Com<IDxcAssembler> assembler;
        Com<IDxcValidator> validator;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcLibrary, __uuidof(IDxcLibrary), lib, &hr, err, "library"))
            return hr;
        if (!CreateInstance(mods->create_comp, CLSID_DxcAssembler, __uuidof(IDxcAssembler), assembler, &hr, err,
                            "assembler"))
            return hr;
        if (!CreateInstance(mods->create_dxil, CLSID_DxcValidator, __uuidof(IDxcValidator), validator, &hr, err,
                            "validator"))
            return hr;
        Com<IDxcBlobEncoding> src;
        HRESULT cb = lib->CreateBlobWithEncodingFromPinned(
            ll.data(), static_cast<UINT32>(ll.size()), DXC_CP_UTF8, src.put());
        if (FAILED(cb) || !src.get()) {
            if (err) *err = "CreateBlob failed " + FormatHr(static_cast<std::int32_t>(cb));
            return FAILED(cb) ? static_cast<std::int32_t>(cb) : kHrFail;
        }
        Com<IDxcOperationResult> asmOp;
        HRESULT ah = assembler->AssembleToContainer(src.get(), asmOp.put());
        if (FAILED(ah)) {
            std::string detail = ErrorsOf(asmOp.get());
            if (err) *err = "assembly failed " + FormatHr(static_cast<std::int32_t>(ah)) +
                            (detail.empty() ? "" : ": " + detail);
            return static_cast<std::int32_t>(ah);
        }
        Com<IDxcBlob> container;
        hr = GetResultBlob(asmOp.get(), container, err, "assembly");
        if (hr != 0) return hr;
        Com<IDxcOperationResult> valOp;
        HRESULT vh = validator->Validate(container.get(), DxcValidatorFlags_InPlaceEdit, valOp.put());
        if (FAILED(vh)) {
            std::string detail = ErrorsOf(valOp.get());
            if (err) *err = "validation failed " + FormatHr(static_cast<std::int32_t>(vh)) +
                            (detail.empty() ? "" : ": " + detail);
            return static_cast<std::int32_t>(vh);
        }
        hr = CheckOpStatus(valOp.get(), err, "validation");
        if (hr != 0) {
            if (err && !err->empty() && err->rfind("validation", 0) != 0) *err = "validation failed: " + *err;
            return hr;
        }
        if (out_blob) *out_blob = BlobBytes(container.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in Assemble";
        return kHrFail;
    }
#else
    (void)ll;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

std::int32_t CompileHlsl(const std::string& hlsl, const std::wstring& target,
                         std::vector<uint8_t>* out_blob, std::string* err) {
    if (out_blob) out_blob->clear();
#ifdef MESH_HYBRID_WITH_DXC
    try {
        const DxcModules* mods = Mods(err);
        if (!mods) return kHrFail;
        if (hlsl.size() > 0xFFFFFFFFull) {
            if (err) *err = "compile: HLSL too large";
            return static_cast<std::int32_t>(0x80070057L);
        }
        Com<IDxcLibrary> lib;
        Com<IDxcCompiler3> comp;
        std::int32_t hr = 0;
        if (!CreateInstance(mods->create_comp, CLSID_DxcLibrary, __uuidof(IDxcLibrary), lib, &hr, err, "library"))
            return hr;
        if (!CreateInstance(mods->create_comp, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), comp, &hr, err,
                            "compiler3"))
            return hr;
        Com<IDxcBlobEncoding> src;
        HRESULT cb = lib->CreateBlobWithEncodingFromPinned(
            hlsl.data(), static_cast<UINT32>(hlsl.size()), DXC_CP_UTF8, src.put());
        if (FAILED(cb) || !src.get()) {
            if (err) *err = "CreateBlob failed " + FormatHr(static_cast<std::int32_t>(cb));
            return FAILED(cb) ? static_cast<std::int32_t>(cb) : kHrFail;
        }
        const wchar_t* targetArg = target.c_str();
        const wchar_t* args[] = {L"-T", targetArg, L"-E", L"main", L"-O3"};
        DxcBuffer buf{};
        buf.Ptr = src->GetBufferPointer();
        buf.Size = src->GetBufferSize();
        buf.Encoding = DXC_CP_UTF8;
        Com<IDxcResult> res;
        HRESULT ch = comp->Compile(&buf, args, static_cast<UINT32>(sizeof(args) / sizeof(args[0])), nullptr,
                                   __uuidof(IDxcResult), reinterpret_cast<void**>(res.put()));
        if (FAILED(ch) || !res.get()) {
            if (err) *err = "compile call failed " + FormatHr(static_cast<std::int32_t>(ch));
            return FAILED(ch) ? static_cast<std::int32_t>(ch) : kHrFail;
        }
        Com<IDxcBlob> blob;
        hr = GetResultBlob(static_cast<IDxcOperationResult*>(res.get()), blob, err, "compile");
        if (hr != 0) return hr;
        if (out_blob) *out_blob = BlobBytes(blob.get());
        return 0;
    } catch (...) {
        if (err) *err = "exception in CompileHlsl";
        return kHrFail;
    }
#else
    (void)hlsl;
    (void)target;
    if (err) *err = "mesh_dxil built without MESH_HYBRID_WITH_DXC";
    return kHrFail;
#endif
}

}  // namespace mh::dxil::dxc
