// free signals: https://194-242-56-10.sslip.io/m/gh
#include "warmer_logic.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <system_error>
#include <thread>

#include "sha256.h"

namespace mh::warmer {
namespace {

constexpr int32_t kHrFail = static_cast<int32_t>(0x80004005u);  // E_FAIL

bool ParseSignedInt(const std::wstring& s, long long& out) noexcept {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == L'-' || s[0] == L'+') {
        neg = s[0] == L'-';
        i = 1;
        if (i == s.size()) return false;
    }
    unsigned long long v = 0;
    for (; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c < L'0' || c > L'9') return false;
        v = v * 10ull + static_cast<unsigned long long>(c - L'0');
        if (v > 0x7FFFFFFFFFFFFFFFull) return false;
    }
    out = neg ? -static_cast<long long>(v) : static_cast<long long>(v);
    return true;
}

bool ParseU32(const std::wstring& s, uint32_t& out) noexcept {
    long long v = 0;
    if (!ParseSignedInt(s, v) || v < 0 || v > 0xFFFFFFFFll) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

std::string PathToUtf8(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

std::string WStringToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    try {
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
                                          nullptr);
        if (n <= 0) return std::string();
        std::string u(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u.data(), n, nullptr, nullptr);
        return u;
    } catch (...) {
        return std::string();
    }
}

bool FileExistsPathW(const std::wstring& path) noexcept {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExistsPathW(const std::wstring& path) noexcept {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring NormalizePathKeyW(const std::wstring& path) {
    if (path.empty()) return path;
    std::wstring s = path;
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
    }
    try {
        const std::filesystem::path normal = std::filesystem::path(s).lexically_normal();
        s = normal.wstring();
    } catch (...) {
    }
    while (s.size() > 1 && s.back() == L'\\') {
        if (s.size() == 3 && s[1] == L':') break;  // conservar "C:\"
        s.pop_back();
    }
    return s;
}

void AddCandidate(std::vector<std::wstring>& v, const std::wstring& p) {
    if (p.empty()) return;
    const std::wstring key = NormalizePathKeyW(p);
    for (const std::wstring& e : v) {
        if (_wcsicmp(NormalizePathKeyW(e).c_str(), key.c_str()) == 0) return;
    }
    v.push_back(p);
}

std::wstring Join3W(const std::wstring& a, const std::wstring& b, const std::wstring& c) {
    return JoinPathW(JoinPathW(a, b), c);
}

void AddRelsUnder(std::vector<std::wstring>& out, const std::wstring& base,
                  const std::initializer_list<const wchar_t*>& relDirs) {
    if (base.empty()) return;
    for (const wchar_t* rel : relDirs) {
        std::wstring p = base;
        const wchar_t* r = rel;
        while (*r) {
            const wchar_t* slash = wcschr(r, L'\\');
            const std::wstring part = slash ? std::wstring(r, slash) : std::wstring(r);
            p = JoinPathW(p, part);
            r = slash ? slash + 1 : r + wcslen(r);
        }
        AddCandidate(out, p);
    }
}

void AddAncestorCandidates(std::vector<std::wstring>& out, const std::wstring& base,
                           const std::initializer_list<const wchar_t*>& relDirs) {
    std::wstring anc = ParentPathW(base);
    for (int level = 0; level < 4 && !anc.empty(); ++level) {
        AddRelsUnder(out, anc, relDirs);
        const std::wstring next = ParentPathW(anc);
        if (next.empty() || _wcsicmp(next.c_str(), anc.c_str()) == 0) break;
        anc = next;
    }
}

std::string WidenAscii(const std::wstring& s) {
    std::string out;
    out.reserve(s.size());
    for (const wchar_t c : s) {
        if (c >= 0 && c < 0x80) out.push_back(static_cast<char>(c));
        else out.push_back('?');
    }
    return out;
}

void AddField(std::string& obj, bool& first, const char* key, const std::string& raw) {
    if (!first) obj += ',';
    first = false;
    obj += '"';
    obj += key;
    obj += "\":";
    obj += raw;
}

std::string JStr(const std::string& s) { return JsonEscape(s); }
std::string JNum(uint64_t v) { return std::to_string(v); }
std::string JBool(bool b) { return b ? "true" : "false"; }

}  // namespace

const char* PriorityName(Priority p) noexcept {
    switch (p) {
        case Priority::Normal: return "normal";
        case Priority::Idle: return "idle";
        case Priority::Below: default: return "below";
    }
}

uint32_t PriorityClassValue(Priority p) noexcept {
    // Valores Win32 (winbase.h): IDLE=0x40, BELOW_NORMAL=0x4000, NORMAL=0x20.
    switch (p) {
        case Priority::Idle: return 0x00000040u;
        case Priority::Normal: return 0x00000020u;
        case Priority::Below: default: return 0x00004000u;
    }
}

std::string UsageText() {
    return "mesh_warmer.exe [--registry <path>] [--cache-root <dir>] [--log-dir <dir>]\n"
           "                [--failed-dir <dir>] [--report <path>] [--threads N]\n"
           "                [--priority normal|below|idle] [--exe-name <game.exe>]\n"
           "                [--staged] [--shaders-dir <dir>] [--rs-dir <dir>]\n"
           "                [--ps-dir <dir>] [--pso-cache <path>] [--pipeline-lib <path>]\n"
           "                [--commit-timeout-ms N] [--dry-run] [--quiet] [--prepare]\n"
           "                [--emit-sample-rs <dir>] [--target-exe <game.exe>]\n"
           "                [--sdk-version N] [--sdk-path <dir>] [--d3d12-debug]\n"
           "                [--d3d12-debug-smoke]\n";
}

bool ParseDebugEnvValue(const char* value) noexcept {
    return value && value[0] == '1' && value[1] == '\0';
}

bool ShouldEnableD3D12Debug(bool flag, const char* envValue) noexcept {
    return flag || ParseDebugEnvValue(envValue);
}

CliResult ParseCli(const std::vector<std::wstring>& args, WarmerOptions& out, std::string& err) {
    out = WarmerOptions{};
    err.clear();
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        auto needValue = [&](std::wstring& dst, const char* name) -> bool {
            if (i + 1 >= args.size()) {
                err = std::string("missing value for ") + name;
                return false;
            }
            dst = args[++i];
            if (dst.empty()) {
                err = std::string("empty value for ") + name;
                return false;
            }
            return true;
        };
        if (a == L"--help" || a == L"-h") {
            out.help = true;
        } else if (a == L"--registry") {
            if (!needValue(out.registry, "--registry")) return CliResult::Error;
        } else if (a == L"--cache-root") {
            if (!needValue(out.cacheRoot, "--cache-root")) return CliResult::Error;
        } else if (a == L"--log-dir") {
            if (!needValue(out.logDir, "--log-dir")) return CliResult::Error;
        } else if (a == L"--failed-dir") {
            if (!needValue(out.failedDir, "--failed-dir")) return CliResult::Error;
        } else if (a == L"--report") {
            if (!needValue(out.report, "--report")) return CliResult::Error;
        } else if (a == L"--threads") {
            std::wstring v;
            if (!needValue(v, "--threads")) return CliResult::Error;
            long long n = 0;
            if (!ParseSignedInt(v, n) || n < 1 || n > 1000000) {
                err = "invalid --threads value (expected positive integer)";
                return CliResult::Error;
            }
            out.threads = static_cast<int>(n);
        } else if (a == L"--priority") {
            std::wstring v;
            if (!needValue(v, "--priority")) return CliResult::Error;
            if (v == L"normal") out.priority = Priority::Normal;
            else if (v == L"below") out.priority = Priority::Below;
            else if (v == L"idle") out.priority = Priority::Idle;
            else {
                err = "invalid --priority value (expected normal|below|idle)";
                return CliResult::Error;
            }
        } else if (a == L"--exe-name" || a == L"--target-exe") {
            if (!needValue(out.exeName, "--exe-name")) return CliResult::Error;
        } else if (a == L"--staged") {
            out.staged = true;
        } else if (a == L"--shaders-dir") {
            if (!needValue(out.shadersDir, "--shaders-dir")) return CliResult::Error;
        } else if (a == L"--rs-dir") {
            if (!needValue(out.rsDir, "--rs-dir")) return CliResult::Error;
        } else if (a == L"--ps-dir") {
            if (!needValue(out.psDir, "--ps-dir")) return CliResult::Error;
        } else if (a == L"--pso-cache") {
            if (!needValue(out.psoCache, "--pso-cache")) return CliResult::Error;
        } else if (a == L"--pipeline-lib") {
            if (!needValue(out.pipelineLib, "--pipeline-lib")) return CliResult::Error;
        } else if (a == L"--commit-timeout-ms") {
            std::wstring v;
            if (!needValue(v, "--commit-timeout-ms")) return CliResult::Error;
            long long n = 0;
            if (!ParseSignedInt(v, n) || n < 0 || n > 3600000ll) {
                err = "invalid --commit-timeout-ms value";
                return CliResult::Error;
            }
            out.commitTimeoutMs = static_cast<int>(n);
        } else if (a == L"--dry-run") {
            out.dryRun = true;
        } else if (a == L"--quiet") {
            out.quiet = true;
        } else if (a == L"--prepare") {
            out.prepare = true;
        } else if (a == L"--emit-sample-rs") {
            if (!needValue(out.emitSampleRsDir, "--emit-sample-rs")) return CliResult::Error;
            out.emitSampleRs = true;
        } else if (a == L"--d3d12-debug") {
            out.d3d12Debug = true;
        } else if (a == L"--d3d12-debug-smoke") {
            out.d3d12DebugSmoke = true;
        } else if (a == L"--sdk-version") {
            std::wstring v;
            if (!needValue(v, "--sdk-version")) return CliResult::Error;
            if (!ParseU32(v, out.sdkVersion)) {
                err = "invalid --sdk-version value";
                return CliResult::Error;
            }
        } else if (a == L"--sdk-path") {
            if (!needValue(out.sdkPath, "--sdk-path")) return CliResult::Error;
        } else if (a == L"--keep-stage") {
            out.keepStage = true;
        } else {
            err = "unknown option: " + WidenAscii(a);
            return CliResult::Error;
        }
    }
    if (out.help) return CliResult::Help;
    return CliResult::Ok;
}

int ClampThreadCount(int requested, unsigned hardwareThreads) noexcept {
    int n = requested > 0 ? requested : (hardwareThreads > 0 ? static_cast<int>(hardwareThreads) : 1);
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    return n;
}

std::string FormatHex16(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return std::string(b);
}

std::string FormatHex32(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08x", static_cast<unsigned>(v));
    return std::string(b);
}

std::string HashHex64(uint64_t v) { return "0x" + FormatHex16(v); }

std::string JsonEscape(const std::string& utf8) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(utf8.size() + 2);
    out.push_back('"');
    for (const unsigned char c : utf8) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 15]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

bool ParseLayoutHashDirName(const std::string& name, uint64_t& out) noexcept {
    if (name.size() != 16) return false;
    uint64_t v = 0;
    for (const char c : name) {
        int n = -1;
        if (c >= '0' && c <= '9') n = c - '0';
        else if (c >= 'a' && c <= 'f') n = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') n = c - 'A' + 10;
        if (n < 0) return false;
        v = (v << 4) | static_cast<uint64_t>(n);
    }
    out = v;
    return true;
}

std::vector<DiscoveredBundle> DiscoverBundles(const std::wstring& cacheRoot, uint32_t convertAbi) {
    std::vector<DiscoveredBundle> out;
    try {
        if (cacheRoot.empty()) return out;
        const std::filesystem::path base =
            std::filesystem::path(cacheRoot) / (L"v" + std::to_wstring(convertAbi));
        std::error_code ec;
        if (!std::filesystem::is_directory(base, ec) || ec) return out;
        for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code sec;
            if (!it->is_directory(sec) || sec) continue;
            DiscoveredBundle d;
            d.dirPath = it->path().wstring();
            d.dirName = PathToUtf8(it->path().filename());
            d.nameValid = ParseLayoutHashDirName(d.dirName, d.layoutHash);
            if (!d.nameValid) d.layoutHash = 0;
            out.push_back(std::move(d));
        }
        std::sort(out.begin(), out.end(), [](const DiscoveredBundle& a, const DiscoveredBundle& b) {
            return a.dirName < b.dirName;
        });
    } catch (...) {
        out.clear();
    }
    return out;
}

std::vector<std::wstring> BuildRegistryCandidates(const std::wstring& logDir, const std::wstring& exeDir,
                                                  const std::wstring& cwd) {
    std::vector<std::wstring> out;
    try {
        if (!logDir.empty()) AddCandidate(out, JoinPathW(logDir, L"mesh_registry.bin"));
        if (!exeDir.empty()) {
            AddCandidate(out, JoinPathW(exeDir, L"mesh_registry.bin"));
            AddCandidate(out, Join3W(exeDir, L"logs", L"mesh_registry.bin"));
        }
        if (!cwd.empty()) {
            AddCandidate(out, Join3W(cwd, L"logs", L"mesh_registry.bin"));
            AddCandidate(out, JoinPathW(cwd, L"mesh_registry.bin"));
            AddCandidate(out, Join3W(cwd, L"warm_sample\\reg", L"mesh_registry.bin"));
            AddCandidate(out, Join3W(JoinPathW(cwd, L"build\\warm_sample"), L"reg", L"mesh_registry.bin"));
        }
        const std::initializer_list<const wchar_t*> rels = {
            L"logs\\mesh_registry.bin", L"mesh_registry.bin", L"warm_sample\\reg\\mesh_registry.bin",
            L"build\\warm_sample\\reg\\mesh_registry.bin"};
        if (!cwd.empty()) AddAncestorCandidates(out, cwd, rels);
        if (!exeDir.empty()) AddAncestorCandidates(out, exeDir, rels);
    } catch (...) {
    }
    return out;
}

std::wstring DiscoverRegistryPath(const std::vector<std::wstring>& candidates, bool* existsOut) noexcept {
    if (existsOut) *existsOut = false;
    try {
        for (const std::wstring& c : candidates) {
            if (FileExistsPathW(c)) {
                if (existsOut) *existsOut = true;
                return c;
            }
        }
        if (!candidates.empty()) return candidates.front();
    } catch (...) {
    }
    return std::wstring();
}

std::vector<std::wstring> BuildCacheRootCandidates(const std::wstring& exeDir, const std::wstring& cwd) {
    std::vector<std::wstring> out;
    try {
        if (!exeDir.empty()) {
            AddCandidate(out, Join3W(exeDir, L"cache", L"translated"));
        }
        if (!cwd.empty()) {
            AddCandidate(out, Join3W(cwd, L"cache", L"translated"));
            AddCandidate(out, Join3W(JoinPathW(cwd, L"build\\warm_sample"), L"cache", L"translated"));
        }
        const std::initializer_list<const wchar_t*> rels = {L"cache\\translated"};
        if (!cwd.empty()) AddAncestorCandidates(out, cwd, rels);
        if (!exeDir.empty()) AddAncestorCandidates(out, exeDir, rels);
    } catch (...) {
    }
    return out;
}

std::wstring DiscoverCacheRoot(const std::vector<std::wstring>& candidates, uint32_t convertAbi,
                               bool* hasBundlesOut) noexcept {
    if (hasBundlesOut) *hasBundlesOut = false;
    try {
        for (const std::wstring& c : candidates) {
            if (!DirExistsPathW(c)) continue;
            const std::vector<DiscoveredBundle> bundles = DiscoverBundles(c, convertAbi);
            if (!bundles.empty()) {
                if (hasBundlesOut) *hasBundlesOut = true;
                return c;
            }
        }
        if (!candidates.empty()) return candidates.front();
    } catch (...) {
    }
    return std::wstring();
}

std::vector<std::wstring> BuildSidecarDirCandidates(
    SidecarDirKind kind, const std::vector<std::wstring>& explicitDirs, const std::wstring& registryPath,
    const std::wstring& cacheRoot, const std::wstring& logDir, const std::wstring& exeDir,
    const std::wstring& cwd) {
    std::vector<std::wstring> out;
    try {
        const wchar_t* sub = (kind == SidecarDirKind::RootSignature) ? L"rs" : L"shaders";
        // 1) Directorios explicitos (--rs-dir / --ps-dir / --shaders-dir).
        for (const std::wstring& d : explicitDirs) AddCandidate(out, d);
        // 2) Directorio de logs del warmer/proxy.
        if (!logDir.empty()) AddCandidate(out, JoinPathW(logDir, sub));
        // 3) Relativos al registro descubierto o explicito.
        if (!registryPath.empty()) {
            const std::wstring regDir = ParentPathW(registryPath);
            if (!regDir.empty()) {
                AddCandidate(out, JoinPathW(regDir, sub));
                if (_wcsicmp(FileNameOfPathW(regDir).c_str(), L"reg") == 0) {
                    const std::wstring regParent = ParentPathW(regDir);
                    if (!regParent.empty()) AddCandidate(out, JoinPathW(regParent, sub));
                }
            }
        }
        // 4) Relativos al cache root (<parent(cacheRoot)>\<sub> y <abuelo>\<sub>).
        if (!cacheRoot.empty()) {
            const std::wstring parent = ParentPathW(cacheRoot);
            if (!parent.empty()) {
                AddCandidate(out, JoinPathW(parent, sub));
                const std::wstring grandParent = ParentPathW(parent);
                if (!grandParent.empty()) AddCandidate(out, JoinPathW(grandParent, sub));
            }
        }
        // 5) Base de cwd/exeDir y ancestros hasta 4 niveles.
        const std::initializer_list<const wchar_t*> rels =
            (kind == SidecarDirKind::RootSignature)
                ? std::initializer_list<const wchar_t*>{L"rs", L"warm_sample\\rs", L"build\\warm_sample\\rs"}
                : std::initializer_list<const wchar_t*>{L"shaders", L"warm_sample\\shaders",
                                                        L"build\\warm_sample\\shaders"};
        if (!cwd.empty()) {
            AddRelsUnder(out, cwd, rels);
            AddAncestorCandidates(out, cwd, rels);
        }
        if (!exeDir.empty()) {
            AddCandidate(out, JoinPathW(exeDir, sub));
            AddAncestorCandidates(out, exeDir, rels);
        }
    } catch (...) {
    }
    return out;
}

std::string RegistryFailureFileName(const std::wstring& registryPath, const std::string& reason) {
    std::string key = WStringToUtf8(registryPath);
    if (key.empty()) key = reason.empty() ? std::string("unknown_registry") : reason;
    const uint64_t h = mh::Fnv1a64(key.data(), key.size());
    return "unknown_registry_" + FormatHex16(h) + ".json";
}

std::string BuildRegistryFailureJson(int32_t hresult, const std::string& reason,
                                     const std::vector<std::wstring>& searched,
                                     const std::wstring& registryPath) {
    std::string s;
    s.reserve(1024);
    bool first = true;
    s += '{';
    AddField(s, first, "type", JStr("mesh_warmer_registry_failed"));
    AddField(s, first, "hresult", JStr("0x" + FormatHex32(static_cast<uint32_t>(hresult))));
    AddField(s, first, "hr", JStr("0x" + FormatHex32(static_cast<uint32_t>(hresult))));
    AddField(s, first, "reason", JStr(reason));
    AddField(s, first, "source", JStr("mesh_warmer"));
    AddField(s, first, "layout_hash", "null");
    AddField(s, first, "root_sig_hash", "null");
    AddField(s, first, "flags", "null");
    AddField(s, first, "mesh_group_id", "null");
    AddField(s, first, "ms_hash", "null");
    AddField(s, first, "ps_hash", "null");
    AddField(s, first, "as_hash", "null");
    AddField(s, first, "stage", JStr("registry"));
    AddField(s, first, "variant", JStr(""));
    AddField(s, first, "ps_source", JStr("none"));
    AddField(s, first, "root_sig_source", JStr("none"));
    if (!registryPath.empty()) AddField(s, first, "registry", JStr(WStringToUtf8(registryPath)));
    {
        std::string arr = "[";
        for (size_t i = 0; i < searched.size(); ++i) {
            if (i) arr += ',';
            arr += JStr(WStringToUtf8(searched[i]));
        }
        arr += ']';
        AddField(s, first, "searched", arr);
    }
    s += "}\n";
    return s;
}

const char* StageName(JobStage s) noexcept {
    switch (s) {
        case JobStage::CsFast: return "cs_fast";
        case JobStage::CsFallback: return "cs_fallback";
        case JobStage::VsFast: return "vs_fast";
        case JobStage::VsFallback: return "vs_fallback";
        case JobStage::AsCs: return "as_cs";
        case JobStage::VsTier0: return "vs_tier0";
    }
    return "unknown";
}

const char* StageVariant(JobStage s) noexcept {
    switch (s) {
        case JobStage::CsFast:
        case JobStage::VsFast: return "fast";
        case JobStage::CsFallback:
        case JobStage::VsFallback:
        case JobStage::AsCs: return "fallback";
        case JobStage::VsTier0: return "tier0";
    }
    return "unknown";
}

bool IsGraphicsStage(JobStage s) noexcept {
    return s == JobStage::VsFast || s == JobStage::VsFallback || s == JobStage::VsTier0;
}

std::vector<PlannedJob> PlanBundleJobs(const BundleSummary& b, size_t bundleIndex) {
    std::vector<PlannedJob> out;
    if (!b.valid) return out;
    auto add = [&](JobStage st) {
        PlannedJob j;
        j.bundleIndex = bundleIndex;
        j.layoutHash = b.layoutHash;
        j.meshGroupId = b.meshGroupId;
        j.msHash = b.msHash;
        j.psHash = b.psHash;
        j.asHash = b.asHash;
        j.rootSigHash = b.rootSigHash;
        j.stage = st;
        out.push_back(std::move(j));
    };
    if (b.fastAvailable) {
        if (b.fastCsSize > 0) add(JobStage::CsFast);
    }
    if (b.fallbackAvailable) {
        if (b.fallbackCsSize > 0) add(JobStage::CsFallback);
    }
    if (b.asCsSize > 0) {
        add(JobStage::AsCs);
    }
    if (b.fastAvailable) {
        if (b.fastVsSize > 0) add(JobStage::VsFast);
    }
    if (b.fallbackAvailable) {
        if (b.fallbackVsSize > 0) add(JobStage::VsFallback);
    }
    if (b.tier0VsSize > 0) {
        add(JobStage::VsTier0);
    }
    return out;
}

std::vector<PlannedJob> PlanAllJobs(const std::vector<BundleSummary>& bundles) {
    std::vector<PlannedJob> out;
    for (size_t i = 0; i < bundles.size(); ++i) {
        std::vector<PlannedJob> jobs = PlanBundleJobs(bundles[i], i);
        out.insert(out.end(), std::make_move_iterator(jobs.begin()), std::make_move_iterator(jobs.end()));
    }
    return out;
}

std::vector<JobOutcome> RunJobsParallel(const std::vector<PlannedJob>& jobs, int threads, const JobFn& fn,
                                        uint64_t* totalTimeMs) {
    std::vector<JobOutcome> out(jobs.size());
    if (totalTimeMs) *totalTimeMs = 0;
    if (jobs.empty()) return out;
    int n = threads < 1 ? 1 : threads;
    if (static_cast<size_t>(n) > jobs.size()) n = static_cast<int>(jobs.size());
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    auto worker = [&]() {
        for (;;) {
            const size_t idx = next.fetch_add(1, std::memory_order_relaxed);
            if (idx >= jobs.size()) break;
            const auto s = std::chrono::steady_clock::now();
            JobOutcome o;
            try {
                if (fn) o = fn(jobs[idx]);
                else {
                    o.ok = false;
                    o.hresult = kHrFail;
                    o.reason = "no_compiler";
                }
            } catch (...) {
                o = JobOutcome{};
                o.ok = false;
                o.hresult = kHrFail;
                o.reason = "exception";
            }
            const auto e = std::chrono::steady_clock::now();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(e - s).count();
            o.timeMs = ms < 0 ? 0ull : static_cast<uint64_t>(ms);
            out[idx] = std::move(o);
        }
    };
    if (n <= 1) {
        worker();
    } else {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(n));
        try {
            for (int i = 0; i < n; ++i) pool.emplace_back(worker);
        } catch (...) {
            // Si std::thread lanza tras crear algunos hilos, NO debe quedar
            // ningun std::thread joinable en el vector (terminate). Los hilos
            // ya creados consumen el atomico hasta agotar jobs; si no se creo
            // ninguno, el hilo actual completa el trabajo.
        }
        for (std::thread& t : pool) {
            if (t.joinable()) t.join();
        }
        if (pool.empty()) worker();
    }
    const auto e = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(e - t0).count();
    if (totalTimeMs) *totalTimeMs = ms < 0 ? 0ull : static_cast<uint64_t>(ms);
    return out;
}

std::string FailureFileName(uint64_t meshGroupId, uint64_t msHash64) {
    const std::string mg = meshGroupId != 0 ? std::to_string(meshGroupId) : std::string("unknown");
    return mg + "_" + FormatHex16(msHash64) + ".json";
}

std::string BuildFailureJson(const FailureRecord& r) {
    std::string s;
    s.reserve(512);
    bool first = true;
    s += '{';
    AddField(s, first, "type", JStr("mesh_warmer_pso_failed"));
    AddField(s, first, "hresult", JStr("0x" + FormatHex32(static_cast<uint32_t>(r.hresult))));
    AddField(s, first, "hr", JStr("0x" + FormatHex32(static_cast<uint32_t>(r.hresult))));
    AddField(s, first, "reason", JStr(r.reason));
    AddField(s, first, "source", JStr(r.source));
    AddField(s, first, "layout_hash", JStr(HashHex64(r.layoutHash)));
    AddField(s, first, "root_sig_hash", JStr(HashHex64(r.rootSigHash)));
    AddField(s, first, "flags", JNum(r.flags));
    AddField(s, first, "mesh_group_id", JNum(r.meshGroupId));
    AddField(s, first, "ms_hash", JStr(HashHex64(r.msHash)));
    AddField(s, first, "ps_hash", JStr(HashHex64(r.psHash)));
    AddField(s, first, "as_hash", JStr(HashHex64(r.asHash)));
    AddField(s, first, "stage", JStr(r.stage));
    AddField(s, first, "variant", JStr(r.variant));
    AddField(s, first, "ps_source", JStr(r.psSource));
    AddField(s, first, "root_sig_source", JStr(r.rootSigSource));
    s += "}\n";
    return s;
}

std::string BuildReportJson(const WarmerReport& r) {
    std::string s;
    s.reserve(2048 + r.jobs.size() * 256 + r.failed.size() * 256);
    bool first = true;
    s += '{';
    AddField(s, first, "adapter", JStr(r.adapter));
    AddField(s, first, "bundles_invalid", JNum(r.bundlesInvalid));
    AddField(s, first, "bundles_total", JNum(r.bundlesTotal));
    AddField(s, first, "bundles_valid", JNum(r.bundlesValid));
    AddField(s, first, "cache_root", JStr(r.cacheRoot));
    AddField(s, first, "commit_status", JStr(r.commitStatus));
    AddField(s, first, "d3d12_core_path", JStr(r.d3d12CorePath));
    AddField(s, first, "d3d12_core_version", JStr(r.d3d12CoreVersion));
    AddField(s, first, "d3d12_debug", JBool(r.d3d12Debug));
    AddField(s, first, "d3d12_debug_layer", JBool(r.d3d12DebugLayer));
    {
        std::string arr = "[";
        for (size_t i = 0; i < r.d3d12DebugMessages.size(); ++i) {
            if (i) arr += ',';
            arr += JStr(r.d3d12DebugMessages[i]);
        }
        arr += ']';
        AddField(s, first, "d3d12_debug_messages", arr);
    }
    AddField(s, first, "d3d12_debug_status", JStr(r.d3d12DebugStatus));
    AddField(s, first, "d3d12_infoqueue_errors", JNum(r.d3d12InfoQueueErrors));
    AddField(s, first, "d3d12_infoqueue_messages", JNum(r.d3d12InfoQueueMessages));
    AddField(s, first, "d3d12_infoqueue_warnings", JNum(r.d3d12InfoQueueWarnings));
    AddField(s, first, "d3d12_sdk_status", JStr(r.d3d12SdkStatus));
    AddField(s, first, "dry_run", JBool(r.dryRun));
    AddField(s, first, "exe_name", JStr(r.exeName));
    {
        std::string arr = "[";
        for (size_t i = 0; i < r.failed.size(); ++i) {
            if (i) arr += ',';
            const ReportFailedEntry& f = r.failed[i];
            std::string o;
            bool of = true;
            o += '{';
            AddField(o, of, "as_hash", JStr(HashHex64(f.asHash)));
            AddField(o, of, "file", JStr(f.file));
            AddField(o, of, "flags", JNum(f.flags));
            AddField(o, of, "hresult", JStr("0x" + FormatHex32(static_cast<uint32_t>(f.hresult))));
            AddField(o, of, "layout_hash", JStr(HashHex64(f.layoutHash)));
            AddField(o, of, "mesh_group_id", JNum(f.meshGroupId));
            AddField(o, of, "ms_hash", JStr(HashHex64(f.msHash)));
            AddField(o, of, "ps_hash", JStr(HashHex64(f.psHash)));
            AddField(o, of, "ps_source", JStr(f.psSource));
            AddField(o, of, "reason", JStr(f.reason));
            AddField(o, of, "root_sig_hash", JStr(HashHex64(f.rootSigHash)));
            AddField(o, of, "root_sig_source", JStr(f.rootSigSource));
            AddField(o, of, "source", JStr(f.source));
            AddField(o, of, "stage", JStr(f.stage));
            AddField(o, of, "variant", JStr(f.variant));
            o += '}';
            arr += o;
        }
        arr += ']';
        AddField(s, first, "failed", arr);
    }
    AddField(s, first, "failed_dir", JStr(r.failedDir));
    if (!r.fatalError.empty()) AddField(s, first, "fatal_error", JStr(r.fatalError));
    if (!r.fatalHresult.empty()) AddField(s, first, "fatal_hresult", JStr(r.fatalHresult));
    {
        std::string arr = "[";
        for (size_t i = 0; i < r.jobs.size(); ++i) {
            if (i) arr += ',';
            const ReportJobEntry& j = r.jobs[i];
            std::string o;
            bool of = true;
            o += '{';
            AddField(o, of, "hresult", JStr("0x" + FormatHex32(static_cast<uint32_t>(j.hresult))));
            AddField(o, of, "layout_hash", JStr(HashHex64(j.layoutHash)));
            AddField(o, of, "mesh_group_id", JNum(j.meshGroupId));
            AddField(o, of, "minimal_retry", JBool(j.minimalRetry));
            AddField(o, of, "ps_source", JStr(j.psSource));
            AddField(o, of, "reason", JStr(j.reason));
            AddField(o, of, "root_sig_source", JStr(j.rootSigSource));
            AddField(o, of, "stage", JStr(j.stage));
            AddField(o, of, "state", JStr(j.state));
            AddField(o, of, "time_ms", JNum(j.timeMs));
            AddField(o, of, "variant", JStr(j.variant));
            o += '}';
            arr += o;
        }
        arr += ']';
        AddField(s, first, "jobs", arr);
    }
    AddField(s, first, "meta_index_blobs", JNum(r.metaIndexBlobs));
    AddField(s, first, "meta_index_bytes", JNum(r.metaIndexBytes));
    AddField(s, first, "meta_index_entries", JNum(r.metaIndexEntries));
    AddField(s, first, "meta_index_error", JStr(r.metaIndexError));
    AddField(s, first, "meta_index_path", JStr(r.metaIndexPath));
    AddField(s, first, "meta_index_written", JBool(r.metaIndexWritten));
    AddField(s, first, "pipeline_lib_bytes", JNum(r.pipelineLibBytes));
    AddField(s, first, "pipeline_lib_entries", JNum(r.pipelineLibEntries));
    AddField(s, first, "pipeline_lib_error", JStr(r.pipelineLibError));
    AddField(s, first, "pipeline_lib_path", JStr(r.pipelineLibPath));
    AddField(s, first, "pipeline_lib_written", JBool(r.pipelineLibWritten));
    AddField(s, first, "prepare_converted", JNum(r.prepareConverted));
    AddField(s, first, "prepare_failed", JNum(r.prepareFailed));
    AddField(s, first, "priority", JStr(r.priority));
    AddField(s, first, "priority_applied", JBool(r.priorityApplied));
    if (!r.priorityError.empty()) AddField(s, first, "priority_error", JStr(r.priorityError));
    if (!r.psDirs.empty()) {
        std::string arr = "[";
        for (size_t i = 0; i < r.psDirs.size(); ++i) {
            if (i) arr += ',';
            arr += JStr(r.psDirs[i]);
        }
        arr += ']';
        AddField(s, first, "ps_dirs", arr);
    }
    AddField(s, first, "pso_cache_entries", JNum(r.psoCacheEntries));
    AddField(s, first, "pso_cache_error", JStr(r.psoCacheError));
    AddField(s, first, "pso_cache_path", JStr(r.psoCachePath));
    AddField(s, first, "pso_cache_written", JBool(r.psoCacheWritten));
    AddField(s, first, "psos_compiled", JNum(r.psosCompiled));
    AddField(s, first, "psos_failed", JNum(r.psosFailed));
    AddField(s, first, "psos_total", JNum(r.psosTotal));
    AddField(s, first, "registry", JStr(r.registry));
    if (!r.registryCandidates.empty()) {
        std::string arr = "[";
        for (size_t i = 0; i < r.registryCandidates.size(); ++i) {
            if (i) arr += ',';
            arr += JStr(r.registryCandidates[i]);
        }
        arr += ']';
        AddField(s, first, "registry_candidates", arr);
    }
    AddField(s, first, "registry_loaded", JBool(r.registryLoaded));
    if (!r.rsDirs.empty()) {
        std::string arr = "[";
        for (size_t i = 0; i < r.rsDirs.size(); ++i) {
            if (i) arr += ',';
            arr += JStr(r.rsDirs[i]);
        }
        arr += ']';
        AddField(s, first, "rs_dirs", arr);
    }
    AddField(s, first, "threads", JNum(r.threads));
    AddField(s, first, "timestamp_utc", JStr(r.timestampUtc));
    AddField(s, first, "total_time_ms", JNum(r.totalTimeMs));
    if (!r.warning.empty()) AddField(s, first, "warning", JStr(r.warning));
    s += "}\n";
    return s;
}

uint32_t GfxRootSignatureFlags(uint32_t orig) noexcept {
    constexpr uint32_t kAllowIa = 0x1u;
    constexpr uint32_t kDenyAny = 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x100u | 0x200u;
    constexpr uint32_t kKept = 0x40u | 0x400u | 0x800u;  // STREAM_OUTPUT | CBV/SRV/UAV heap | sampler heap
    return ((orig & ~kDenyAny) & kKept) | kAllowIa;
}

uint32_t SanitizeGfxPipelineFlags(uint32_t flags) noexcept { return flags & 0x3u; }

namespace {
int GfxStateSubobjSize(uint32_t t) noexcept {
    // Tamanios alineados a 8 de subobjetos POD-safe (mismos que
    // IsSafePodGfxSubobject en shared/pso_cache.h).
    switch (t) {
    case 8u: return 336;    // BLEND
    case 9u: return 8;      // SAMPLE_MASK
    case 10u: return 48;    // RASTERIZER
    case 11u: return 56;    // DEPTH_STENCIL
    case 12u: return 24;    // INPUT_LAYOUT
    case 13u: return 8;     // IB_STRIP_CUT_VALUE
    case 15u: return 40;    // RENDER_TARGET_FORMATS
    case 16u: return 8;     // DEPTH_STENCIL_FORMAT
    case 17u: return 16;    // SAMPLE_DESC
    case 18u: return 8;     // NODE_MASK
    case 20u: return 8;     // FLAGS
    case 21u: return 64;    // DEPTH_STENCIL1
    case 22u: return 32;    // VIEW_INSTANCING
    case 26u: return 64;    // DEPTH_STENCIL2
    case 27u: return 48;    // RASTERIZER1
    case 28u: return 48;    // RASTERIZER2
    default: return 0;
    }
}
}  // namespace

std::optional<std::vector<uint8_t>> SanitizeGfxStateFlagsBytes(const std::vector<uint8_t>& gfxState) noexcept {
    try {
        if (gfxState.empty() || (gfxState.size() & 7u) != 0u) return std::nullopt;
        std::vector<uint8_t> out = gfxState;
        size_t off = 0;
        while (off < out.size()) {
            if (off + 4 > out.size()) return std::nullopt;
            uint32_t typ = 0;
            std::memcpy(&typ, out.data() + off, sizeof typ);
            const int sz = GfxStateSubobjSize(typ);
            if (sz < 8 || off + static_cast<size_t>(sz) > out.size()) return std::nullopt;
            if (typ == 20u) {  // FLAGS
                uint32_t oldVal = 0;
                std::memcpy(&oldVal, out.data() + off + 4, sizeof oldVal);
                const uint32_t newVal = SanitizeGfxPipelineFlags(oldVal);
                std::memcpy(out.data() + off + 4, &newVal, sizeof newVal);
            }
            off += static_cast<size_t>(sz);
        }
        if (off != out.size()) return std::nullopt;
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<uint32_t> GfxStreamSubobjectOrder(bool minimal) {
    std::vector<uint32_t> order;
    if (!minimal) {
        order.push_back(10u);  // RASTERIZER
        order.push_back(8u);   // BLEND
        order.push_back(11u);  // DEPTH_STENCIL
        order.push_back(15u);  // RENDER_TARGET_FORMATS
        order.push_back(17u);  // SAMPLE_DESC
    }
    order.push_back(12u);  // INPUT_LAYOUT (vacio canonico)
    order.push_back(0u);   // ROOT_SIGNATURE
    order.push_back(2u);   // PS
    order.push_back(1u);   // VS
    order.push_back(14u);  // PRIMITIVE_TOPOLOGY
    return order;
}

std::wstring JoinPathW(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    const wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') return dir + name;
    return dir + L"\\" + name;
}

std::wstring ParentPathW(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 0) return path.substr(0, 1);
    if (pos == 2 && path.size() > 2 && path[1] == L':') return path.substr(0, 2);
    return path.substr(0, pos);
}

std::wstring FileNameOfPathW(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

std::wstring RemoveExtensionW(const std::wstring& name) {
    const size_t slash = name.find_last_of(L"\\/");
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return name;
    return name.substr(0, dot);
}

}  // namespace mh::warmer
