#include "ms_meta.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "sha256.h"

#ifdef MESH_HYBRID_WITH_DXC
#include <windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <oaidl.h>
#include <dxcapi.h>
#endif

namespace mh::emu {
namespace {

#ifdef MESH_HYBRID_WITH_DXC
// RAII minimo para interfaces COM de DXC: libera tambien si una llamada falla
// devolviendo una interfaz no nula.
template <typename T>
class ComRef {
public:
    ComRef() = default;
    ~ComRef() { Reset(); }
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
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

private:
    T* p_ = nullptr;
};
#endif

std::string Trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool StartsWith(const std::string& s, const char* p) {
    const size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

// Devuelve el id "!N" del primer token !N de s (o npos).
bool FirstMdRef(const std::string& s, uint32_t& out) {
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '!') {
            if (i + 1 < s.size() && s[i + 1] == '{') {
                ++i;
                continue;
            }
            size_t j = i + 1;
            while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
            if (j > i + 1) {
                out = static_cast<uint32_t>(std::strtoul(s.substr(i + 1, j - i - 1).c_str(), nullptr, 10));
                return true;
            }
        }
        ++i;
    }
    return false;
}

// Extrae lo que hay dentro de !{ ... } (si no, devuelve s tal cual recortado).
std::string UnwrapList(const std::string& s) {
    const std::string t = Trim(s);
    if (t.size() >= 3 && t[0] == '!' && t[1] == '{' && t.back() == '}') return t.substr(2, t.size() - 3);
    if (t.size() >= 2 && t.front() == '{' && t.back() == '}') return t.substr(1, t.size() - 2);
    return t;
}

// Divide por comas de nivel superior (respetando {}, [] y cadenas "...").
std::vector<std::string> SplitTopLevel(const std::string& s) {
    std::vector<std::string> out;
    int depth = 0;
    bool inStr = false;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inStr) {
            if (c == '\\' && i + 1 < s.size()) {
                ++i;
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
        } else if (c == '{' || c == '[' || c == '(') {
            ++depth;
        } else if (c == '}' || c == ']' || c == ')') {
            if (depth > 0) --depth;
        } else if (c == ',' && depth == 0) {
            out.push_back(Trim(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    const std::string last = Trim(s.substr(start));
    if (!last.empty() || !out.empty()) out.push_back(last);
    return out;
}

bool ParseInt(const std::string& elem, long long& out) {
    const std::string t = Trim(elem);
    // Acepta "i32 128", "i64 4", "i16 2", o un entero suelto.
    size_t p = 0;
    while (p < t.size() && t[p] != ' ' && t[p] != '\t') ++p;
    std::string num;
    if (p == 0) {
        num = t;
    } else {
        const std::string ty = t.substr(0, p);
        if (!(ty == "i32" || ty == "i64" || ty == "i16" || ty == "i1" || ty == "i8")) return false;
        num = Trim(t.substr(p));
    }
    if (num.empty()) return false;
    char* end = nullptr;
    const long long v = std::strtoll(num.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = v;
    return true;
}

struct MdContext {
    std::map<uint32_t, std::string> nodes;        // "!N = <rhs>"
    std::map<std::string, std::string> named;     // "!dx.entryPoints = <rhs>"
};

// Resuelve una referencia "!N" a su rhs o devuelve inline si ya es "!{...}".
std::string ResolveElem(const MdContext& ctx, const std::string& elem) {
    const std::string t = Trim(elem);
    if (t.size() >= 2 && t[0] == '!' && t[1] == '{') return t;
    uint32_t id = 0;
    if (FirstMdRef(t, id)) {
        auto it = ctx.nodes.find(id);
        if (it != ctx.nodes.end()) return it->second;
    }
    return std::string();
}

bool ListOfElem(const MdContext& ctx, const std::string& elem, std::vector<std::string>& out) {
    const std::string rhs = ResolveElem(ctx, elem);
    if (rhs.empty()) return false;
    out = SplitTopLevel(UnwrapList(rhs));
    return true;
}

bool ParseNamedRef(const MdContext& ctx, const char* name, uint32_t& id, std::string& nodeRhs) {
    auto it = ctx.named.find(name);
    if (it == ctx.named.end()) return false;
    if (!FirstMdRef(it->second, id)) return false;
    auto nit = ctx.nodes.find(id);
    if (nit == ctx.nodes.end()) return false;
    nodeRhs = nit->second;
    return true;
}

// M9: replica la deteccion del conversor (ir::HasNative16Types): busca tokens
// reales `half`/`i16` en el LLVM IR ignorando metadatos (incluida debug),
// datalayout, comentarios, literales de cadena e identificadores SSA/named.
bool DisassemblyHasNative16Types(const std::string& ll) {
    auto isIdentPrev = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '.' || c == '%' || c == '@' || c == '!' || c == '$' ||
               c == '#' || c == '-';
    };
    auto isIdentNext = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '.';
    };
    auto hasToken = [&](const std::string& s, const char* tok, size_t len) {
        size_t p = 0;
        while ((p = s.find(tok, p)) != std::string::npos) {
            const bool prevOk = (p == 0) || !isIdentPrev(s[p - 1]);
            const bool nextOk = (p + len >= s.size()) || !isIdentNext(s[p + len]);
            if (prevOk && nextOk) return true;
            p += len;
        }
        return false;
    };
    size_t pos = 0;
    while (pos <= ll.size()) {
        size_t nl = ll.find('\n', pos);
        const size_t end = nl == std::string::npos ? ll.size() : nl;
        const std::string line = ll.substr(pos, end - pos);
        pos = nl == std::string::npos ? ll.size() + 1 : nl + 1;
        const std::string t = Trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '!') continue;
        if (StartsWith(t, "target datalayout")) continue;
        if (line.find("@llvm.dbg.") != std::string::npos) continue;
        std::string cleaned;
        cleaned.reserve(line.size());
        bool inStr = false;
        for (char c : line) {
            if (c == '"') {
                inStr = !inStr;
                cleaned.push_back(' ');
                continue;
            }
            if (!inStr && c == ';') break;
            if (inStr) {
                cleaned.push_back(' ');
                continue;
            }
            cleaned.push_back(c);
        }
        if (hasToken(cleaned, "half", 4) || hasToken(cleaned, "i16", 3)) return true;
    }
    return false;
}

}  // namespace

bool ParseMsDisassembly(const std::string& text, MsMeta& out) noexcept {
    try {
        out = MsMeta{};
        MdContext ctx;
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos) eol = text.size();
            std::string line = Trim(text.substr(pos, eol - pos));
            pos = eol + 1;
            if (line.empty()) {
                if (eol == text.size()) break;
                continue;
            }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string lhs = Trim(line.substr(0, eq));
            const std::string rhs = Trim(line.substr(eq + 1));
            if (lhs.empty() || lhs[0] != '!') continue;
            if (lhs[1] == 'd') {
                ctx.named[lhs] = rhs;
            } else if (lhs.size() > 1 && lhs[1] >= '0' && lhs[1] <= '9') {
                const uint32_t id = static_cast<uint32_t>(std::strtoul(lhs.c_str() + 1, nullptr, 10));
                ctx.nodes[id] = rhs;
            }
            if (eol == text.size()) break;
        }

        // 1) dx.shaderModel debe ser "ms".
        uint32_t smId = 0;
        std::string smRhs;
        if (!ParseNamedRef(ctx, "!dx.shaderModel", smId, smRhs)) return false;
        std::vector<std::string> sm = SplitTopLevel(UnwrapList(smRhs));
        if (sm.empty()) return false;
        const bool isMs = sm[0].find("\"ms\"") != std::string::npos;
        if (!isMs) return false;

        // 2) dx.entryPoints = !{!X} -> nodo entry -> elemento [4] props.
        std::string epRhs;
        {
            auto it = ctx.named.find("!dx.entryPoints");
            if (it == ctx.named.end()) return false;
            epRhs = it->second;
        }
        uint32_t epListId = 0;
        if (!FirstMdRef(epRhs, epListId)) return false;
        auto epIt = ctx.nodes.find(epListId);
        if (epIt == ctx.nodes.end()) return false;
        std::vector<std::string> epList = SplitTopLevel(UnwrapList(epIt->second));
        if (epList.size() < 5) return false;
        std::vector<std::string> props;
        if (!ListOfElem(ctx, epList[4], props)) return false;

        std::string meshStateElem;
        bool haveMeshState = false;
        long long shaderFlags = 0;
        for (size_t i = 0; i + 1 < props.size(); i += 2) {
            long long tag = 0;
            if (!ParseInt(props[i], tag)) continue;
            if (tag == 0) {
                long long fv = 0;
                if (ParseInt(props[i + 1], fv)) shaderFlags = fv;
            }
            if (tag == 9) {
                meshStateElem = props[i + 1];
                haveMeshState = true;
            }
        }
        if (!haveMeshState) return false;

        std::vector<std::string> ms;
        if (!ListOfElem(ctx, meshStateElem, ms)) return false;
        if (ms.size() < 4) return false;
        std::vector<std::string> nt;
        if (!ListOfElem(ctx, ms[0], nt)) return false;
        if (nt.size() < 3) return false;
        long long ntx = 0, nty = 0, ntz = 0, maxV = 0, maxP = 0, topo = 0;
        if (!ParseInt(nt[0], ntx) || !ParseInt(nt[1], nty) || !ParseInt(nt[2], ntz)) return false;
        if (!ParseInt(ms[1], maxV) || !ParseInt(ms[2], maxP) || !ParseInt(ms[3], topo)) return false;

        // DXIL MeshOutputTopology: 1 = line, 2 = triangle;
        // el contrato mesh_registry usa 2 = LINE, 3 = TRIANGLE.
        if (topo != 1 && topo != 2) return false;
        if (ntx < 1 || nty < 1 || ntz < 1 || ntx > 1024 || nty > 1024 || ntz > 1024) return false;
        if (ntx * nty * ntz > 1024) return false;
        if (maxV < 1 || maxV > 256 || maxP < 1 || maxP > 256) return false;

        out.numthreadsX = static_cast<uint16_t>(ntx);
        out.numthreadsY = static_cast<uint16_t>(nty);
        out.numthreadsZ = static_cast<uint16_t>(ntz);
        out.shaderMaxVerts = static_cast<uint16_t>(maxV);
        out.shaderMaxPrims = static_cast<uint16_t>(maxP);
        out.outputTopology = (topo == 1) ? 2 : 3;  // 2=LINE, 3=TRIANGLE
        out.needsLower16 = DisassemblyHasNative16Types(text) || (shaderFlags & 0x20LL) != 0;
        out.parsed = true;
        return true;
    } catch (...) {
        out = MsMeta{};
        return false;
    }
}

bool ShaderNeedsNative16(const void* bytecode, size_t len) noexcept {
    if (!bytecode || len < 32) return false;
    const uint8_t* p = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t parts = 0;
    std::memcpy(&parts, p + 28, sizeof parts);
    if (parts > 64) return false;
    for (uint32_t i = 0; i < parts; ++i) {
        const size_t offSlot = 32 + static_cast<size_t>(i) * 4;
        if (offSlot + 4 > len) break;
        uint32_t off = 0;
        std::memcpy(&off, p + offSlot, sizeof off);
        if (static_cast<size_t>(off) + 16 > len) continue;
        if (std::memcmp(p + off, "SFI0", 4) == 0) {
            uint64_t flags = 0;
            std::memcpy(&flags, p + off + 8, sizeof flags);
            return (flags & 0x40000ull) != 0;  // D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS
        }
    }
    return false;
}

bool ExtractMsMetaFromDxbc(const void* bytecode, size_t len, MsMeta& out) noexcept {
    out = MsMeta{};
    if (!bytecode || len < 32) return false;
    const uint8_t* p = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t parts = 0;
    std::memcpy(&parts, p + 28, sizeof parts);
    if (parts > 64) return false;
    bool havePsv = false;
    bool sfiLowPrec = false;
    for (uint32_t i = 0; i < parts; ++i) {
        const size_t offSlot = 32 + static_cast<size_t>(i) * 4;
        if (offSlot + 4 > len) break;
        uint32_t off = 0;
        std::memcpy(&off, p + offSlot, sizeof off);
        if (static_cast<size_t>(off) + 12 > len) continue;
        uint32_t partSz = 0;
        std::memcpy(&partSz, p + off + 4, sizeof partSz);
        if (static_cast<size_t>(off) + 8 + static_cast<size_t>(partSz) > len) continue;
        if (std::memcmp(p + off, "SFI0", 4) == 0 && partSz >= 8) {
            uint64_t flags = 0;
            std::memcpy(&flags, p + off + 8, sizeof flags);
            // 0x40000 = D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS, 0x20 = MINIMUM_PRECISION
            sfiLowPrec = (flags & 0x40020ull) != 0;
        } else if (std::memcmp(p + off, "PSV0", 4) == 0 && partSz >= 52) {
            uint32_t infoSz = 0;
            std::memcpy(&infoSz, p + off + 8, sizeof infoSz);
            if (infoSz < 48 || static_cast<size_t>(infoSz) + 4 > static_cast<size_t>(partSz)) continue;
            const uint8_t* d = p + off + 12;
            const uint8_t stage = d[24];
            const uint8_t topo = d[27];  // PSVRuntimeInfo1::MS::MeshOutputTopology (1 = line, 2 = triangle)
            if (stage != 13u || (topo != 1u && topo != 2u)) return false;
            uint16_t maxV = 0, maxP = 0;
            std::memcpy(&maxV, d + 12, sizeof maxV);
            std::memcpy(&maxP, d + 14, sizeof maxP);
            uint32_t ntx = 0, nty = 0, ntz = 0;
            std::memcpy(&ntx, d + 36, sizeof ntx);
            std::memcpy(&nty, d + 40, sizeof nty);
            std::memcpy(&ntz, d + 44, sizeof ntz);
            if (ntx < 1u || nty < 1u || ntz < 1u || ntx > 1024u || nty > 1024u || ntz > 1024u) return false;
            if (static_cast<uint64_t>(ntx) * nty * ntz > 1024ull) return false;
            if (maxV < 1u || maxV > 256u || maxP < 1u || maxP > 256u) return false;
            out.numthreadsX = static_cast<uint16_t>(ntx);
            out.numthreadsY = static_cast<uint16_t>(nty);
            out.numthreadsZ = static_cast<uint16_t>(ntz);
            out.shaderMaxVerts = maxV;
            out.shaderMaxPrims = maxP;
            out.outputTopology = (topo == 1u) ? 2 : 3;  // 2=LINE, 3=TRIANGLE
            havePsv = true;
        }
    }
    if (!havePsv) return false;
    out.needsLower16 = sfiLowPrec;
    out.parsed = true;
    return true;
}

#ifdef MESH_HYBRID_WITH_DXC
namespace {

std::mutex g_dxcMu;
DxcCreateInstanceProc g_dxcCreate = nullptr;
bool g_dxcTried = false;
HMODULE g_dxcModule = nullptr;

constexpr DWORD kDxcPathCap = 32768;

std::wstring ModuleDirFromModule(HMODULE mod) {
    wchar_t path[kDxcPathCap];
    const DWORD n = GetModuleFileNameW(mod, path, kDxcPathCap);
    if (!n || n >= kDxcPathCap) return L"";
    std::wstring s(path, n);
    const size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : s.substr(0, slash);
}

std::wstring ModuleDirForDxc() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&ModuleDirForDxc, &mod))
        return L"";
    return ModuleDirFromModule(mod);
}

std::wstring ExeDirForDxc() {
    // GetModuleFileNameW(nullptr) devuelve la ruta del .exe host.
    return ModuleDirFromModule(nullptr);
}

std::wstring DirKey(const std::wstring& path) {
    std::wstring k;
    k.reserve(path.size());
    for (wchar_t c : path) {
        if (c == L'/') c = L'\\';
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        k.push_back(c);
    }
    while (!k.empty() && k.back() == L'\\') k.pop_back();
    return k;
}

std::wstring JoinDirFile(const std::wstring& dir, const wchar_t* name) {
    if (dir.empty()) return std::wstring(name);
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

bool IsFileW(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

HMODULE LoadDllW(const std::wstring& path) {
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) m = LoadLibraryW(path.c_str());
    return m;
}

DxcCreateInstanceProc ResolveCreate(HMODULE mod) {
    if (!mod) return nullptr;
    return reinterpret_cast<DxcCreateInstanceProc>(
        reinterpret_cast<void*>(GetProcAddress(mod, "DxcCreateInstance")));
}

// Adopta un dxcompiler.dll ya cargado y carga su dxil.dll hermano si existe.
DxcCreateInstanceProc FromLoadedCompiler(HMODULE comp, const std::wstring& dir) {
    if (!comp) return nullptr;
    HMODULE dxil = nullptr;
    const std::wstring dxilPath = JoinDirFile(dir, L"dxil.dll");
    if (IsFileW(dxilPath)) {
        dxil = LoadDllW(dxilPath);
        if (!dxil) dxil = LoadLibraryW(dxilPath.c_str());
    }
    DxcCreateInstanceProc create = ResolveCreate(comp);
    if (!create) {
        if (dxil) FreeLibrary(dxil);
        return nullptr;
    }
    // dxil.dll se mantiene cargado durante toda la vida del proceso (misma
    // convencion que dxc_com.cpp/Rust: dxcompiler lo busca por nombre).
    (void)dxil;
    g_dxcModule = comp;
    g_dxcCreate = create;
    return create;
}

DxcCreateInstanceProc TryLoadFromDir(const std::wstring& dir) {
    if (dir.empty()) return nullptr;
    const std::wstring compPath = JoinDirFile(dir, L"dxcompiler.dll");
    if (!IsFileW(compPath)) return nullptr;
    HMODULE comp = LoadDllW(compPath);
    if (!comp) return nullptr;
    DxcCreateInstanceProc create = FromLoadedCompiler(comp, dir);
    if (!create) FreeLibrary(comp);
    return create;
}

std::vector<std::wstring> WindowsKitsDirs() {
    std::vector<std::wstring> dirs;
    wchar_t pf[kDxcPathCap];
    const DWORD pn = GetEnvironmentVariableW(L"ProgramFiles(x86)", pf, kDxcPathCap);
    if (pn > 0 && pn < kDxcPathCap) {
        const std::wstring kits = std::wstring(pf, pn) + L"\\Windows Kits\\10\\bin";
        std::vector<std::wstring> vers;
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = kits + L"\\*";
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    const std::wstring name(fd.cFileName);
                    if (name != L"." && name != L"..") {
                        const std::wstring x64 = kits + L"\\" + name + L"\\x64";
                        if (IsFileW(JoinDirFile(x64, L"dxcompiler.dll"))) vers.push_back(x64);
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(vers.begin(), vers.end());
        dirs.insert(dirs.end(), vers.rbegin(), vers.rend());
    }
    dirs.push_back(L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64");
    return dirs;
}

void AddCandidateDirs(std::vector<std::wstring>& out, const std::vector<std::wstring>& candidates) {
    std::vector<std::wstring> seen;
    for (const std::wstring& dir : candidates) {
        if (dir.empty()) continue;
        const std::wstring key = DirKey(dir);
        if (key.empty()) continue;
        bool dup = false;
        for (const std::wstring& k : seen) {
            if (k == key) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        seen.push_back(key);
        out.push_back(dir);
    }
}

void AddThirdPartyDxcDirs(std::vector<std::wstring>& out, const std::wstring& moduleDir,
                          const std::wstring& exeDir) {
    out.push_back(L"third_party\\dxc");
    auto addAncestors = [&out](std::wstring base) {
        for (int i = 0; i < 6 && !base.empty(); ++i) {
            out.push_back(base + L"\\third_party\\dxc");
            const size_t slash = base.find_last_of(L"\\/");
            if (slash == std::wstring::npos) break;
            if (slash == 0) {
                base.clear();
                break;
            }
            if (slash == 2 && base.size() >= 3 && base[1] == L':') {
                base.resize(2);
                break;
            }
            base.resize(slash);
        }
    };
    wchar_t cwd[kDxcPathCap];
    const DWORD cn = GetCurrentDirectoryW(kDxcPathCap, cwd);
    if (cn > 0 && cn < kDxcPathCap) addAncestors(std::wstring(cwd, cn));
    addAncestors(moduleDir);
    addAncestors(exeDir);
}

DxcCreateInstanceProc GetDxcCreate() {
    std::lock_guard<std::mutex> lk(g_dxcMu);
    if (g_dxcTried) return g_dxcCreate;
    g_dxcTried = true;

    std::vector<std::wstring> attempted;
    auto tryDir = [&attempted](const std::wstring& dir) -> DxcCreateInstanceProc {
        if (dir.empty()) return nullptr;
        const std::wstring key = DirKey(dir);
        if (key.empty()) return nullptr;
        for (const std::wstring& k : attempted) {
            if (k == key) return nullptr;
        }
        attempted.push_back(key);
        return TryLoadFromDir(dir);
    };

    // 1-3) MESH_HYBRID_DXC_DIR -> carpeta del modulo -> carpeta del .exe.
    std::wstring envDir;
    wchar_t ebuf[kDxcPathCap];
    const DWORD en = GetEnvironmentVariableW(L"MESH_HYBRID_DXC_DIR", ebuf, kDxcPathCap);
    if (en > 0 && en < kDxcPathCap) envDir.assign(ebuf, en);
    const std::wstring moduleDir = ModuleDirForDxc();
    const std::wstring exeDir = ExeDirForDxc();
    std::vector<std::wstring> early;
    early.push_back(envDir);
    early.push_back(moduleDir);
    early.push_back(exeDir);
    std::vector<std::wstring> earlyDedup;
    AddCandidateDirs(earlyDedup, early);
    for (const std::wstring& dir : earlyDedup) {
        if (DxcCreateInstanceProc c = tryDir(dir)) return c;
    }

    // 4) LoadLibraryW(L"dxcompiler.dll") busqueda estandar (PATH/CWD).
    {
        HMODULE mod = LoadLibraryW(L"dxcompiler.dll");
        if (mod) {
            const std::wstring loadedDir = ModuleDirFromModule(mod);
            const std::wstring key = DirKey(loadedDir);
            bool dup = key.empty();
            for (const std::wstring& k : attempted) {
                if (k == key) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                FreeLibrary(mod);
            } else {
                if (!key.empty()) attempted.push_back(key);
                if (DxcCreateInstanceProc c = FromLoadedCompiler(mod, loadedDir)) return c;
                FreeLibrary(mod);
            }
        }
    }

    // 5) third_party\dxc (relativo a cwd/modulo/repo) + Windows Kits.
    std::vector<std::wstring> fallbackRaw;
    AddThirdPartyDxcDirs(fallbackRaw, moduleDir, exeDir);
    const std::vector<std::wstring> kits = WindowsKitsDirs();
    fallbackRaw.insert(fallbackRaw.end(), kits.begin(), kits.end());
    std::vector<std::wstring> fallback;
    AddCandidateDirs(fallback, fallbackRaw);
    for (const std::wstring& dir : fallback) {
        if (DxcCreateInstanceProc c = tryDir(dir)) return c;
    }
    return nullptr;
}

}  // namespace

bool ExtractMsMeta(const void* bytecode, size_t len, MsMeta& out, std::string* err) noexcept {
    try {
        out = MsMeta{};
        if (!bytecode || len < 20 || len > (64u << 20)) {
            if (err) *err = "bytecode vacio o fuera de limite";
            return false;
        }
        // Hito 6.1: cache en RAM por SHA-256[:8] del bytecode MS para evitar
        // desensamblar el mismo MS multiples veces (p.ej. N PSOs con distinto PS).
        const uint64_t key = mh::Sha256First8Le(bytecode, len);
        static std::mutex cacheMu;
        static std::unordered_map<uint64_t, MsMeta> metaCache;
        {
            std::lock_guard<std::mutex> lk(cacheMu);
            auto it = metaCache.find(key);
            if (it != metaCache.end()) {
                out = it->second;
                return out.parsed;
            }
        }
        DxcCreateInstanceProc create = GetDxcCreate();
        if (!create) {
            if (err) *err = "dxcompiler.dll no disponible";
            return false;
        }
        ComRef<IDxcUtils> utils;
        HRESULT hr = create(CLSID_DxcUtils, __uuidof(IDxcUtils), reinterpret_cast<void**>(utils.Put()));
        if (FAILED(hr) || !utils) {
            if (err) *err = "DxcCreateInstance(IDxcUtils) fallo";
            return false;
        }
        ComRef<IDxcCompiler> compiler;
        hr = create(CLSID_DxcCompiler, __uuidof(IDxcCompiler), reinterpret_cast<void**>(compiler.Put()));
        if (FAILED(hr) || !compiler) {
            if (err) *err = "DxcCreateInstance(IDxcCompiler) fallo";
            return false;
        }
        ComRef<IDxcBlobEncoding> src;
        hr = utils->CreateBlobFromPinned(bytecode, static_cast<UINT32>(len), 0, src.Put());
        bool ok = false;
        if (SUCCEEDED(hr) && src) {
            ComRef<IDxcBlobEncoding> dis;
            hr = compiler->Disassemble(reinterpret_cast<IDxcBlob*>(src.Get()), dis.Put());
            if (SUCCEEDED(hr) && dis) {
                const char* text = static_cast<const char*>(dis->GetBufferPointer());
                const size_t textLen = dis->GetBufferSize();
                std::string s;
                if (text && textLen) s.assign(text, textLen);
                while (!s.empty() && s.back() == '\0') s.pop_back();
                ok = ParseMsDisassembly(s, out);
                if (!ok && err) *err = "metadata MS no reconocida en el desensamblado";
            } else {
                if (err) *err = "Disassemble fallo";
            }
        } else {
            if (err) *err = "CreateBlobFromPinned fallo";
        }
        if (ok) {
            std::lock_guard<std::mutex> lk(cacheMu);
            if (metaCache.size() >= 1024u) metaCache.clear();
            metaCache[key] = out;
        }
        return ok;
    } catch (...) {
        out = MsMeta{};
        if (err) *err = "excepcion extrayendo metadata MS";
        return false;
    }
}

std::string DxcInfoString() noexcept {
    try {
        static std::mutex infoMu;
        static std::string cached;
        static bool done = false;
        std::lock_guard<std::mutex> lk(infoMu);
        if (done) return cached;
        // Hito 6.1: no cargar dxcompiler.dll (~2.5 ms) solo para formatear una
        // linea de diagnostico cuando la ruta caliente no ha necesitado DXC.
        {
            std::lock_guard<std::mutex> dlk(g_dxcMu);
            if (!g_dxcTried) return "dxc=not_loaded";
        }
        done = true;
        DxcCreateInstanceProc create = GetDxcCreate();
        if (!create) {
            cached = "dxc=unavailable";
            return cached;
        }
        std::string path;
        if (g_dxcModule) {
            wchar_t wp[32768];
            const DWORD n = GetModuleFileNameW(g_dxcModule, wp, static_cast<DWORD>(sizeof(wp) / sizeof(wp[0])));
            if (n && n < sizeof(wp) / sizeof(wp[0])) {
                const int need = WideCharToMultiByte(CP_UTF8, 0, wp, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
                if (need > 0) {
                    path.resize(static_cast<size_t>(need));
                    WideCharToMultiByte(CP_UTF8, 0, wp, static_cast<int>(n), path.data(), need, nullptr, nullptr);
                }
            }
        }
        std::string ver;
        auto queryVer = [&](IUnknown* obj) {
            if (!obj || !ver.empty()) return;
            ComRef<IDxcVersionInfo> vi;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(IDxcVersionInfo), reinterpret_cast<void**>(vi.Put()))) && vi) {
                UINT32 maj = 0, min = 0;
                if (SUCCEEDED(vi->GetVersion(&maj, &min))) {
                    char b[64];
                    std::snprintf(b, sizeof b, "%u.%u", static_cast<unsigned>(maj), static_cast<unsigned>(min));
                    ver = b;
                }
            }
        };
        ComRef<IDxcUtils> utils;
        const HRESULT hrUtils = create(CLSID_DxcUtils, __uuidof(IDxcUtils), reinterpret_cast<void**>(utils.Put()));
        if (SUCCEEDED(hrUtils) && utils) {
            queryVer(reinterpret_cast<IUnknown*>(utils.Get()));
        }
        utils.Reset();
        if (ver.empty()) {
            ComRef<IDxcCompiler> compiler;
            const HRESULT hrComp = create(CLSID_DxcCompiler, __uuidof(IDxcCompiler),
                                          reinterpret_cast<void**>(compiler.Put()));
            if (SUCCEEDED(hrComp) && compiler) {
                queryVer(reinterpret_cast<IUnknown*>(compiler.Get()));
            }
        }
        cached = "dxc=" + (path.empty() ? std::string("?") : path);
        if (!ver.empty()) cached += " version=" + ver;
        return cached;
    } catch (...) {
        return "dxc=error";
    }
}
#else
bool ExtractMsMeta(const void* bytecode, size_t len, MsMeta& out, std::string* err) noexcept {
    (void)bytecode;
    (void)len;
    out = MsMeta{};
    if (err) *err = "compilado sin MESH_HYBRID_WITH_DXC";
    return false;
}
std::string DxcInfoString() noexcept { return "dxc=built-without-dxc"; }
#endif

}  // namespace mh::emu
