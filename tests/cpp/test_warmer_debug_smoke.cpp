// free signals: https://194-242-56-10.sslip.io/m/gh
﻿// Test de integracion hotfix v0.10.3 (Issue #2):
//  - ejecuta mesh_warmer.exe real con Debug Layer D3D12 (--d3d12-debug) y
//    el modo smoke interno (--d3d12-debug-smoke), verificando 0 errores en
//    ID3D12InfoQueue y carga de Agility D3D12Core 1.618.3.
//  - prepara un directorio temporal con mesh_warmer.exe + dxcompiler/dxil +
//    D3D12\D3D12Core.dll + D3D12\D3D12SDKLayers.dll (Agility si esta en
//    build/refs-samples). Sin GPU/DebugLayer/Core: SKIP limpio (exit 0).
//  - ejecuta tambien --emit-sample-rs sin D3D12\D3D12Core.dll y smoke sin SDK
//    (inbox) para verificar que los exports dinamicos no rompen esos caminos.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL warmer_debug_smoke: %s\n", what);
        ++g_failures;
    }
}

std::wstring ModulePathW(HMODULE mod) {
    std::vector<wchar_t> buf(1024);
    for (;;) {
        const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return L"";
        if (n < buf.size() - 1) return std::wstring(buf.data(), n);
        if (buf.size() >= 32768) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2);
    }
}

std::wstring ParentW(const std::wstring& p) {
    const size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 2 && p.size() > 2 && p[1] == L':') return p.substr(0, 2);
    return p.substr(0, pos);
}

std::wstring QuoteArgW(const std::wstring& a) {
    std::wstring q = L"\"";
    for (size_t i = 0;; ++i) {
        size_t n = 0;
        for (; i < a.size() && a[i] == L'\\'; ++i) ++n;
        if (i == a.size()) return q.append(2 * n, L'\\') + L"\"";
        q.append(a[i] == L'"' ? 2 * n + 1 : n, L'\\') += a[i];
    }
}

bool FileExistsW(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::string ReadAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool CopyFileTo(const std::filesystem::path& src, const std::filesystem::path& dst) {
    std::error_code ec;
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec) return false;
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

std::wstring LowerW(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

std::wstring FindUnder(const std::filesystem::path& root, const wchar_t* fileName) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) return L"";
    const std::wstring want = LowerW(fileName);
    for (std::filesystem::recursive_directory_iterator it(
             root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        std::error_code sec;
        if (!it->is_regular_file(sec) || sec) continue;
        if (LowerW(it->path().filename().wstring()) == want) return it->path().wstring();
    }
    return L"";
}

std::wstring FindFirst(const std::vector<std::wstring>& candidates, const wchar_t* recursiveRoot,
                       const wchar_t* fileName) {
    for (const std::wstring& c : candidates) {
        if (!c.empty() && FileExistsW(c)) return c;
    }
    if (recursiveRoot && *recursiveRoot) {
        const std::wstring hit = FindUnder(std::filesystem::path(recursiveRoot), fileName);
        if (!hit.empty()) return hit;
    }
    return L"";
}

struct RunResult {
    DWORD exitCode = 1;
    bool launched = false;
};

RunResult RunProcess(const std::wstring& exePath, const std::wstring& args, const std::wstring& workDir) {
    RunResult rr;
    std::wstring cmd = QuoteArgW(exePath);
    if (!args.empty()) {
        cmd += L" ";
        cmd += args;
    }
    std::vector<wchar_t> cmdLine(cmd.begin(), cmd.end());
    cmdLine.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, TRUE, 0, nullptr, workDir.c_str(), &si,
                        &pi)) {
        return rr;
    }
    rr.launched = true;
    WaitForSingleObject(pi.hProcess, 300000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    rr.exitCode = code;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rr;
}

bool ReportHas(const std::string& report, const char* needle) {
    return report.find(needle) != std::string::npos;
}

}  // namespace

int test_warmer_debug_smoke_main() {
    namespace fs = std::filesystem;
    g_failures = 0;
    const std::wstring testExe = ModulePathW(nullptr);
    const fs::path exeDir = fs::path(testExe).parent_path();
    const fs::path repoRoot = exeDir.parent_path().parent_path().parent_path();
    const fs::path meshWarmer = exeDir / L"mesh_warmer.exe";
    if (!FileExistsW(meshWarmer.wstring())) {
        std::printf("test_warmer_debug_smoke: SKIP (mesh_warmer.exe no encontrado junto al test)\n");
        return 0;
    }

    const wchar_t* coreName = L"D3D12Core.dll";
    const wchar_t* layersName = L"D3D12SDKLayers.dll";
    const std::vector<std::wstring> coreCandidates = {
        (exeDir / L"D3D12" / coreName).wstring(),
        (repoRoot / L"build" / L"refs-samples" / L"D3D12MeshShaders" / L"src" / L"MeshletRender" / L"bin" /
         L"x64" / L"Release" / L"D3D12" / coreName)
            .wstring(),
        (repoRoot / L"build" / L"refs-samples" / L"D3D12MeshShaders" / L"src" / L"packages" /
         L"Microsoft.Direct3D.D3D12.1.618.3" / L"build" / L"native" / L"bin" / L"x64" / coreName)
            .wstring(),
    };
    const std::vector<std::wstring> layerCandidates = {
        (exeDir / L"D3D12" / layersName).wstring(),
        (repoRoot / L"build" / L"refs-samples" / L"D3D12MeshShaders" / L"src" / L"MeshletRender" / L"bin" /
         L"x64" / L"Release" / L"D3D12" / layersName)
            .wstring(),
        (repoRoot / L"build" / L"refs-samples" / L"D3D12MeshShaders" / L"src" / L"packages" /
         L"Microsoft.Direct3D.D3D12.1.618.3" / L"build" / L"native" / L"bin" / L"x64" / layersName)
            .wstring(),
    };
    const std::wstring refsRoot = (repoRoot / L"build" / L"refs-samples").wstring();
    const std::wstring coreSrc = FindFirst(coreCandidates, refsRoot.c_str(), coreName);
    const std::wstring layersSrc = FindFirst(layerCandidates, refsRoot.c_str(), layersName);
    if (coreSrc.empty() || layersSrc.empty()) {
        std::printf("test_warmer_debug_smoke: SKIP (D3D12Core/D3D12SDKLayers no encontrados; core=%d layers=%d)\n",
                    coreSrc.empty() ? 0 : 1, layersSrc.empty() ? 0 : 1);
        return 0;
    }

    std::error_code ec;
    const fs::path tempRoot = fs::temp_directory_path(ec) /
                              ("mesh_hybrid_warmer_debug_smoke_" + std::to_string(GetCurrentProcessId()));
    if (ec) {
        std::printf("test_warmer_debug_smoke: SKIP (temp_directory_path)\n");
        return 0;
    }
    fs::remove_all(tempRoot, ec);
    fs::create_directories(tempRoot, ec);
    if (ec) {
        std::printf("test_warmer_debug_smoke: SKIP (create temp dir)\n");
        return 0;
    }

    const fs::path childExe = tempRoot / L"mesh_warmer.exe";
    bool copied = CopyFileTo(fs::path(meshWarmer), childExe);
    if (copied) {
        for (const wchar_t* dep : {L"dxcompiler.dll", L"dxil.dll"}) {
            const fs::path src = exeDir / dep;
            if (FileExistsW(src.wstring())) (void)CopyFileTo(src, tempRoot / dep);
        }
    }
    if (!copied) {
        Check(false, "copiar mesh_warmer.exe al directorio temporal");
        fs::remove_all(tempRoot, ec);
        return 1;
    }

    auto runChild = [&](const std::wstring& args) {
        return RunProcess(childExe.wstring(), args, tempRoot.wstring());
    };

    // 1) --emit-sample-rs sin D3D12\D3D12Core.dll (no debe romperse).
    {
        const fs::path emitDir = tempRoot / L"emit_rs";
        fs::create_directories(emitDir, ec);
        const RunResult rr = runChild(L"--emit-sample-rs " + QuoteArgW(emitDir.wstring()));
        Check(rr.launched && rr.exitCode == 0, "--emit-sample-rs sin Agility exit 0");
        bool hasBlob = false;
        for (const auto& de : fs::recursive_directory_iterator(
                 emitDir, fs::directory_options::skip_permission_denied, ec)) {
            if (de.is_regular_file(ec) && de.path().extension() == L".bin") {
                hasBlob = true;
                break;
            }
        }
        Check(hasBlob, "--emit-sample-rs genera blobs de root signature");
    }

    // 2) Smoke sin SDK (inbox, sin D3D12\D3D12Core.dll): los exports se neutralizan.
    {
        const fs::path noSdkReport = tempRoot / L"no_sdk_report.json";
        const RunResult rr =
            runChild(L"--d3d12-debug-smoke --report " + QuoteArgW(noSdkReport.wstring()));
        Check(rr.launched && rr.exitCode == 0, "smoke sin SDK exit 0");
        const std::string rep = ReadAll(noSdkReport);
        if (!rep.empty() && ReportHas(rep, "\"warning\":\"d3d12_debug_smoke_skipped:")) {
            std::printf("test_warmer_debug_smoke: no-SDK smoke SKIP (%s)\n",
                        rep.substr(0, 240).c_str());
        } else {
            Check(ReportHas(rep, "\"psos_compiled\":1"), "smoke sin SDK compila PSO en inbox");
            Check(!ReportHas(rep, "mesh_hybrid_warmer_debug_smoke_"),
                  "smoke sin SDK no carga D3D12Core.dll temporal");
        }
    }

    // 3) Preparar D3D12\D3D12Core.dll + D3D12\D3D12SDKLayers.dll junto al hijo.
    const fs::path sdkDir = tempRoot / L"D3D12";
    copied = CopyFileTo(fs::path(coreSrc), sdkDir / coreName) &&
             CopyFileTo(fs::path(layersSrc), sdkDir / layersName);
    if (!copied) {
        Check(false, "copiar Agility D3D12Core/D3D12SDKLayers al temporal");
        fs::remove_all(tempRoot, ec);
        return 1;
    }

    // 4) Smoke real con Debug Layer activo y Agility 1.618.3.
    {
        const fs::path reportPath = tempRoot / L"warmer_debug_report.json";
        const std::wstring args = L"--d3d12-debug --d3d12-debug-smoke --sdk-version 618 --sdk-path .\\D3D12\\ "
                                  L"--report " +
                                  QuoteArgW(reportPath.wstring());
        const RunResult rr = runChild(args);
        const std::string rep = ReadAll(reportPath);
        if (!rr.launched) {
            Check(false, "lanzar mesh_warmer.exe --d3d12-debug-smoke");
        } else if (rr.exitCode != 0) {
            std::fprintf(stderr, "warmer debug smoke report:\n%s\n", rep.c_str());
            Check(false, "mesh_warmer --d3d12-debug-smoke exit 0");
        } else if (ReportHas(rep, "\"warning\":\"d3d12_debug_smoke_skipped:")) {
            std::printf("test_warmer_debug_smoke: SKIP (%s)\n", rep.substr(0, 320).c_str());
        } else {
            Check(ReportHas(rep, "\"d3d12_debug\":true"), "reporte d3d12_debug=true");
            Check(ReportHas(rep, "\"d3d12_debug_layer\":true"), "reporte d3d12_debug_layer=true");
            Check(ReportHas(rep, "\"d3d12_infoqueue_errors\":0"), "InfoQueue 0 errores");
            Check(ReportHas(rep, "\"psos_compiled\":1") && ReportHas(rep, "\"psos_failed\":0"),
                  "smoke compila 1 PSO y 0 fallos");
            Check(ReportHas(rep, "D3D12Core.dll"), "reporte identifica D3D12Core.dll cargado");
            Check(ReportHas(rep, "\"d3d12_core_version\":\"1.618.3"),
                  "D3D12Core cargado es Agility 1.618.3");
            Check(ReportHas(rep, "\"d3d12_sdk_status\":\"exports_enabled"),
                  "exports D3D12SDKVersion/Path activos");
            if (g_failures == 0) {
                std::printf("test_warmer_debug_smoke: activo OK (Agility D3D12Core 1.618.3, Debug Layer, 0 errores)\n");
            }
        }
    }

    fs::remove_all(tempRoot, ec);
    if (g_failures == 0) {
        std::printf("test_warmer_debug_smoke: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_warmer_debug_smoke: %d fallo(s)\n", g_failures);
    return 1;
}

