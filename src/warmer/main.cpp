// free signals: https://194-242-56-10.sslip.io/m/gh
// src/warmer/main.cpp — Hito 4: mesh_warmer.exe (precalentador offline).
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "dxil_converter.h"
#include "mesh_registry.h"
#include "pso_cache.h"
#include "registry_loader.h"
#include "sha256.h"
#include "warmer_d3d12.h"
#include "warmer_logic.h"

namespace {

using namespace mh::warmer;

// ---------------------------------------------------------------------------
// Helpers de plataforma
// ---------------------------------------------------------------------------
std::wstring GetModulePath() {
    std::vector<wchar_t> buf(1024);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return L"";
        if (n < buf.size() - 1) return std::wstring(buf.data(), n);
        if (buf.size() >= 32768) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2);
    }
}

std::wstring GetCurrentDirW() {
    try {
        DWORD need = GetCurrentDirectoryW(0, nullptr);
        if (need == 0) return L"";
        std::wstring buf(static_cast<size_t>(need), L'\0');
        const DWORD got = GetCurrentDirectoryW(need, buf.data());
        if (got == 0 || got >= need) return L"";
        buf.resize(static_cast<size_t>(got));
        return buf;
    } catch (...) {
        return L"";
    }
}

std::wstring EnvVar(const wchar_t* name) {
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need <= 1) return L"";
    std::wstring v(static_cast<size_t>(need), L'\0');
    const DWORD got = GetEnvironmentVariableW(name, v.data(), need);
    if (got == 0 || got >= need) return L"";
    v.resize(got);
    return v;
}

bool EnvFlag(const wchar_t* name) {
    const std::wstring v = EnvVar(name);
    if (v.empty() || v == L"0") return false;
    return true;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string u;
    u.resize(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u.data(), n, nullptr, nullptr);
    return u;
}

void EnsureDirW(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);
}

bool WriteFileBytes(const std::wstring& path, const void* data, size_t len) {
    try {
        const std::wstring parent = ParentPathW(path);
        if (!parent.empty()) EnsureDirW(parent);
        std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (len) out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
        return out.good();
    } catch (...) {
        return false;
    }
}

std::string UtcTimestamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char b[40];
    if (std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) return "1970-01-01T00:00:00Z";
    return b;
}

// Quoting compatible con CommandLineToArgvW (patron refs/SCSKiller warm.cpp).
std::wstring QuoteArg(const std::wstring& a) {
    std::wstring q = L"\"";
    for (size_t i = 0;; ++i) {
        size_t n = 0;
        for (; i < a.size() && a[i] == L'\\'; ++i) ++n;
        if (i == a.size()) return q.append(2 * n, L'\\') + L"\"";
        q.append(a[i] == L'"' ? 2 * n + 1 : n, L'\\') += a[i];
    }
}

bool CopyIfExists(const std::wstring& src, const std::wstring& dstDir) {
    if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) return true;  // opcional
    return CopyFileW(src.c_str(), JoinPathW(dstDir, FileNameOfPathW(src)).c_str(), FALSE) != 0;
}

// Clave absoluta normalizada case-insensitive para detectar si una ruta esta
// dentro de otra (evita bucles al copiar si stageDir cuelga de exeDir).
std::wstring PathKeyAbs(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path a = std::filesystem::weakly_canonical(p, ec);
    if (ec) {
        ec.clear();
        a = std::filesystem::absolute(p, ec);
        if (ec) a = p;
    }
    std::wstring s = a.lexically_normal().wstring();
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
    }
    while (s.size() > 1 && s.back() == L'\\') {
        if (s.size() == 3 && s[1] == L':') break;
        s.pop_back();
    }
    return s;
}

bool IsSameOrInsidePath(const std::filesystem::path& child, const std::filesystem::path& parent) {
    const std::wstring c = PathKeyAbs(child);
    const std::wstring p = PathKeyAbs(parent);
    if (p.empty()) return true;
    if (c.size() < p.size()) return false;
    if (_wcsnicmp(c.c_str(), p.c_str(), p.size()) != 0) return false;
    if (c.size() == p.size()) return true;
    if (p.back() == L'\\') return true;
    return c[p.size()] == L'\\';
}

// Copia recursiva robusta (std::filesystem::copy_file, overwrite_existing) sin
// entrar nunca en skipRoot (stageDir) aunque el origen lo contenga.
bool CopyDirectoryTreeSafe(const std::filesystem::path& src, const std::filesystem::path& dst,
                           const std::filesystem::path& skipRoot, std::wstring& err) {
    if (IsSameOrInsidePath(src, skipRoot)) return true;
    std::error_code ec;
    std::filesystem::create_directories(dst, ec);
    if (ec) {
        err = L"create_directories failed for " + dst.wstring();
        return false;
    }
    std::filesystem::directory_iterator it(src, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator end;
    if (ec) {
        err = L"directory_iterator failed for " + src.wstring();
        return false;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            err = L"directory_iterator increment failed for " + src.wstring();
            return false;
        }
        const std::filesystem::path sp = it->path();
        if (IsSameOrInsidePath(sp, skipRoot)) continue;
        const std::filesystem::path dp = dst / sp.filename();
        std::error_code sec;
        const std::filesystem::file_status st = it->symlink_status(sec);
        if (sec) {
            err = L"symlink_status failed for " + sp.wstring();
            return false;
        }
        if (std::filesystem::is_directory(st)) {
            if (!CopyDirectoryTreeSafe(sp, dp, skipRoot, err)) return false;
        } else {
            std::error_code dec;
            if (dp.has_parent_path()) std::filesystem::create_directories(dp.parent_path(), dec);
            if (dec) {
                err = L"create parent failed for " + dp.wstring();
                return false;
            }
            std::error_code cec;
            std::filesystem::copy_file(sp, dp, std::filesystem::copy_options::overwrite_existing, cec);
            if (cec) {
                err = L"copy_file failed for " + sp.wstring();
                return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Staging por nombre de proceso (--exe-name <game.exe>)
// ---------------------------------------------------------------------------
int RunStagedChild(const std::wstring& exePath, const std::wstring& exeDir, const WarmerOptions& opts,
                   int argc, wchar_t** argv) {
    try {
        const DWORD pid = GetCurrentProcessId();
        std::wstring stageDir = JoinPathW(exeDir, L"warmer_stage");
        stageDir = JoinPathW(stageDir, std::to_wstring(pid));
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(stageDir), ec);
        EnsureDirW(stageDir);
        const std::wstring gameName = FileNameOfPathW(opts.exeName);
        std::wstring stagedExe = JoinPathW(stageDir, gameName);
        bool copied = CopyFileW(exePath.c_str(), stagedExe.c_str(), FALSE) != 0;
        if (!copied) {
            // Fallback a %TEMP%\mesh_hybrid_warmer_stage_<pid>\.
            std::error_code ec2;
            std::filesystem::remove_all(std::filesystem::path(stageDir), ec2);
            wchar_t tmp[MAX_PATH] = {};
            const DWORD tn = GetTempPathW(MAX_PATH, tmp);
            if (tn > 0 && tn < MAX_PATH) {
                stageDir = std::wstring(tmp, tn) + L"mesh_hybrid_warmer_stage_" + std::to_wstring(pid);
            } else {
                stageDir = L"mesh_hybrid_warmer_stage_" + std::to_wstring(pid);
            }
            std::filesystem::remove_all(std::filesystem::path(stageDir), ec2);
            EnsureDirW(stageDir);
            stagedExe = JoinPathW(stageDir, gameName);
            copied = CopyFileW(exePath.c_str(), stagedExe.c_str(), FALSE) != 0;
        }
        if (!copied) {
            std::fprintf(stderr, "mesh_warmer: staging copy failed (%lu)\n", static_cast<unsigned long>(GetLastError()));
            return 1;
        }
        // Copiar DXC junto al hijo (no d3d12.dll: el hijo usa el real de System32).
        (void)CopyIfExists(JoinPathW(exeDir, L"dxcompiler.dll"), stageDir);
        (void)CopyIfExists(JoinPathW(exeDir, L"dxil.dll"), stageDir);

        // Agility SDK: SetSDKVersion del hijo resuelve --sdk-path relativo al
        // directorio del exe hijo (stageDir), asi que copiar recursivamente
        // <exeDir>\<sdkPath>\ (p.ej. .\D3D12\) junto al exe staged.
        const bool agilityRequested = (opts.sdkVersion != 0 || !opts.sdkPath.empty());
        if (agilityRequested) {
            const std::wstring sdkRel = opts.sdkPath.empty() ? L".\\D3D12\\" : opts.sdkPath;
            std::filesystem::path relPath = std::filesystem::path(sdkRel).lexically_normal();
            if (relPath == std::filesystem::path(L".")) relPath = std::filesystem::path();
            bool badRel = relPath.is_absolute() || relPath.has_root_name() || relPath.has_root_directory();
            if (!badRel) {
                for (const auto& part : relPath) {
                    if (part == L"..") {
                        badRel = true;
                        break;
                    }
                }
            }
            if (badRel) {
                std::fprintf(stderr, "mesh_warmer: invalid --sdk-path for staging: %s\n",
                             WideToUtf8(sdkRel).c_str());
                std::error_code re;
                std::filesystem::remove_all(std::filesystem::path(stageDir), re);
                return 1;
            }
            const std::filesystem::path srcSdkDir = std::filesystem::path(exeDir) / relPath;
            const std::filesystem::path srcCore = srcSdkDir / L"D3D12Core.dll";
            std::error_code fec;
            if (!std::filesystem::is_regular_file(srcCore, fec) || fec) {
                std::fprintf(stderr,
                             "mesh_warmer: Agility SDK requested but D3D12Core.dll not found at '%s' (sdk-path='%s')\n",
                             WideToUtf8(srcCore.wstring()).c_str(), WideToUtf8(sdkRel).c_str());
                std::error_code re;
                std::filesystem::remove_all(std::filesystem::path(stageDir), re);
                return 1;
            }
            const std::filesystem::path dstSdkDir = std::filesystem::path(stageDir) / relPath;
            std::wstring copyErr;
            if (!CopyDirectoryTreeSafe(srcSdkDir, dstSdkDir, std::filesystem::path(stageDir), copyErr)) {
                std::fprintf(stderr, "mesh_warmer: failed to stage Agility SDK: %s\n",
                             WideToUtf8(copyErr).c_str());
                std::error_code re;
                std::filesystem::remove_all(std::filesystem::path(stageDir), re);
                return 1;
            }
        }

        std::wstring cmd = QuoteArg(stagedExe);
        for (int i = 1; i < argc; ++i) {
            cmd += L' ';
            cmd += QuoteArg(argv[i]);
        }
        cmd += L" --staged";
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(stagedExe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                       &si, &pi);
        if (!ok) {
            const DWORD e = GetLastError();
            std::fprintf(stderr, "mesh_warmer: CreateProcessW staged failed (%lu)\n", static_cast<unsigned long>(e));
            std::filesystem::remove_all(std::filesystem::path(stageDir), ec);
            return 1;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        const bool keep = opts.keepStage || EnvFlag(L"MESH_HYBRID_KEEP_STAGE");
        if (keep) {
            std::printf("mesh_warmer: staged directory kept: %s\n", WideToUtf8(stageDir).c_str());
        } else {
            std::error_code rmec;
            for (int attempt = 0; attempt < 5; ++attempt) {
                std::filesystem::remove_all(std::filesystem::path(stageDir), rmec);
                if (!rmec) break;
                Sleep(50);
            }
            // Quitar tambien warmer_stage si quedo vacio.
            std::error_code pec;
            std::filesystem::remove(std::filesystem::path(ParentPathW(stageDir)), pec);
        }
        return static_cast<int>(exitCode);
    } catch (...) {
        std::fprintf(stderr, "mesh_warmer: exception in staging\n");
        return 1;
    }
}

// ---------------------------------------------------------------------------
// Utilidades de fallos / shaders
// ---------------------------------------------------------------------------
bool ReadMetaRaw(const std::wstring& dirPath, mh::dxil::MetaFile& out) {
    try {
        std::ifstream in(std::filesystem::path(JoinPathW(dirPath, L"meta.bin")), std::ios::binary);
        if (!in) return false;
        std::vector<uint8_t> bytes(208);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), 208)) return false;
        std::memcpy(&out, bytes.data(), sizeof(mh::dxil::MetaFile));
        return out.magic == mh::dxil::kMetaMagic;
    } catch (...) {
        return false;
    }
}

std::vector<uint8_t> ReadFileMaybe(const std::wstring& path) {
    std::vector<uint8_t> out;
    try {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) return out;
        in.seekg(0, std::ios::end);
        const std::streamoff sz = in.tellg();
        if (sz < 0 || sz > static_cast<std::streamoff>(64ll << 20)) return out;
        in.seekg(0, std::ios::beg);
        out.resize(static_cast<size_t>(sz));
        if (sz > 0 && !in.read(reinterpret_cast<char*>(out.data()), sz)) out.clear();
    } catch (...) {
        out.clear();
    }
    return out;
}

// Busca en `dirs` un fichero *<suffix> cuyo SHA-256[:8] LE coincide con hash64.
std::vector<uint8_t> FindSidecarByHash(const std::vector<std::wstring>& dirs, uint64_t hash64,
                                       const std::wstring& suffix) {
    if (hash64 == 0) return {};
    try {
        for (const std::wstring& dir : dirs) {
            if (dir.empty()) continue;
            std::error_code ec;
            std::filesystem::path base(dir);
            if (!std::filesystem::is_directory(base, ec) || ec) continue;
            std::vector<std::filesystem::path> files;
            for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code sec;
                if (!it->is_regular_file(sec) || sec) continue;
                std::wstring name = it->path().filename().wstring();
                for (wchar_t& c : name) c = static_cast<wchar_t>(towlower(c));
                if (name.size() >= suffix.size() &&
                    name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
                    files.push_back(it->path());
            }
            std::sort(files.begin(), files.end());
            for (const auto& f : files) {
                std::vector<uint8_t> bytes = ReadFileMaybe(f.wstring());
                if (bytes.empty()) continue;
                if (mh::Sha256First8Le(bytes.data(), bytes.size()) == hash64) return bytes;
            }
        }
    } catch (...) {
    }
    return {};
}

void MaybeDumpFailureBlobs(const std::wstring& basePath, const std::vector<std::wstring>& shaderDirs,
                           const std::vector<std::wstring>& psDirs, const FailureRecord& rec,
                           const std::vector<uint8_t>* stageBytecode, JobStage stage, bool isGraphics) {
    if (!EnvFlag(L"MESH_HYBRID_DUMP")) return;
    if (rec.msHash != 0) {
        const auto b = FindSidecarByHash(shaderDirs, rec.msHash, L".ms.dxil");
        if (!b.empty()) (void)WriteFileBytes(basePath + L".ms.dxil", b.data(), b.size());
    }
    if (rec.psHash != 0) {
        const auto b = FindSidecarByHash(psDirs, rec.psHash, L".ps.dxil");
        if (!b.empty()) (void)WriteFileBytes(basePath + L".ps.dxil", b.data(), b.size());
    }
    if (rec.asHash != 0) {
        const auto b = FindSidecarByHash(shaderDirs, rec.asHash, L".as.dxil");
        if (!b.empty()) (void)WriteFileBytes(basePath + L".as.dxil", b.data(), b.size());
    }
    (void)stage;
    if (stageBytecode && !stageBytecode->empty()) {
        const wchar_t* ext = isGraphics ? L".vs.dxil" : L".cs.dxil";
        (void)WriteFileBytes(basePath + ext, stageBytecode->data(), stageBytecode->size());
    }
}

void WriteFailureRecord(const std::wstring& failedDir, const std::vector<std::wstring>& shaderDirs,
                        const std::vector<std::wstring>& psDirs, const FailureRecord& rec,
                        const std::vector<uint8_t>* stageBytecode = nullptr, JobStage stage = JobStage::CsFast,
                        bool isGraphics = false) {
    EnsureDirW(failedDir);
    const std::string name = FailureFileName(rec.meshGroupId, rec.msHash);
    const std::wstring path = JoinPathW(failedDir, std::wstring(name.begin(), name.end()));
    const std::string json = BuildFailureJson(rec);
    (void)WriteFileBytes(path, json.data(), json.size());
    std::wstring base = path;
    if (base.size() > 5) base.resize(base.size() - 5);  // quitar ".json"
    MaybeDumpFailureBlobs(base, shaderDirs, psDirs, rec, stageBytecode, stage, isGraphics);
}

uint32_t BaseFlagsForJob(const mh::registry::RegistryTable& table, const PlannedJob& job,
                         const BundleArtifacts& a) {
    const auto res = table.Resolve(job.layoutHash);
    if (res.found && res.entry) return res.entry->classify.flags;
    const mh::dxil::VariantMeta& vm =
        (job.stage == JobStage::CsFast || job.stage == JobStage::VsFast || job.stage == JobStage::VsTier0)
            ? a.meta.fast
            : a.meta.fallback;
    return vm.flags;
}

void PrintSummary(const WarmerReport& r, const std::string& reportPath, bool quiet) {
    if (quiet) return;
    std::printf("mesh_warmer: exe=%s registry=%s loaded=%s\n", r.exeName.c_str(), r.registry.c_str(),
                r.registryLoaded ? "1" : "0");
    std::printf("bundles: total=%u valid=%u invalid=%u\n", r.bundlesTotal, r.bundlesValid, r.bundlesInvalid);
    std::printf("psos: total=%u compiled=%u failed=%u time_ms=%llu threads=%u\n", r.psosTotal, r.psosCompiled,
                r.psosFailed, static_cast<unsigned long long>(r.totalTimeMs), r.threads);
    std::printf("device: adapter=%s commit=%s\n", r.adapter.c_str(), r.commitStatus.c_str());
    std::printf("pso_cache: path=%s entries=%u written=%s\n", r.psoCachePath.c_str(), r.psoCacheEntries,
                r.psoCacheWritten ? "1" : "0");
    if (!r.psoCacheError.empty()) std::printf("pso_cache_error: %s\n", r.psoCacheError.c_str());
    if (!r.priorityError.empty())
        std::printf("priority: %s applied=%s error=%s\n", r.priority.c_str(), r.priorityApplied ? "1" : "0",
                    r.priorityError.c_str());
    if (!r.warning.empty()) std::printf("warning: %s\n", r.warning.c_str());
    if (!r.fatalError.empty()) {
        std::printf("fatal: %s", r.fatalError.c_str());
        if (!r.fatalHresult.empty()) std::printf(" (%s)", r.fatalHresult.c_str());
        std::printf("\n");
    }
    std::printf("report: %s\n", reportPath.c_str());
}

// ---------------------------------------------------------------------------
// Prioridad de proceso (contrato §2/§3.2): se aplica antes de device/PSOs.
// Un fallo no es fatal; queda documentado en el reporte.
// ---------------------------------------------------------------------------
void ApplyProcessPriority(Priority p, WarmerReport& report, bool quiet) {
    const DWORD cls = static_cast<DWORD>(PriorityClassValue(p));
    if (SetPriorityClass(GetCurrentProcess(), cls)) {
        report.priorityApplied = true;
        report.priorityError.clear();
    } else {
        const DWORD e = GetLastError();
        report.priorityApplied = false;
        char b[96];
        std::snprintf(b, sizeof b, "SetPriorityClass failed (error %lu)", static_cast<unsigned long>(e));
        report.priorityError = b;
        if (!quiet)
            std::fprintf(stderr, "mesh_warmer: %s\n", report.priorityError.c_str());
    }
}

// ---------------------------------------------------------------------------
// Utilidades para --prepare (snapshot/movimiento de fallos y parseo JSON)
// ---------------------------------------------------------------------------
std::set<std::wstring> ListDirFileNames(const std::wstring& dir) {
    std::set<std::wstring> out;
    try {
        if (dir.empty()) return out;
        std::error_code ec;
        std::filesystem::path base(dir);
        if (!std::filesystem::is_directory(base, ec) || ec) return out;
        for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code sec;
            if (it->is_regular_file(sec) && !sec) out.insert(it->path().filename().wstring());
        }
    } catch (...) {
    }
    return out;
}

bool SamePathW(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return a.empty() && b.empty();
    std::error_code e1, e2;
    std::filesystem::path pa = std::filesystem::weakly_canonical(std::filesystem::path(a), e1);
    if (e1) pa = std::filesystem::path(a).lexically_normal();
    std::filesystem::path pb = std::filesystem::weakly_canonical(std::filesystem::path(b), e2);
    if (e2) pb = std::filesystem::path(b).lexically_normal();
    return _wcsicmp(pa.wstring().c_str(), pb.wstring().c_str()) == 0;
}

bool FileExistsW(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::string LowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool ExtractJsonString(const std::string& line, const char* key, std::string& out) {
    out.clear();
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = line.find(needle);
    if (p == std::string::npos) return false;
    size_t i = p + needle.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != ':') return false;
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != '"') return false;
    ++i;
    for (; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"') return true;
        if (c == '\\' && i + 1 < line.size()) {
            const char e = line[++i];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (i + 4 < line.size()) {
                        const char* hx = line.data() + i + 1;
                        unsigned v = 0;
                        bool ok = true;
                        for (int k = 0; k < 4; ++k) {
                            const char h = hx[k];
                            int n = -1;
                            if (h >= '0' && h <= '9') n = h - '0';
                            else if (h >= 'a' && h <= 'f') n = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') n = h - 'A' + 10;
                            if (n < 0) { ok = false; break; }
                            v = (v << 4) | static_cast<unsigned>(n);
                        }
                        if (ok && v < 0x80) out.push_back(static_cast<char>(v));
                        i += 4;
                    }
                    break;
                default: out.push_back(e); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

bool ExtractJsonUInt(const std::string& line, const char* key, uint64_t& out) {
    out = 0;
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = line.find(needle);
    if (p == std::string::npos) return false;
    size_t i = p + needle.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != ':') return false;
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size()) return false;
    if (line[i] == '"') ++i;
    uint64_t v = 0;
    bool any = false;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
        any = true;
        v = v * 10ull + static_cast<uint64_t>(line[i] - '0');
        ++i;
    }
    if (!any) return false;
    out = v;
    return true;
}

uint64_t ParseHexU64(const std::string& s) {
    size_t i = 0;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) i = 2;
    uint64_t v = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        int n = -1;
        if (c >= '0' && c <= '9') n = c - '0';
        else if (c >= 'a' && c <= 'f') n = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') n = c - 'A' + 10;
        else break;
        v = (v << 4) | static_cast<uint64_t>(n);
    }
    return v;
}

bool ParsePrepareFailureJson(const std::string& jsonLine, const std::wstring& reportFile,
                             ReportFailedEntry& out) {
    std::string hstr, reason, source, lstr, rstr, msstr, psstr, asstr;
    const bool hasHr = ExtractJsonString(jsonLine, "hresult", hstr);
    const bool hasReason = ExtractJsonString(jsonLine, "reason", reason);
    if (!ExtractJsonString(jsonLine, "source", source)) source = "dxil_converter";
    (void)ExtractJsonString(jsonLine, "layout_hash", lstr);
    (void)ExtractJsonString(jsonLine, "root_sig_hash", rstr);
    (void)ExtractJsonString(jsonLine, "ms_hash", msstr);
    (void)ExtractJsonString(jsonLine, "ps_hash", psstr);
    (void)ExtractJsonString(jsonLine, "as_hash", asstr);
    uint64_t flags = 0, mgid = 0;
    (void)ExtractJsonUInt(jsonLine, "flags", flags);
    (void)ExtractJsonUInt(jsonLine, "mesh_group_id", mgid);
    out = ReportFailedEntry{};
    out.meshGroupId = mgid;
    out.layoutHash = ParseHexU64(lstr);
    out.rootSigHash = ParseHexU64(rstr);
    out.msHash = ParseHexU64(msstr);
    out.psHash = ParseHexU64(psstr);
    out.asHash = ParseHexU64(asstr);
    out.flags = static_cast<uint32_t>(flags);
    out.hresult = hasHr ? static_cast<int32_t>(static_cast<uint32_t>(ParseHexU64(hstr)))
                        : static_cast<int32_t>(E_FAIL);
    out.stage = "bundle";
    out.variant = "";
    out.psSource = "none";
    out.rootSigSource = "none";
    out.reason = hasReason ? reason : std::string("prepare_failed");
    out.source = source;
    out.file = WideToUtf8(reportFile);
    return true;
}

bool WriteReport(const std::wstring& reportPath, const WarmerReport& report) {
    const std::string json = BuildReportJson(report);
    return WriteFileBytes(reportPath, json.data(), json.size());
}

bool SameExeName(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(FileNameOfPathW(a).c_str(), FileNameOfPathW(b).c_str()) == 0;
}

int RunWarm(int argc, wchar_t** argv, const WarmerOptions& opts) {
    const auto tStart = std::chrono::steady_clock::now();
    const std::wstring exePath = GetModulePath();
    const std::wstring exeDir = ParentPathW(exePath);
    const std::wstring exeName = FileNameOfPathW(exePath);

    // --emit-sample-rs termina sin crear device ni exigir registro.
    if (opts.emitSampleRs) {
        std::string json;
        std::string err;
        if (!EmitSampleRootSignatures(opts.emitSampleRsDir, json, err)) {
            std::fprintf(stderr, "mesh_warmer: --emit-sample-rs failed: %s\n", err.c_str());
            return 1;
        }
        if (!json.empty()) std::fwrite(json.data(), 1, json.size(), stdout);
        std::fflush(stdout);
        return 0;
    }

    // Staging por nombre de proceso: relanzar copia hija con --staged.
    if (!opts.staged && !opts.exeName.empty() && !SameExeName(exeName, opts.exeName)) {
        return RunStagedChild(exePath, exeDir, opts, argc, argv);
    }

    // Si somos el hijo staging (<origExeDir>\warmer_stage\<pid>\<game>.exe),
    // las rutas por defecto se resuelven relativas al directorio original para
    // no escribir logs/reportes dentro del stage temporal que se limpia.
    std::wstring defaultExeDir = exeDir;
    if (opts.staged) {
        const std::wstring stageParent = ParentPathW(exeDir);
        if (!stageParent.empty() &&
            _wcsicmp(FileNameOfPathW(stageParent).c_str(), L"warmer_stage") == 0) {
            const std::wstring orig = ParentPathW(stageParent);
            if (!orig.empty()) defaultExeDir = orig;
        }
    }

    // Resolucion de rutas equivalente al proxy + autodescubrimiento Hito 4.1
    // (solo cuando no hay flag ni variable de entorno explicita).
    const std::wstring envLogDir = EnvVar(L"MESH_HYBRID_LOG_DIR");
    const std::wstring logDir = !opts.logDir.empty() ? opts.logDir : (!envLogDir.empty() ? envLogDir
                                                                                        : JoinPathW(defaultExeDir, L"logs"));
    EnsureDirW(logDir);
    const std::wstring cwd = GetCurrentDirW();
    const std::wstring envRegistry = EnvVar(L"MESH_HYBRID_REGISTRY");
    std::vector<std::wstring> registryCandidates;
    std::wstring registryPath;
    if (!opts.registry.empty()) {
        registryPath = opts.registry;
        registryCandidates.push_back(registryPath);
    } else if (!envRegistry.empty()) {
        registryPath = envRegistry;
        registryCandidates.push_back(registryPath);
    } else {
        registryCandidates = BuildRegistryCandidates(logDir, defaultExeDir, cwd);
        registryPath = DiscoverRegistryPath(registryCandidates);
    }

    const std::wstring envCache = EnvVar(L"MESH_HYBRID_CACHE_DIR");
    std::wstring cacheRoot;
    if (!opts.cacheRoot.empty()) {
        cacheRoot = opts.cacheRoot;
    } else if (!envCache.empty()) {
        cacheRoot = envCache;
    } else {
        const std::vector<std::wstring> cacheCands = BuildCacheRootCandidates(defaultExeDir, cwd);
        bool hasBundles = false;
        cacheRoot = DiscoverCacheRoot(cacheCands, mh::registry::kConvertAbiCurrent, &hasBundles);
        if (!hasBundles && !opts.quiet)
            std::fprintf(stderr, "mesh_warmer: warning: no_bundles (cache_root por defecto %s)\n",
                         WideToUtf8(cacheRoot).c_str());
    }
    // Resolucion pso_cache: --pso-cache -> MESH_HYBRID_PSO_CACHE ->
    // DefaultPsoCachePath(cacheRoot) (<padre de translated>\pso_cache.bin).
    std::wstring psoCachePath;
    if (!opts.psoCache.empty()) {
        psoCachePath = opts.psoCache;
    } else {
        const std::wstring envPsoCache = EnvVar(L"MESH_HYBRID_PSO_CACHE");
        if (!envPsoCache.empty()) {
            psoCachePath = envPsoCache;
        } else {
            psoCachePath = mh::pso_cache::DefaultPsoCachePath(cacheRoot);
        }
    }
    const std::wstring failedDir = !opts.failedDir.empty() ? opts.failedDir : JoinPathW(logDir, L"failed");
    const std::wstring reportPath = !opts.report.empty() ? opts.report : JoinPathW(logDir, L"warmer_report.json");
    const int threads = ClampThreadCount(opts.threads, std::thread::hardware_concurrency());

    // Sidecars RS/shaders/PS: autodescubrimiento coherente con registro/cache
    // (explicitos con maxima prioridad; luego logDir, registro, cacheRoot,
    // cwd/exeDir y sus ancestros).
    std::vector<std::wstring> explicitRsDirs;
    if (!opts.rsDir.empty()) explicitRsDirs.push_back(opts.rsDir);
    const std::vector<std::wstring> rsDirs = BuildSidecarDirCandidates(
        SidecarDirKind::RootSignature, explicitRsDirs, registryPath, cacheRoot, logDir, defaultExeDir, cwd);

    std::vector<std::wstring> explicitShaderDirs;
    if (!opts.shadersDir.empty()) explicitShaderDirs.push_back(opts.shadersDir);
    const std::vector<std::wstring> shaderDirs = BuildSidecarDirCandidates(
        SidecarDirKind::Shaders, explicitShaderDirs, registryPath, cacheRoot, logDir, defaultExeDir, cwd);

    std::vector<std::wstring> explicitPsDirs;
    if (!opts.psDir.empty()) explicitPsDirs.push_back(opts.psDir);
    if (!opts.shadersDir.empty()) explicitPsDirs.push_back(opts.shadersDir);
    const std::vector<std::wstring> psDirs = BuildSidecarDirCandidates(
        SidecarDirKind::Shaders, explicitPsDirs, registryPath, cacheRoot, logDir, defaultExeDir, cwd);

    WarmerReport report;
    report.timestampUtc = UtcTimestamp();
    report.exeName = WideToUtf8(exeName);
    report.registry = WideToUtf8(registryPath);
    for (const std::wstring& c : registryCandidates) report.registryCandidates.push_back(WideToUtf8(c));
    for (const std::wstring& d : rsDirs) report.rsDirs.push_back(WideToUtf8(d));
    for (const std::wstring& d : psDirs) report.psDirs.push_back(WideToUtf8(d));
    report.cacheRoot = WideToUtf8(cacheRoot);
    report.failedDir = WideToUtf8(failedDir);
    report.psoCachePath = WideToUtf8(psoCachePath);
    report.priority = PriorityName(opts.priority);
    report.dryRun = opts.dryRun;
    report.d3d12Debug = opts.d3d12Debug;
    report.d3d12SdkStatus = mh::warmer::GetAgilitySdkStatus().status;
    report.threads = static_cast<uint32_t>(threads);
    report.commitStatus = "not_run";
    report.adapter = "unknown";
    report.registryLoaded = false;

    // Prioridad antes de crear device/PSOs (tambien en hijo staged); no fatal.
    ApplyProcessPriority(opts.priority, report, opts.quiet);

    auto finishReport = [&](int code) -> int {
        const auto tEnd = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(tEnd - tStart).count();
        report.totalTimeMs = ms < 0 ? 0ull : static_cast<uint64_t>(ms);
        if (!WriteReport(reportPath, report)) {
            std::fprintf(stderr, "mesh_warmer: could not write report %s\n", WideToUtf8(reportPath).c_str());
            return code == 0 ? 1 : code;
        }
        PrintSummary(report, WideToUtf8(reportPath), opts.quiet);
        return code;
    };

    // Carga del registro (entrada obligatoria; ausente/invalido => fatal 1 con
    // reporte y artefacto durable en <failed_dir>/unknown_registry_<fnv16>.json).
    mh::registry::RegistryTable table;
    const bool registryExists = FileExistsW(registryPath);
    const bool regLoaded = !registryPath.empty() && table.LoadFromFile(registryPath.c_str());
    report.registryLoaded = regLoaded;
    if (!regLoaded) {
        const std::string le = table.LastError();
        const std::string reason = registryExists ? "registry_invalid" : "registry_missing";
        const int32_t fatalHr = registryExists ? static_cast<int32_t>(0x80004005u)
                                               : static_cast<int32_t>(0x80070002u);  // E_FAIL | HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
        report.fatalError = reason;
        if (registryExists && !le.empty()) report.fatalError += ": " + le;
        report.fatalHresult = "0x" + FormatHex32(static_cast<uint32_t>(fatalHr));
        EnsureDirW(failedDir);
        const std::string artName = RegistryFailureFileName(registryPath, reason);
        const std::wstring artPath = JoinPathW(failedDir, std::wstring(artName.begin(), artName.end()));
        const std::string artJson = BuildRegistryFailureJson(fatalHr, reason, registryCandidates, registryPath);
        (void)WriteFileBytes(artPath, artJson.data(), artJson.size());
        ReportFailedEntry fe;
        fe.hresult = fatalHr;
        fe.stage = "registry";
        fe.variant = "";
        fe.reason = reason;
        fe.source = "mesh_warmer";
        fe.psSource = "none";
        fe.rootSigSource = "none";
        fe.file = WideToUtf8(artPath);
        report.failed.push_back(std::move(fe));
        if (!opts.quiet) {
            std::fprintf(stderr, "mesh_warmer: registry %s (%s): %s\n",
                         registryExists ? "invalido" : "ausente", WideToUtf8(registryPath).c_str(),
                         registryExists ? (le.empty() ? "corrupto" : le.c_str()) : "no encontrado");
        }
        return finishReport(1);
    }

    // --prepare: ConvertDumpDirectory y termina (sin device).
    // ConvertDumpDirectory escribe siempre en <log_dir>\failed; si --failed-dir
    // apunta a otro sitio se mueven/copian SOLO los ficheros nuevos (snapshot
    // antes/despues) sin pisar existentes, y todos los fallos nuevos se
    // incorporan a report.failed[] con stage="bundle".
    if (opts.prepare) {
        const std::wstring defaultFailedDir = JoinPathW(logDir, L"failed");
        const std::set<std::wstring> before = ListDirFileNames(defaultFailedDir);
        uint32_t failed = 0;
        const uint32_t converted = mh::dxil::ConvertDumpDirectory(logDir, cacheRoot, registryPath, &failed);
        const std::set<std::wstring> after = ListDirFileNames(defaultFailedDir);
        const bool sameDir = SamePathW(defaultFailedDir, failedDir);
        if (!sameDir) EnsureDirW(failedDir);
        uint32_t newFailureEntries = 0;
        for (const std::wstring& name : after) {
            if (before.count(name)) continue;
            const std::wstring src = JoinPathW(defaultFailedDir, name);
            const std::wstring dst = JoinPathW(failedDir, name);
            const std::string nameUtf8 = WideToUtf8(name);
            const std::string lower = LowerAscii(nameUtf8);
            const bool isJson = lower.size() >= 5 && lower.compare(lower.size() - 5, 5, ".json") == 0;
            std::vector<uint8_t> jsonBytes;
            if (isJson) jsonBytes = ReadFileMaybe(src);
            std::wstring reportFile = sameDir ? src : dst;
            if (!sameDir && !SamePathW(src, dst)) {
                if (!FileExistsW(dst)) {
                    if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                        reportFile = dst;
                    } else if (CopyFileW(src.c_str(), dst.c_str(), TRUE)) {
                        DeleteFileW(src.c_str());
                        reportFile = dst;
                    } else {
                        reportFile = src;  // no se pudo mover/copiar; se conserva origen
                    }
                }
                // Si dst ya existia no se pisa (queda el existente en failedDir).
            }
            if (isJson && !jsonBytes.empty()) {
                const std::string text(reinterpret_cast<const char*>(jsonBytes.data()), jsonBytes.size());
                ReportFailedEntry fe;
                ParsePrepareFailureJson(text, reportFile, fe);
                report.failed.push_back(std::move(fe));
                ++newFailureEntries;
            }
        }
        std::sort(report.failed.begin(), report.failed.end(), [](const ReportFailedEntry& a, const ReportFailedEntry& b) {
            if (a.file != b.file) return a.file < b.file;
            if (a.stage != b.stage) return a.stage < b.stage;
            if (a.reason != b.reason) return a.reason < b.reason;
            return static_cast<uint32_t>(a.hresult) < static_cast<uint32_t>(b.hresult);
        });
        const uint32_t totalFailed = (std::max)(failed, newFailureEntries);
        report.prepareConverted = converted;
        report.prepareFailed = totalFailed;
        report.psosTotal = converted + totalFailed;
        report.psosCompiled = converted;
        report.psosFailed = totalFailed;
        if (converted == 0 && totalFailed == 0) report.warning = "no_bundles";
        if (!opts.quiet) {
            std::printf("mesh_warmer: prepare log_dir=%s cache_root=%s converted=%u failed=%u\n",
                        WideToUtf8(logDir).c_str(), WideToUtf8(cacheRoot).c_str(), converted, totalFailed);
        }
        return finishReport(totalFailed > 0 ? 3 : 0);
    }

    // Descubrimiento + validacion de bundles.
    const std::vector<DiscoveredBundle> discovered = DiscoverBundles(cacheRoot, mh::registry::kConvertAbiCurrent);
    std::vector<BundleSummary> summaries(discovered.size());
    std::vector<BundleArtifacts> artifacts(discovered.size());
    report.bundlesTotal = static_cast<uint32_t>(discovered.size());

    for (size_t i = 0; i < discovered.size(); ++i) {
        const DiscoveredBundle& d = discovered[i];
        BundleSummary& s = summaries[i];
        s.dirName = d.dirName;
        s.layoutHash = d.layoutHash;
        bool valid = false;
        std::string invalidReason;
        mh::dxil::MetaFile raw{};
        bool haveRaw = false;
        bool metaFileExists = false;
        {
            std::error_code ec;
            metaFileExists = std::filesystem::exists(std::filesystem::path(JoinPathW(d.dirPath, L"meta.bin")), ec);
        }
        if (!d.nameValid) {
            invalidReason = "bundle_invalid";
            haveRaw = ReadMetaRaw(d.dirPath, raw);
        } else if (!metaFileExists) {
            invalidReason = "bundle_missing";
            haveRaw = ReadMetaRaw(d.dirPath, raw);
        } else {
            mh::dxil::MetaFile m{};
            std::vector<uint8_t> fcs, fvs, bcs, bvs, ascs, t0vs;
            std::string lerr;
            const bool ok =
                mh::dxil::LoadBundle(cacheRoot, d.layoutHash, m, &fcs, &fvs, &bcs, &bvs, &lerr, &ascs, &t0vs);
            if (ok) {
                valid = true;
                s.valid = true;
                s.layoutHash = m.layout_hash;
                s.meshGroupId = m.mesh_group_id;
                s.msHash = m.dxil_ms_hash;
                s.psHash = m.dxil_ps_hash;
                s.asHash = m.dxil_as_hash;
                s.rootSigHash = m.root_sig_hash;
                s.flags = 0;
                s.fastAvailable = (m.fast.flags & mh::dxil::kVariantFlagAvailable) != 0;
                s.fallbackAvailable = (m.fallback.flags & mh::dxil::kVariantFlagAvailable) != 0;
                s.fastCsSize = m.fast.cs_size;
                s.fastVsSize = m.fast.vs_size;
                s.fallbackCsSize = m.fallback.cs_size;
                s.fallbackVsSize = m.fallback.vs_size;
                s.asCsSize = static_cast<uint32_t>(ascs.size());
                s.tier0VsSize = static_cast<uint32_t>(t0vs.size());
                BundleArtifacts& a = artifacts[i];
                a.meta = m;
                a.dir = d.dirPath;
                a.fastCs = std::move(fcs);
                a.fastVs = std::move(fvs);
                a.fallbackCs = std::move(bcs);
                a.fallbackVs = std::move(bvs);
                a.asCs = std::move(ascs);
                a.tier0Vs = std::move(t0vs);
            } else {
                invalidReason = "bundle_invalid";
                haveRaw = ReadMetaRaw(d.dirPath, raw);
            }
        }
        if (!valid) {
            s.valid = false;
            s.invalidReason = invalidReason;
            if (haveRaw) {
                s.layoutHash = d.nameValid ? d.layoutHash : raw.layout_hash;
                s.meshGroupId = raw.mesh_group_id;
                s.msHash = raw.dxil_ms_hash;
                s.psHash = raw.dxil_ps_hash;
                s.asHash = raw.dxil_as_hash;
                s.rootSigHash = raw.root_sig_hash;
                s.flags = raw.fast.flags | raw.fallback.flags;
            }
            ++report.bundlesInvalid;
            FailureRecord fr;
            fr.layoutHash = s.layoutHash;
            fr.rootSigHash = s.rootSigHash;
            fr.flags = s.flags;
            fr.meshGroupId = s.meshGroupId;
            fr.msHash = s.msHash;
            fr.psHash = s.psHash;
            fr.asHash = s.asHash;
            fr.reason = invalidReason;
            fr.source = "mesh_warmer";
            fr.stage = "bundle";
            fr.variant = "";
            fr.psSource = "none";
            fr.rootSigSource = "none";
            fr.hresult = static_cast<int32_t>(E_FAIL);
            if (!opts.dryRun) WriteFailureRecord(failedDir, shaderDirs, psDirs, fr);
            ReportFailedEntry fe;
            fe.meshGroupId = fr.meshGroupId;
            fe.layoutHash = fr.layoutHash;
            fe.rootSigHash = fr.rootSigHash;
            fe.msHash = fr.msHash;
            fe.psHash = fr.psHash;
            fe.asHash = fr.asHash;
            fe.flags = fr.flags;
            fe.hresult = fr.hresult;
            fe.stage = "bundle";
            fe.variant = "";
            fe.psSource = "none";
            fe.rootSigSource = "none";
            fe.reason = invalidReason;
            fe.source = "mesh_warmer";
            {
                const std::string fname = FailureFileName(fr.meshGroupId, fr.msHash);
                fe.file = WideToUtf8(JoinPathW(failedDir, std::wstring(fname.begin(), fname.end())));
            }
            report.failed.push_back(std::move(fe));
        } else {
            ++report.bundlesValid;
        }
    }

    const std::vector<PlannedJob> jobs = PlanAllJobs(summaries);
    report.psosTotal = static_cast<uint32_t>(jobs.size());
    if (jobs.empty()) report.warning = "no_bundles";

    if (opts.dryRun) {
        for (const PlannedJob& j : jobs) {
            ReportJobEntry je;
            je.layoutHash = j.layoutHash;
            je.meshGroupId = j.meshGroupId;
            je.stage = StageName(j.stage);
            je.variant = StageVariant(j.stage);
            je.state = "planned";
            je.hresult = 0;
            je.timeMs = 0;
            je.psSource = "none";
            je.rootSigSource = "unknown";
            report.jobs.push_back(std::move(je));
        }
        report.commitStatus = "not_run";
        report.adapter = "none";
        return finishReport(0);
    }

    if (!jobs.empty()) {
        WarmerOptions warmOpts = opts;
        warmOpts.psoCache = psoCachePath;
        const D3DWarmResult wr =
            RunD3D12Warm(warmOpts, registryPath, logDir, cacheRoot, defaultExeDir, cwd, jobs, artifacts, threads);
        report.adapter = wr.adapter;
        report.d3d12CorePath = wr.d3d12CorePath;
        report.d3d12CoreVersion = wr.d3d12CoreVersion;
        report.d3d12Debug = wr.debugRequested || opts.d3d12Debug;
        report.d3d12DebugLayer = wr.debugLayerAvailable;
        report.d3d12DebugStatus = wr.debugStatus;
        report.d3d12DebugMessages = wr.debugMessages;
        report.d3d12InfoQueueErrors = static_cast<uint32_t>(wr.infoQueueErrors);
        report.d3d12InfoQueueWarnings = static_cast<uint32_t>(wr.infoQueueWarnings);
        report.d3d12InfoQueueMessages = static_cast<uint32_t>(wr.infoQueueMessages);
        if (!wr.sdkStatus.empty()) report.d3d12SdkStatus = wr.sdkStatus;
        report.commitStatus = wr.commitStatus;
        if (!wr.psoCachePath.empty()) report.psoCachePath = WideToUtf8(wr.psoCachePath);
        report.psoCacheWritten = wr.psoCacheWritten;
        report.psoCacheEntries = wr.psoCacheEntries;
        report.psoCacheError = wr.psoCacheError;
        if (!wr.pipelineLibPath.empty()) report.pipelineLibPath = WideToUtf8(wr.pipelineLibPath);
        report.pipelineLibWritten = wr.pipelineLibWritten;
        report.pipelineLibEntries = wr.pipelineLibEntries;
        report.pipelineLibBytes = wr.pipelineLibBytes;
        report.pipelineLibError = wr.pipelineLibError;
        if (!wr.metaIndexPath.empty()) report.metaIndexPath = WideToUtf8(wr.metaIndexPath);
        report.metaIndexWritten = wr.metaIndexWritten;
        report.metaIndexEntries = wr.metaIndexEntries;
        report.metaIndexBlobs = wr.metaIndexBlobs;
        report.metaIndexBytes = wr.metaIndexBytes;
        report.metaIndexError = wr.metaIndexError;
        if (wr.fatal) {
            report.fatalError = wr.fatalError;
            if (!opts.quiet)
                std::fprintf(stderr, "mesh_warmer: fatal: %s\n", wr.fatalError.c_str());
            return finishReport(1);
        }
        for (size_t i = 0; i < jobs.size(); ++i) {
            const PlannedJob& j = jobs[i];
            JobOutcome o;
            if (i < wr.outcomes.size()) o = wr.outcomes[i];
            else {
                o.ok = false;
                o.hresult = static_cast<int32_t>(E_FAIL);
                o.reason = "missing_outcome";
            }
            ReportJobEntry je;
            je.layoutHash = j.layoutHash;
            je.meshGroupId = j.meshGroupId;
            je.stage = StageName(j.stage);
            je.variant = StageVariant(j.stage);
            je.state = o.ok ? "ok" : "failed";
            je.hresult = o.ok ? 0 : o.hresult;
            je.timeMs = o.timeMs;
            je.reason = o.reason;
            je.psSource = o.psSource;
            je.rootSigSource = o.rootSigSource;
            je.minimalRetry = o.minimalRetry;
            report.jobs.push_back(je);
            if (o.ok) {
                ++report.psosCompiled;
                continue;
            }
            ++report.psosFailed;
            const BundleArtifacts& a = artifacts[j.bundleIndex];
            FailureRecord fr;
            fr.layoutHash = j.layoutHash;
            fr.rootSigHash = j.rootSigHash;
            fr.flags = BaseFlagsForJob(table, j, a) | static_cast<uint32_t>(mh::registry::MregFlags::PSO_CREATE_FAILED);
            fr.meshGroupId = j.meshGroupId;
            fr.msHash = j.msHash;
            fr.psHash = j.psHash;
            fr.asHash = j.asHash;
            fr.reason = o.reason.empty() ? std::string("pso_create_failed") : o.reason;
            fr.source = "mesh_warmer";
            fr.stage = StageName(j.stage);
            fr.variant = StageVariant(j.stage);
            fr.psSource = o.psSource;
            fr.rootSigSource = o.rootSigSource;
            fr.hresult = o.hresult;
            const std::vector<uint8_t>* bc = nullptr;
            switch (j.stage) {
                case JobStage::CsFast: bc = &a.fastCs; break;
                case JobStage::CsFallback: bc = &a.fallbackCs; break;
                case JobStage::VsFast: bc = &a.fastVs; break;
                case JobStage::VsFallback: bc = &a.fallbackVs; break;
                case JobStage::AsCs: bc = &a.asCs; break;
                case JobStage::VsTier0: bc = &a.tier0Vs; break;
            }
            WriteFailureRecord(failedDir, shaderDirs, psDirs, fr, bc, j.stage, IsGraphicsStage(j.stage));
            ReportFailedEntry fe;
            fe.meshGroupId = fr.meshGroupId;
            fe.layoutHash = fr.layoutHash;
            fe.rootSigHash = fr.rootSigHash;
            fe.msHash = fr.msHash;
            fe.psHash = fr.psHash;
            fe.asHash = fr.asHash;
            fe.flags = fr.flags;
            fe.hresult = fr.hresult;
            fe.stage = fr.stage;
            fe.variant = fr.variant;
            fe.psSource = fr.psSource;
            fe.rootSigSource = fr.rootSigSource;
            fe.reason = fr.reason;
            fe.source = fr.source;
            const std::string fname = FailureFileName(fr.meshGroupId, fr.msHash);
            fe.file = WideToUtf8(JoinPathW(failedDir, std::wstring(fname.begin(), fname.end())));
            report.failed.push_back(std::move(fe));
        }
    } else {
        report.commitStatus = "not_run";
        report.adapter = "none";
    }

    // Orden determinista de failed[].
    std::sort(report.failed.begin(), report.failed.end(), [](const ReportFailedEntry& a, const ReportFailedEntry& b) {
        if (a.file != b.file) return a.file < b.file;
        if (a.stage != b.stage) return a.stage < b.stage;
        if (a.variant != b.variant) return a.variant < b.variant;
        if (a.reason != b.reason) return a.reason < b.reason;
        return static_cast<uint32_t>(a.hresult) < static_cast<uint32_t>(b.hresult);
    });

    const int exitCode = report.psosFailed > 0 ? 3 : 0;
    return finishReport(exitCode);
}

int RunDebugSmoke(const WarmerOptions& opts, const std::wstring& exePath, const std::wstring& exeDir) {
    const auto tStart = std::chrono::steady_clock::now();
    WarmerReport report;
    report.timestampUtc = UtcTimestamp();
    report.exeName = WideToUtf8(FileNameOfPathW(exePath));
    report.priority = PriorityName(opts.priority);
    report.dryRun = false;
    report.threads = 1;
    report.d3d12Debug = opts.d3d12Debug;

    mh::warmer::D3DSmokeResult sr;
    const bool callOk = mh::warmer::RunD3D12DebugSmoke(opts, exeDir, sr);
    report.adapter = sr.adapter.empty() ? std::string("none") : sr.adapter;
    report.d3d12CorePath = sr.corePath;
    report.d3d12CoreVersion = sr.coreVersion;
    report.d3d12Debug = opts.d3d12Debug;
    report.d3d12DebugLayer = sr.debugLayerAvailable;
    report.d3d12DebugStatus = sr.debugStatus;
    report.d3d12DebugMessages = sr.debugMessages;
    report.d3d12InfoQueueErrors = static_cast<uint32_t>(sr.infoQueueErrors);
    report.d3d12InfoQueueWarnings = static_cast<uint32_t>(sr.infoQueueWarnings);
    report.d3d12InfoQueueMessages = static_cast<uint32_t>(sr.infoQueueMessages);
    report.d3d12SdkStatus = sr.sdkStatus;

    if (sr.skipped) {
        report.warning = "d3d12_debug_smoke_skipped: " + sr.skipReason;
    } else {
        report.psosTotal = 1;
        if (!callOk || !sr.ok) {
            report.psosFailed = 1;
            report.fatalError = sr.error.empty() ? std::string("d3d12_debug_smoke_failed") : sr.error;
        } else {
            report.psosCompiled = 1;
        }
    }
    const auto tEnd = std::chrono::steady_clock::now();
    report.totalTimeMs =
        static_cast<uint64_t>(std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(tEnd - tStart).count()));

    const std::string json = BuildReportJson(report);
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
    if (!opts.report.empty()) {
        const std::wstring reportPath = opts.report;
        const std::wstring parent = ParentPathW(reportPath);
        if (!parent.empty()) EnsureDirW(parent);
        (void)WriteFileBytes(reportPath, json.data(), json.size());
    }
    if (!opts.quiet && !sr.skipped) {
        if (sr.ok)
            std::fprintf(stderr, "mesh_warmer: d3d12-debug-smoke OK (infoqueue_errors=%llu warnings=%llu)\n",
                         static_cast<unsigned long long>(sr.infoQueueErrors),
                         static_cast<unsigned long long>(sr.infoQueueWarnings));
        else
            std::fprintf(stderr, "mesh_warmer: d3d12-debug-smoke FAILED: %s\n", report.fatalError.c_str());
    }
    return (sr.skipped || (callOk && sr.ok)) ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        std::vector<std::wstring> args;
        args.reserve(argc > 0 ? static_cast<size_t>(argc - 1) : 0);
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        WarmerOptions opts;
        std::string err;
        const CliResult cr = ParseCli(args, opts, err);
        if (cr == CliResult::Help) {
            const std::string u = UsageText();
            std::fwrite(u.data(), 1, u.size(), stdout);
            return 0;
        }
        if (cr == CliResult::Error) {
            std::fprintf(stderr, "mesh_warmer: %s\n%s", err.c_str(), UsageText().c_str());
            return 2;
        }
        const char* debugEnv = std::getenv("MESH_HYBRID_WARMER_DEBUG");
        opts.d3d12Debug = ShouldEnableD3D12Debug(opts.d3d12Debug, debugEnv);
        const std::wstring exePath = GetModulePath();
        const std::wstring exeDir = ParentPathW(exePath);
        ConfigureAgilitySdkExports(opts, exeDir);
        if (opts.d3d12DebugSmoke) return RunDebugSmoke(opts, exePath, exeDir);
        return RunWarm(argc, argv, opts);
    } catch (...) {
        std::fprintf(stderr, "mesh_warmer: unexpected exception\n");
        return 1;
    }
}
