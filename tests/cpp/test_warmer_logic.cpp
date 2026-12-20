// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Pruebas Hito 4 (logica pura de mesh_warmer, sin GPU/D3D12):
//  - parseo CLI y valores por defecto / errores de uso
//  - descubrimiento de bundles y planificacion de jobs con/sin variantes
//  - scheduler paralelo determinista (1 y 4 hilos), fallo parcial y tiempos
//  - nombre de fichero de fallo <mgid|unknown>_<ms_hash16>.json
//  - JSON de fallo y reporte final escapado/determinista
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "pipeline_lib_cache.h"
#include "pso_cache.h"
#include "../../src/warmer/warmer_logic.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL warmer_logic: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::warmer;

std::vector<std::wstring> W(std::initializer_list<const wchar_t*> xs) {
    std::vector<std::wstring> v;
    for (const wchar_t* s : xs) v.emplace_back(s);
    return v;
}

void TestCli() {
    {
        WarmerOptions o;
        std::string err;
        Check(ParseCli({}, o, err) == CliResult::Ok, "CLI vacio OK");
        Check(o.threads == 0 && o.priority == Priority::Below && o.commitTimeoutMs == 30000, "CLI defaults");
        Check(!o.dryRun && !o.quiet && !o.prepare && !o.staged && !o.emitSampleRs, "CLI flags defaults off");
    }
    {
        WarmerOptions o;
        std::string err;
        const auto args = W({L"--registry", L"reg.bin", L"--cache-root", L"cache/translated", L"--log-dir", L"logs",
                             L"--failed-dir", L"logs/failed", L"--report", L"r.json", L"--threads", L"7",
                             L"--priority", L"idle", L"--exe-name", L"Game.exe", L"--shaders-dir", L"sh",
                             L"--rs-dir", L"rs", L"--ps-dir", L"ps", L"--commit-timeout-ms", L"1234",
                             L"--dry-run", L"--quiet", L"--staged", L"--keep-stage", L"--prepare"});
        Check(ParseCli(args, o, err) == CliResult::Ok, "CLI completo OK");
        Check(o.registry == L"reg.bin" && o.cacheRoot == L"cache/translated" && o.logDir == L"logs", "CLI paths");
        Check(o.failedDir == L"logs/failed" && o.report == L"r.json", "CLI failed/report");
        Check(o.threads == 7 && o.priority == Priority::Idle, "CLI threads/priority");
        Check(o.exeName == L"Game.exe" && o.shadersDir == L"sh" && o.rsDir == L"rs" && o.psDir == L"ps",
              "CLI sidecar dirs");
        Check(o.commitTimeoutMs == 1234 && o.dryRun && o.quiet && o.staged && o.keepStage && o.prepare,
              "CLI flags");
    }
    {
        WarmerOptions o;
        std::string err;
        Check(ParseCli(W({L"--emit-sample-rs", L"out"}), o, err) == CliResult::Ok && o.emitSampleRs &&
                  o.emitSampleRsDir == L"out",
              "CLI emit-sample-rs");
        Check(!o.d3d12Debug && !o.d3d12DebugSmoke, "CLI d3d12 debug flags defaults off");
        Check(ParseCli(W({L"--d3d12-debug", L"--d3d12-debug-smoke"}), o, err) == CliResult::Ok &&
                  o.d3d12Debug && o.d3d12DebugSmoke,
              "CLI d3d12-debug y d3d12-debug-smoke");
        Check(UsageText().find("--d3d12-debug") != std::string::npos &&
                  UsageText().find("--d3d12-debug-smoke") != std::string::npos,
              "UsageText d3d12 debug flags");
        Check(ParseDebugEnvValue("1") && !ParseDebugEnvValue("0") && !ParseDebugEnvValue("") &&
                  !ParseDebugEnvValue(nullptr) && !ParseDebugEnvValue("11"),
              "MESH_HYBRID_WARMER_DEBUG solo 1 activa");
        Check(ShouldEnableD3D12Debug(true, "0") && ShouldEnableD3D12Debug(false, "1") &&
                  !ShouldEnableD3D12Debug(false, "0") && !ShouldEnableD3D12Debug(false, nullptr),
              "ShouldEnableD3D12Debug flag/env");
        Check(ParseCli(W({L"--pso-cache", L"cache\\pso_cache.bin"}), o, err) == CliResult::Ok &&
                  o.psoCache == L"cache\\pso_cache.bin",
              "CLI pso-cache");
        Check(ParseCli(W({L"--pso-cache"}), o, err) == CliResult::Error, "CLI pso-cache sin valor error");
        Check(UsageText().find("--pso-cache") != std::string::npos, "UsageText pso-cache");
        Check(ParseCli(W({L"--priority", L"normal"}), o, err) == CliResult::Ok && o.priority == Priority::Normal,
              "CLI priority normal");
        Check(ParseCli(W({L"--help"}), o, err) == CliResult::Help || o.help, "CLI help");
    }
    {
        WarmerOptions o;
        std::string err;
        Check(ParseCli(W({L"--nope"}), o, err) == CliResult::Error && !err.empty(), "CLI opcion desconocida error");
        Check(ParseCli(W({L"--threads"}), o, err) == CliResult::Error, "CLI valor ausente error");
        Check(ParseCli(W({L"--threads", L"abc"}), o, err) == CliResult::Error, "CLI threads no numerico error");
        Check(ParseCli(W({L"--threads", L"0"}), o, err) == CliResult::Error, "CLI threads 0 error");
        Check(ParseCli(W({L"--priority", L"high"}), o, err) == CliResult::Error, "CLI priority invalida error");
        Check(ParseCli(W({L"--commit-timeout-ms", L"-5"}), o, err) == CliResult::Error, "CLI timeout negativo error");
        Check(ParseCli(W({L"--registry"}), o, err) == CliResult::Error, "CLI registry sin valor error");
        Check(ParseCli(W({L"--registry", L""}), o, err) == CliResult::Error, "CLI registry vacio error");
        Check(ParseCli(W({L"--sdk-version", L"xyz"}), o, err) == CliResult::Error, "CLI sdk-version invalido error");
    }
    Check(ClampThreadCount(0, 0) == 1, "threads auto hw=0 -> 1");
    Check(ClampThreadCount(0, 16) == 16, "threads auto hw=16");
    Check(ClampThreadCount(0, 128) == 32, "threads auto acotado a 32");
    Check(ClampThreadCount(5, 16) == 5, "threads explicit 5");
    Check(ClampThreadCount(100, 16) == 32, "threads explicit acotado a 32");
    Check(ClampThreadCount(-3, 8) == 8, "threads negativo usa hw");
    Check(PriorityClassValue(Priority::Idle) == 0x40u, "priority idle -> IDLE_PRIORITY_CLASS");
    Check(PriorityClassValue(Priority::Below) == 0x4000u, "priority below -> BELOW_NORMAL_PRIORITY_CLASS");
    Check(PriorityClassValue(Priority::Normal) == 0x20u, "priority normal -> NORMAL_PRIORITY_CLASS");
    Check(std::string(PriorityName(Priority::Idle)) == "idle" && std::string(PriorityName(Priority::Below)) == "below" &&
              std::string(PriorityName(Priority::Normal)) == "normal",
          "PriorityName mapea enum");
}

void TestFormatAndFailure() {
    Check(FormatHex16(0x0123456789abcdefull) == "0123456789abcdef", "FormatHex16");
    Check(FormatHex16(0) == "0000000000000000", "FormatHex16 0");
    Check(FormatHex32(0xdeadbeefu) == "deadbeef", "FormatHex32");
    Check(HashHex64(0xabcull) == "0x0000000000000abc", "HashHex64 prefijo 0x");
    Check(FailureFileName(42, 0x1122334455667788ull) == "42_1122334455667788.json", "FailureFileName con mgid");
    Check(FailureFileName(0, 0) == "unknown_0000000000000000.json", "FailureFileName unknown");
    uint64_t h = 0;
    Check(ParseLayoutHashDirName("0123456789ABCDEF", h) && h == 0x0123456789abcdefull, "ParseLayoutHashDirName");
    Check(!ParseLayoutHashDirName("0123456789abcde", h), "ParseLayoutHashDirName corto");
    Check(!ParseLayoutHashDirName("0123456789abcdeg", h), "ParseLayoutHashDirName no hex");
    Check(ParseLayoutHashDirName("0000000000000000", h) && h == 0, "ParseLayoutHashDirName ceros");
}

void TestDiscoveryAndPlanning() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = fs::temp_directory_path(ec) /
                         ("mesh_hybrid_warmer_test_" + std::to_string(stamp));
    if (ec) return;
    const fs::path v10 = tmp / "v10";
    fs::create_directories(v10 / "0000000000000002", ec);
    fs::create_directories(v10 / "0000000000000001", ec);
    fs::create_directories(v10 / "not_a_hash", ec);
    fs::create_directories(v10 / "0000000000000003", ec);
    {
        // Un fichero suelto en v10 debe ignorarse.
        std::FILE* f = std::fopen((v10 / "archivo.txt").string().c_str(), "wb");
        if (f) std::fclose(f);
    }
    const auto found = DiscoverBundles(tmp.wstring(), 10);
    Check(found.size() == 4, "DiscoverBundles encuentra 4 directorios (ignora ficheros)");
    Check(found.size() >= 4 && found[0].dirName == "0000000000000001" && found[1].dirName == "0000000000000002",
          "DiscoverBundles orden deterministico");
    bool sawInvalid = false;
    for (const auto& d : found) {
        if (d.dirName == "not_a_hash") sawInvalid = !d.nameValid;
        if (d.nameValid) Check(d.layoutHash != 0 || d.dirName == "0000000000000000", "DiscoverBundles hash");
    }
    Check(sawInvalid, "DiscoverBundles marca nombre invalido");
    Check(DiscoverBundles((tmp / "missing").wstring(), 10).empty(), "DiscoverBundles sin raiz vacio");
    fs::remove_all(tmp, ec);

    // Planificacion con/sin variantes.
    {
        BundleSummary b;
        b.valid = false;
        b.fastAvailable = true;
        b.fastCsSize = 10;
        Check(PlanBundleJobs(b, 0).empty(), "bundle invalido no genera jobs");
    }
    {
        BundleSummary b;
        b.valid = true;
        b.layoutHash = 0xabc;
        b.meshGroupId = 77;
        b.msHash = 1;
        b.psHash = 2;
        b.rootSigHash = 3;
        b.fastAvailable = true;
        b.fastCsSize = 100;
        b.fastVsSize = 200;
        b.fallbackAvailable = true;
        b.fallbackCsSize = 300;
        b.fallbackVsSize = 400;
        const auto jobs = PlanBundleJobs(b, 5);
        Check(jobs.size() == 4, "bundle completo genera 4 jobs");
        if (jobs.size() == 4) {
            Check(jobs[0].stage == JobStage::CsFast && std::string(jobs[0].stageName()) == "cs_fast" &&
                      std::string(jobs[0].variantName()) == "fast",
                  "job 0 cs_fast/fast");
            Check(jobs[1].stage == JobStage::CsFallback && std::string(jobs[1].stageName()) == "cs_fallback" &&
                      std::string(jobs[1].variantName()) == "fallback",
                  "job 1 cs_fallback/fallback");
            Check(jobs[2].stage == JobStage::VsFast && IsGraphicsStage(jobs[2].stage), "job 2 vs_fast");
            Check(jobs[3].stage == JobStage::VsFallback && IsGraphicsStage(jobs[3].stage), "job 3 vs_fallback");
            Check(jobs[0].bundleIndex == 5 && jobs[0].layoutHash == 0xabc && jobs[0].meshGroupId == 77 &&
                      jobs[0].msHash == 1 && jobs[0].psHash == 2 && jobs[0].rootSigHash == 3,
                  "job hereda datos del bundle");
        }
    }
    {
        BundleSummary b;
        b.valid = true;
        b.layoutHash = 9;
        b.fallbackAvailable = true;
        b.fallbackCsSize = 1;
        b.fallbackVsSize = 0;
        const auto jobs = PlanBundleJobs(b, 0);
        Check(jobs.size() == 1 && jobs[0].stage == JobStage::CsFallback, "solo fallback cs si vs vacio");
    }
    {
        BundleSummary b;
        b.valid = true;
        b.layoutHash = 9;
        b.fastAvailable = false;
        b.fastCsSize = 100;  // sin AVAILABLE no se planifica
        b.fastVsSize = 100;
        Check(PlanBundleJobs(b, 0).empty(), "fast sin AVAILABLE no genera jobs");
    }
    {
        BundleSummary b;
        b.valid = true;
        b.layoutHash = 9;
        b.fastAvailable = true;
        b.fastCsSize = 0;  // fast_cs vacio
        b.fastVsSize = 100;
        const auto jobs = PlanBundleJobs(b, 0);
        Check(jobs.size() == 1 && jobs[0].stage == JobStage::VsFast, "fast cs vacio no genera cs_fast");
    }
    {
        std::vector<BundleSummary> bs(3);
        bs[0].valid = false;
        bs[1].valid = true;
        bs[1].fastAvailable = true;
        bs[1].fastCsSize = 1;
        bs[1].fastVsSize = 1;
        bs[2].valid = true;
        bs[2].fallbackAvailable = true;
        bs[2].fallbackCsSize = 1;
        bs[2].fallbackVsSize = 1;
        const auto all = PlanAllJobs(bs);
        Check(all.size() == 4, "PlanAllJobs suma jobs de bundles validos");
        Check(all.size() == 4 && all[0].bundleIndex == 1 && all[2].bundleIndex == 2, "PlanAllJobs indices");
    }
}

void TestScheduler() {
    std::vector<PlannedJob> jobs;
    for (uint64_t i = 0; i < 8; ++i) {
        PlannedJob j;
        j.layoutHash = 100 + i;
        j.bundleIndex = static_cast<size_t>(i);
        j.stage = static_cast<JobStage>(static_cast<uint32_t>(i % 4));
        jobs.push_back(j);
    }
    auto mock = [](const PlannedJob& j) {
        JobOutcome o;
        const uint64_t idx = j.layoutHash - 100;
        if (idx == 3) {
            o.ok = false;
            o.hresult = static_cast<int32_t>(0x80070057u);
            o.reason = "mock_failed";
        } else {
            o.ok = true;
            o.hresult = 0;
            o.reason = "ok";
            o.psSource = (idx & 1) ? "sidecar" : "none";
            o.rootSigSource = "sidecar";
        }
        return o;
    };

    uint64_t total1 = 0, total4 = 0;
    const auto r1 = RunJobsParallel(jobs, 1, mock, &total1);
    const auto r4 = RunJobsParallel(jobs, 4, mock, &total4);
    Check(r1.size() == jobs.size() && r4.size() == jobs.size(), "scheduler devuelve todos los jobs");
    Check(r1.size() == 8 && r4.size() == 8, "scheduler 8 resultados");
    uint32_t ok = 0, failed = 0;
    for (size_t i = 0; i < r1.size(); ++i) {
        Check(r1[i].ok == (i != 3) && r4[i].ok == (i != 3), "scheduler fallo parcial consistente");
        Check(r1[i].hresult == r4[i].hresult && r1[i].reason == r4[i].reason, "scheduler resultado determinista");
        Check(r1[i].psSource == r4[i].psSource && r1[i].rootSigSource == r4[i].rootSigSource,
              "scheduler metadatos deterministas");
        if (r4[i].ok) ++ok; else ++failed;
    }
    Check(ok == 7 && failed == 1, "scheduler contadores ok/failed");
    Check(total1 <= 60000 && total4 <= 60000, "scheduler total_time_ms razonable");
    for (const auto& o : r4) Check(o.timeMs <= 60000, "scheduler time_ms por job presente");

    // Excepcion del compilador -> fallo E_FAIL capturado, nunca propaga.
    auto throwing = [](const PlannedJob&) -> JobOutcome { throw std::runtime_error("boom"); };
    const auto rt = RunJobsParallel(jobs, 3, throwing, nullptr);
    bool allFail = rt.size() == jobs.size();
    for (const auto& o : rt)
        allFail = allFail && !o.ok && static_cast<uint32_t>(o.hresult) == 0x80004005u && o.reason == "exception";
    Check(allFail, "scheduler captura excepcion como E_FAIL/exception");
    const auto empty = RunJobsParallel({}, 4, mock, nullptr);
    Check(empty.empty(), "scheduler sin jobs");
}

void TestRegistryDiscoveryAndFailure() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path(ec) /
                          ("mesh_hybrid_discovery_test_" + std::to_string(stamp));
    if (ec) return;
    fs::remove_all(root, ec);

    // Estructura tipo repo: build/bin/Release + build/warm_sample/reg + cache/translated
    const fs::path exeDir = root / "build" / "bin" / "Release";
    const fs::path cwd = root;
    const fs::path logDir = root / "some_logs";
    fs::create_directories(exeDir, ec);
    const fs::path regPath = root / "build" / "warm_sample" / "reg" / "mesh_registry.bin";
    fs::create_directories(regPath.parent_path(), ec);
    {
        std::FILE* f = std::fopen(regPath.string().c_str(), "wb");
        if (f) {
            const char b[4] = {'M', 'R', 'E', 'G'};
            std::fwrite(b, 1, 4, f);
            std::fclose(f);
        }
    }
    const auto regCands = BuildRegistryCandidates(logDir.wstring(), exeDir.wstring(), cwd.wstring());
    Check(regCands.size() >= 7, "BuildRegistryCandidates incluye orden base + ancestros");
    if (!regCands.empty()) {
        Check(regCands[0].find(L"mesh_registry.bin") != std::wstring::npos, "primer candidato registro");
        Check(regCands[0].find(L"some_logs") != std::wstring::npos, "logDir primero");
    }
    bool exists = false;
    const std::wstring found = DiscoverRegistryPath(regCands, &exists);
    Check(exists, "DiscoverRegistryPath encuentra registro en build/warm_sample/reg");
    Check(_wcsicmp(found.c_str(), regPath.wstring().c_str()) == 0, "DiscoverRegistryPath ruta exacta");
    {
        // Primer fichero existente gana: crear candidato anterior.
        const fs::path earlier = logDir / "mesh_registry.bin";
        fs::create_directories(logDir, ec);
        std::FILE* f = std::fopen(earlier.string().c_str(), "wb");
        if (f) std::fclose(f);
        bool ex2 = false;
        const std::wstring f2 = DiscoverRegistryPath(regCands, &ex2);
        Check(ex2 && _wcsicmp(f2.c_str(), earlier.wstring().c_str()) == 0, "primer existente gana");
        fs::remove(earlier, ec);
    }
    {
        const fs::path emptyRoot = fs::temp_directory_path(ec) /
                                   ("mesh_hybrid_empty_repo_" + std::to_string(stamp + 1));
        const auto missingCands = BuildRegistryCandidates((emptyRoot / "nologs").wstring(),
                                                          (emptyRoot / "noexe").wstring(),
                                                          (emptyRoot / "nocwd").wstring());
        bool ex3 = true;
        const std::wstring m = DiscoverRegistryPath(missingCands, &ex3);
        Check(!ex3, "DiscoverRegistryPath sin ficheros -> exists=false");
        Check(!m.empty(), "DiscoverRegistryPath devuelve primer candidato por defecto");
        Check(!missingCands.empty() && m == missingCands.front(), "default = primer candidato");
    }

    // Cache root: primer candidato con bundles (v10/<hash>) gana.
    const fs::path cacheExe = exeDir / "cache" / "translated";
    const fs::path cacheBuild = cwd / "cache" / "translated";
    const fs::path cacheWarm = cwd / "build" / "warm_sample" / "cache" / "translated";
    fs::create_directories(cacheExe / "v10" / "0000000000000001", ec);
    fs::create_directories(cacheBuild / "v10" / "0000000000000002", ec);
    fs::create_directories(cacheWarm / "v10" / "0000000000000003", ec);
    const auto cacheCands = BuildCacheRootCandidates(exeDir.wstring(), cwd.wstring());
    Check(cacheCands.size() >= 3, "BuildCacheRootCandidates incluye exeDir/cwd/build/cache");
    bool hasBundles = false;
    const std::wstring chosen = DiscoverCacheRoot(cacheCands, 10, &hasBundles);
    Check(hasBundles, "DiscoverCacheRoot hasBundles=true");
    Check(_wcsicmp(chosen.c_str(), cacheExe.wstring().c_str()) == 0, "cache root con bundles exeDir primero");
    fs::remove_all(cacheExe, ec);
    const std::wstring chosen2 = DiscoverCacheRoot(cacheCands, 10, &hasBundles);
    Check(hasBundles && _wcsicmp(chosen2.c_str(), cacheBuild.wstring().c_str()) == 0,
          "cache root salta candidato sin bundles y elige cwd\\cache\\translated");
    fs::remove_all(cacheBuild, ec);
    const std::wstring chosen3 = DiscoverCacheRoot(cacheCands, 10, &hasBundles);
    Check(hasBundles && _wcsicmp(chosen3.c_str(), cacheWarm.wstring().c_str()) == 0,
          "cache root elige build\\warm_sample\\cache\\translated");
    fs::remove_all(cacheWarm, ec);
    const std::wstring chosen4 = DiscoverCacheRoot(cacheCands, 10, &hasBundles);
    Check(!hasBundles && !chosen4.empty() && chosen4 == cacheCands.front(),
          "cache root sin bundles usa el primero por defecto");

    // Artefacto unknown_registry_<fnv16>.json y JSON de fallo.
    const std::string fname = RegistryFailureFileName(L"C:\\repo\\logs\\mesh_registry.bin", "registry_missing");
    Check(fname.rfind("unknown_registry_", 0) == 0 && fname.size() == 17 + 16 + 5,
          "nombre unknown_registry_<fnv16>.json");
    Check(fname.substr(fname.size() - 5) == ".json", "extension json");
    const std::string fname2 = RegistryFailureFileName(L"C:\\repo\\logs\\mesh_registry.bin", "registry_missing");
    Check(fname == fname2, "fnv determinista");
    const std::string fname3 = RegistryFailureFileName(L"C:\\other\\mesh_registry.bin", "registry_missing");
    Check(fname != fname3, "fnv distingue rutas");
    std::vector<std::wstring> searched;
    searched.push_back(L"C:\\repo\\logs\\mesh_registry.bin");
    searched.push_back(L"C:\\repo\\build\\warm_sample\\reg\\mesh_registry.bin");
    const std::string fj = BuildRegistryFailureJson(static_cast<int32_t>(0x80070002u), "registry_missing", searched,
                                                    L"C:\\repo\\logs\\mesh_registry.bin");
    Check(fj.find("\"hresult\":\"0x80070002\"") != std::string::npos, "registry fail hresult");
    Check(fj.find("\"hr\":\"0x80070002\"") != std::string::npos, "registry fail hr");
    Check(fj.find("\"source\":\"mesh_warmer\"") != std::string::npos, "registry fail source");
    Check(fj.find("\"stage\":\"registry\"") != std::string::npos, "registry fail stage");
    Check(fj.find("\"variant\":\"\"") != std::string::npos, "registry fail variant vacio");
    Check(fj.find("\"layout_hash\":null") != std::string::npos, "registry fail layout_hash null");
    Check(fj.find("\"root_sig_hash\":null") != std::string::npos, "registry fail root_sig_hash null");
    Check(fj.find("\"flags\":null") != std::string::npos, "registry fail flags null");
    Check(fj.find("\"mesh_group_id\":null") != std::string::npos, "registry fail mesh_group_id null");
    Check(fj.find("\"reason\":\"registry_missing\"") != std::string::npos, "registry fail reason");
    Check(fj.find("\"searched\":[") != std::string::npos, "registry fail searched array");
    Check(fj.find("build\\\\warm_sample\\\\reg\\\\mesh_registry.bin") != std::string::npos,
          "registry fail searched escapado");

    // Reporte: fatal_hresult + registry_candidates[].
    WarmerReport r;
    r.timestampUtc = "2026-12-17T00:00:00Z";
    r.exeName = "mesh_warmer.exe";
    r.registry = "C:\\repo\\logs\\mesh_registry.bin";
    r.registryCandidates.push_back("C:\\repo\\logs\\mesh_registry.bin");
    r.registryCandidates.push_back("C:\\repo\\build\\warm_sample\\reg\\mesh_registry.bin");
    r.fatalError = "registry_missing";
    r.fatalHresult = "0x80070002";
    const std::string rj = BuildReportJson(r);
    Check(rj.find("\"fatal_error\":\"registry_missing\"") != std::string::npos, "report fatal_error");
    Check(rj.find("\"fatal_hresult\":\"0x80070002\"") != std::string::npos, "report fatal_hresult");
    Check(rj.find("\"registry_candidates\":[") != std::string::npos, "report registry_candidates");
    Check(rj.find("\"fatal_error\"") < rj.find("\"fatal_hresult\"") &&
              rj.find("\"fatal_hresult\"") < rj.find("\"jobs\""),
          "report claves fatal ordenadas");
    Check(rj.find("\"registry\":") < rj.find("\"registry_candidates\"") &&
              rj.find("\"registry_candidates\"") < rj.find("\"registry_loaded\""),
          "report claves registry ordenadas");
    {
        WarmerReport pr;
        pr.psoCachePath = "C:\\repo\\cache\\pso_cache.bin";
        pr.psoCacheWritten = true;
        pr.psoCacheEntries = 3;
        pr.psoCacheError = "";
        const std::string pj = BuildReportJson(pr);
        Check(pj.find("\"pso_cache_path\":\"C:\\\\repo\\\\cache\\\\pso_cache.bin\"") != std::string::npos,
              "report pso_cache_path");
        Check(pj.find("\"pso_cache_written\":true") != std::string::npos, "report pso_cache_written");
        Check(pj.find("\"pso_cache_entries\":3") != std::string::npos, "report pso_cache_entries");
        Check(pj.find("\"pso_cache_error\":\"\"") != std::string::npos, "report pso_cache_error vacio");
        Check(pj.find("\"ps_dirs\"") == std::string::npos || pj.find("\"pso_cache_entries\"") < pj.find("\"psos_compiled\""),
              "report pso_cache antes de psos_compiled");
        Check(pj.find("\"pso_cache_entries\"") < pj.find("\"pso_cache_error\"") &&
                  pj.find("\"pso_cache_error\"") < pj.find("\"pso_cache_path\"") &&
                  pj.find("\"pso_cache_path\"") < pj.find("\"pso_cache_written\""),
              "report claves pso_cache ordenadas");
    }

    fs::remove_all(root, ec);
}

void TestSidecarDirCandidates() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path(ec) /
                          ("mesh_hybrid_sidecar_test_" + std::to_string(stamp));
    if (ec) return;
    fs::remove_all(root, ec);

    const fs::path exeDir = root / "build" / "bin" / "Release";
    const fs::path cwd = root;
    const fs::path logDir = root / "some_logs";
    const fs::path regPath = root / "build" / "warm_sample" / "reg" / "mesh_registry.bin";
    const fs::path cacheRoot = root / "cache" / "translated";
    const fs::path rsExpected = root / "build" / "warm_sample" / "rs";
    const fs::path shadersExpected = root / "build" / "warm_sample" / "shaders";
    fs::create_directories(regPath.parent_path(), ec);
    fs::create_directories(exeDir, ec);
    fs::create_directories(cacheRoot, ec);
    fs::create_directories(rsExpected, ec);
    fs::create_directories(shadersExpected, ec);

    auto normKey = [](const std::wstring& p) {
        std::wstring s = p;
        for (wchar_t& c : s) {
            if (c == L'/') c = L'\\';
        }
        try {
            s = fs::path(s).lexically_normal().wstring();
        } catch (...) {
        }
        return s;
    };
    auto countI = [&](const std::vector<std::wstring>& v, const std::wstring& p) {
        const std::wstring k = normKey(p);
        int n = 0;
        for (const std::wstring& e : v) {
            if (_wcsicmp(normKey(e).c_str(), k.c_str()) == 0) ++n;
        }
        return n;
    };
    auto containsI = [&](const std::vector<std::wstring>& v, const std::wstring& p) {
        return countI(v, p) > 0;
    };

    // RS: registro en ...\reg\mesh_registry.bin => ...\rs (padre de reg) y
    // ...\reg\rs (dir del registro), ademas de logDir\rs y cacheRoot.
    {
        const auto rsCands = BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {}, regPath.wstring(),
                                                       cacheRoot.wstring(), logDir.wstring(), exeDir.wstring(),
                                                       cwd.wstring());
        Check(!rsCands.empty(), "RS candidates no vacio");
        if (!rsCands.empty()) {
            Check(_wcsicmp(rsCands.front().c_str(), JoinPathW(logDir.wstring(), L"rs").c_str()) == 0,
                  "RS sin explicitos: logDir\\rs primero");
        }
        Check(containsI(rsCands, rsExpected.wstring()), "RS descubre <padre de reg>\\rs");
        Check(containsI(rsCands, JoinPathW(regPath.parent_path().wstring(), L"rs")),
              "RS incluye <dir(registry)>\\rs");
        Check(containsI(rsCands, (root / "cache" / "rs").wstring()), "RS incluye <parent(cacheRoot)>\\rs");
        Check(containsI(rsCands, (root / "rs").wstring()), "RS incluye abuelo de cacheRoot");
        // rsExpected se genera por registro y por cwd\\build\\warm_sample\\rs: dedupe.
        Check(countI(rsCands, rsExpected.wstring()) == 1, "RS dedupe por ruta normalizada");
        const auto regIdx = std::find_if(rsCands.begin(), rsCands.end(), [&](const std::wstring& p) {
            return _wcsicmp(normKey(p).c_str(), normKey(JoinPathW(regPath.parent_path().wstring(), L"rs")).c_str()) == 0;
        });
        const auto parentIdx = std::find_if(rsCands.begin(), rsCands.end(), [&](const std::wstring& p) {
            return _wcsicmp(normKey(p).c_str(), normKey(rsExpected.wstring()).c_str()) == 0;
        });
        Check(regIdx != rsCands.end() && parentIdx != rsCands.end() && regIdx < parentIdx,
              "RS <dir(registry)>\\rs antes que <padre de reg>\\rs");
    }

    // Shaders: misma cobertura con <padre de reg>\\shaders.
    {
        const auto shCands = BuildSidecarDirCandidates(SidecarDirKind::Shaders, {}, regPath.wstring(),
                                                       cacheRoot.wstring(), logDir.wstring(), exeDir.wstring(),
                                                       cwd.wstring());
        Check(!shCands.empty(), "Shaders candidates no vacio");
        if (!shCands.empty()) {
            Check(_wcsicmp(shCands.front().c_str(), JoinPathW(logDir.wstring(), L"shaders").c_str()) == 0,
                  "Shaders sin explicitos: logDir\\shaders primero");
        }
        Check(containsI(shCands, shadersExpected.wstring()), "Shaders descubre <padre de reg>\\shaders");
        Check(containsI(shCands, JoinPathW(regPath.parent_path().wstring(), L"shaders")),
              "Shaders incluye <dir(registry)>\\shaders");
        Check(countI(shCands, shadersExpected.wstring()) == 1, "Shaders dedupe");
        Check(!containsI(shCands, rsExpected.wstring()), "Shaders no mezcla directorios rs");
    }

    // Explicitos: maxima prioridad y en orden; dedupe case-insensitive/slashes.
    {
        const std::wstring explicitRs = L"C:\\custom\\rs";
        const auto rsExp = BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {explicitRs},
                                                     regPath.wstring(), cacheRoot.wstring(), logDir.wstring(),
                                                     exeDir.wstring(), cwd.wstring());
        Check(!rsExp.empty() && rsExp.front() == explicitRs, "RS explicito primera prioridad");

        std::wstring dup = rsExpected.wstring();
        for (wchar_t& c : dup) {
            if (c == L'\\') c = L'/';
            else if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        }
        const auto rsDup = BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {dup}, regPath.wstring(),
                                                     cacheRoot.wstring(), logDir.wstring(), exeDir.wstring(),
                                                     cwd.wstring());
        Check(!rsDup.empty() && rsDup.front() == dup, "RS explicito conserva prioridad aun duplicado");
        Check(countI(rsDup, rsExpected.wstring()) == 1, "RS explicito deduplica con generado (case/slash)");

        const std::vector<std::wstring> expPs = {L"D:\\ps", L"D:\\sh"};
        const auto psCands = BuildSidecarDirCandidates(SidecarDirKind::Shaders, expPs, regPath.wstring(),
                                                       cacheRoot.wstring(), logDir.wstring(), exeDir.wstring(),
                                                       cwd.wstring());
        Check(psCands.size() >= 2 && psCands[0] == L"D:\\ps" && psCands[1] == L"D:\\sh",
              "PS/shaders explicitos en orden");
    }

    // Ancestros de cwd/exeDir hasta 4 niveles (cwd = exeDir = build\\bin\\Release).
    {
        const auto rsAnc = BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {}, L"", L"", L"",
                                                     exeDir.wstring(), exeDir.wstring());
        Check(containsI(rsAnc, (root / "rs").wstring()), "RS ancestro root\\rs");
        Check(containsI(rsAnc, (root / "warm_sample" / "rs").wstring()), "RS ancestro root\\warm_sample\\rs");
        Check(containsI(rsAnc, rsExpected.wstring()), "RS ancestro root\\build\\warm_sample\\rs");
        Check(containsI(rsAnc, JoinPathW(exeDir.wstring(), L"rs")), "RS base exeDir\\rs");
        const auto shAnc = BuildSidecarDirCandidates(SidecarDirKind::Shaders, {}, L"", L"", L"",
                                                     exeDir.wstring(), exeDir.wstring());
        Check(containsI(shAnc, (root / "shaders").wstring()), "Shaders ancestro root\\shaders");
        Check(containsI(shAnc, (root / "warm_sample" / "shaders").wstring()),
              "Shaders ancestro root\\warm_sample\\shaders");
        Check(containsI(shAnc, shadersExpected.wstring()), "Shaders ancestro root\\build\\warm_sample\\shaders");
    }

    // Sin bases no hay candidatos; con directorios inexistentes no rompe (el
    // fallback a root signature minima/sin PS se decide al cargar sidecars).
    Check(BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {}, L"", L"", L"", L"", L"").empty(),
          "RS sin bases devuelve vacio");
    Check(BuildSidecarDirCandidates(SidecarDirKind::Shaders, {}, L"", L"", L"", L"", L"").empty(),
          "Shaders sin bases devuelve vacio");
    {
        const fs::path missing = root / "does_not_exist";
        const auto miss = BuildSidecarDirCandidates(SidecarDirKind::RootSignature, {}, L"", L"", L"",
                                                    missing.wstring(), missing.wstring());
        Check(!miss.empty(), "candidatos generados aunque no existan directorios");
        bool anyExisting = false;
        for (const std::wstring& p : miss) {
            std::error_code fec;
            if (fs::is_directory(fs::path(p), fec) && !fec) anyExisting = true;
        }
        (void)anyExisting;
    }

    // Reporte: campos aditivos rs_dirs/ps_dirs con orden alfabetico.
    {
        WarmerReport r;
        r.timestampUtc = "2026-12-17T00:00:00Z";
        r.rsDirs.push_back("build\\\\warm_sample\\\\rs");
        r.psDirs.push_back("build\\\\warm_sample\\\\shaders");
        const std::string rj = BuildReportJson(r);
        Check(rj.find("\"rs_dirs\":[") != std::string::npos, "report rs_dirs");
        Check(rj.find("\"ps_dirs\":[") != std::string::npos, "report ps_dirs");
        Check(rj.find("\"prepare_failed\"") < rj.find("\"ps_dirs\"") &&
                  rj.find("\"ps_dirs\"") < rj.find("\"psos_compiled\""),
              "report ps_dirs ordenado");
        Check(rj.find("\"registry_loaded\"") < rj.find("\"rs_dirs\"") &&
                  rj.find("\"rs_dirs\"") < rj.find("\"threads\""),
              "report rs_dirs ordenado");
    }

    fs::remove_all(root, ec);
}

void TestFailureAndReportJson() {
    FailureRecord fr;
    fr.layoutHash = 0x0011223344556677ull;
    fr.rootSigHash = 0x8899aabbccddeeffull;
    fr.flags = 0x4000;
    fr.meshGroupId = 1234;
    fr.msHash = 0x0102030405060708ull;
    fr.psHash = 0x1112131415161718ull;
    fr.asHash = 0;
    fr.reason = "create_failed \"quoted\"\\line\nnext";
    fr.source = "mesh_warmer";
    fr.stage = "cs_fast";
    fr.variant = "fast";
    fr.psSource = "none";
    fr.rootSigSource = "sidecar";
    fr.hresult = static_cast<int32_t>(0x887A0005u);
    const std::string fj = BuildFailureJson(fr);
    Check(fj.find("\"hresult\":\"0x887a0005\"") != std::string::npos, "failure JSON hresult hex");
    Check(fj.find("\"hr\":\"0x887a0005\"") != std::string::npos, "failure JSON hr alias");
    Check(fj.find("\"layout_hash\":\"0x0011223344556677\"") != std::string::npos, "failure JSON layout_hash");
    Check(fj.find("\"root_sig_hash\":\"0x8899aabbccddeeff\"") != std::string::npos, "failure JSON root_sig_hash");
    Check(fj.find("\"mesh_group_id\":1234") != std::string::npos, "failure JSON mesh_group_id");
    Check(fj.find("\"flags\":16384") != std::string::npos, "failure JSON flags");
    Check(fj.find("\"stage\":\"cs_fast\"") != std::string::npos, "failure JSON stage");
    Check(fj.find("\"variant\":\"fast\"") != std::string::npos, "failure JSON variant");
    Check(fj.find("\"ps_source\":\"none\"") != std::string::npos, "failure JSON ps_source");
    Check(fj.find("\"root_sig_source\":\"sidecar\"") != std::string::npos, "failure JSON root_sig_source");
    Check(fj.find("\\\"quoted\\\"\\\\line\\nnext") != std::string::npos, "failure JSON reason escapado");
    Check(fj.find("\"source\":\"mesh_warmer\"") != std::string::npos, "failure JSON source");

    WarmerReport r;
    r.timestampUtc = "2026-12-17T00:00:00Z";
    r.exeName = "Game \"X\"\\y\n.exe";
    r.registry = "C:\\logs\\mesh_registry.bin";
    r.cacheRoot = "cache/translated";
    r.failedDir = "logs/failed";
    r.priority = "below";
    r.commitStatus = "ok";
    r.adapter = "MockGPU\t1";
    r.dryRun = true;
    r.registryLoaded = true;
    r.threads = 4;
    r.bundlesTotal = 2;
    r.bundlesValid = 1;
    r.bundlesInvalid = 1;
    r.psosTotal = 1;
    r.psosCompiled = 0;
    r.psosFailed = 1;
    r.prepareConverted = 1;
    r.prepareFailed = 0;
    r.d3d12CorePath = "C:\\x\\D3D12\\D3D12Core.dll";
    r.d3d12CoreVersion = "1.618.3.0";
    r.d3d12Debug = true;
    r.d3d12DebugLayer = true;
    r.d3d12DebugStatus = "enabled; infoqueue_attached";
    r.d3d12DebugMessages.push_back("severity=ERROR id=1423 desc=bad");
    r.d3d12InfoQueueErrors = 1;
    r.d3d12InfoQueueWarnings = 2;
    r.d3d12InfoQueueMessages = 3;
    r.d3d12SdkStatus = "exports_enabled";
    r.totalTimeMs = 25;
    r.warning = "no_bundles";
    ReportFailedEntry fe;
    fe.meshGroupId = 99;
    fe.layoutHash = 0xabc;
    fe.hresult = static_cast<int32_t>(0x80004005u);
    fe.stage = "vs_fallback";
    fe.variant = "fallback";
    fe.reason = "state \"bad\"";
    fe.file = "99_0000000000000001.json";
    r.failed.push_back(fe);
    ReportJobEntry je;
    je.layoutHash = 0xabc;
    je.meshGroupId = 99;
    je.hresult = static_cast<int32_t>(0x80004005u);
    je.timeMs = 7;
    je.stage = "vs_fallback";
    je.variant = "fallback";
    je.state = "failed";
    je.reason = "state \"bad\"";
    je.psSource = "sidecar";
    je.rootSigSource = "minimal";
    je.minimalRetry = true;
    r.jobs.push_back(je);
    const std::string rj = BuildReportJson(r);
    Check(rj.find("\"exe_name\":\"Game \\\"X\\\"\\\\y\\n.exe\"") != std::string::npos, "report JSON exe_name escapado");
    Check(rj.find("\"d3d12_core_path\":\"C:\\\\x\\\\D3D12\\\\D3D12Core.dll\"") != std::string::npos,
          "report JSON d3d12_core_path");
    Check(rj.find("\"d3d12_core_version\":\"1.618.3.0\"") != std::string::npos, "report JSON d3d12_core_version");
    Check(rj.find("\"d3d12_debug\":true") != std::string::npos &&
              rj.find("\"d3d12_debug_layer\":true") != std::string::npos,
          "report JSON d3d12_debug/debug_layer");
    Check(rj.find("\"d3d12_debug_messages\":[\"severity=ERROR id=1423 desc=bad\"]") != std::string::npos,
          "report JSON d3d12_debug_messages");
    Check(rj.find("\"d3d12_infoqueue_errors\":1") != std::string::npos &&
              rj.find("\"d3d12_infoqueue_messages\":3") != std::string::npos &&
              rj.find("\"d3d12_infoqueue_warnings\":2") != std::string::npos,
          "report JSON d3d12_infoqueue contadores");
    Check(rj.find("\"d3d12_sdk_status\":\"exports_enabled\"") != std::string::npos,
          "report JSON d3d12_sdk_status");
    Check(rj.find("\"d3d12_core_path\"") < rj.find("\"d3d12_core_version\"") &&
              rj.find("\"d3d12_core_version\"") < rj.find("\"d3d12_debug\"") &&
              rj.find("\"d3d12_debug\"") < rj.find("\"d3d12_debug_layer\"") &&
              rj.find("\"d3d12_debug_layer\"") < rj.find("\"d3d12_debug_messages\"") &&
              rj.find("\"d3d12_debug_messages\"") < rj.find("\"d3d12_debug_status\"") &&
              rj.find("\"d3d12_debug_status\"") < rj.find("\"d3d12_infoqueue_errors\"") &&
              rj.find("\"d3d12_infoqueue_warnings\"") < rj.find("\"d3d12_sdk_status\"") &&
              rj.find("\"d3d12_sdk_status\"") < rj.find("\"dry_run\""),
          "report JSON d3d12 claves ordenadas");
    Check(rj.find("\"adapter\":\"MockGPU\\t1\"") != std::string::npos, "report JSON adapter escapado");
    Check(rj.find("\"psos_compiled\":0") != std::string::npos &&
              rj.find("\"psos_failed\":1") != std::string::npos &&
              rj.find("\"psos_total\":1") != std::string::npos,
          "report JSON contadores PSO");
    Check(rj.find("\"bundles_invalid\":1") != std::string::npos &&
              rj.find("\"bundles_total\":2") != std::string::npos &&
              rj.find("\"bundles_valid\":1") != std::string::npos,
          "report JSON contadores bundles");
    Check(rj.find("\"registry_loaded\":true") != std::string::npos, "report JSON registry_loaded bool");
    Check(rj.find("\"time_ms\":7") != std::string::npos, "report JSON job time_ms");
    Check(rj.find("\"minimal_retry\":true") != std::string::npos, "report JSON job minimal_retry");
    Check(rj.find("\"file\":\"99_0000000000000001.json\"") != std::string::npos, "report JSON failed file");
    Check(rj.find("\"reason\":\"state \\\"bad\\\"\"") != std::string::npos, "report JSON reason escapado");
    // Claves ordenadas: primeras claves alfabeticas.
    Check(rj.rfind("{\"adapter\":", 0) == 0, "report JSON claves ordenadas (adapter primero)");
    const size_t pCommit = rj.find("\"commit_status\"");
    const size_t pDry = rj.find("\"dry_run\"");
    const size_t pExe = rj.find("\"exe_name\"");
    const size_t pFail = rj.find("\"failed\":");
    const size_t pJobs = rj.find("\"jobs\":");
    const size_t pThreads = rj.find("\"threads\"");
    const size_t pTs = rj.find("\"timestamp_utc\"");
    Check(pCommit < pDry && pDry < pExe && pExe < pFail && pFail < pJobs && pJobs < pThreads && pThreads < pTs,
          "report JSON orden de claves top-level");
}

void TestPsoCacheHeader() {
    namespace fs = std::filesystem;
    using namespace mh::pso_cache;

    // CRC-32 IEEE conocido.
    Check(Crc32Ieee("123456789", 9) == 0xCBF43926u, "pso_cache CRC32 IEEE vector");
    Check(Crc32Ieee(nullptr, 0) == 0u, "pso_cache CRC32 vacio");

    // DefaultPsoCachePath.
    Check(DefaultPsoCachePath(L"") == L"pso_cache.bin", "DefaultPsoCachePath vacio");
    Check(DefaultPsoCachePath(L"C:\\repo\\cache\\translated") == L"C:\\repo\\cache\\pso_cache.bin",
          "DefaultPsoCachePath translated -> padre");
    Check(DefaultPsoCachePath(L"C:\\repo\\cache\\TRANSLATED\\") == L"C:\\repo\\cache\\pso_cache.bin",
          "DefaultPsoCachePath translated case-insensitive/trailing");
    Check(DefaultPsoCachePath(L"C:\\repo\\cache\\other") == L"C:\\repo\\cache\\other\\pso_cache.bin",
          "DefaultPsoCachePath no translated -> root");
    Check(DefaultPsoCachePath(L"translated") == L"pso_cache.bin", "DefaultPsoCachePath relativo translated");

    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path(ec) / ("mesh_hybrid_pso_cache_test_" + std::to_string(stamp));
    if (ec) return;
    fs::remove_all(root, ec);
    const fs::path cachePath = root / "sub" / "pso_cache.bin";

    // Load de inexistente -> false, err="open failed", entries vacio.
    {
        uint64_t luid = 1, dv = 2;
        std::vector<PsoCacheEntry> entries;
        std::string err;
        Check(!LoadPsoCache(cachePath.wstring(), luid, dv, entries, &err), "Load inexistente false");
        Check(err == "open failed", "Load inexistente err open failed");
        Check(entries.empty() && luid == 0 && dv == 0, "Load inexistente limpia salidas");
    }

    // Save/Load roundtrip con dedupe (ultimo gana) y orden determinista.
    std::vector<PsoCacheEntry> input;
    {
        PsoCacheEntry e;
        e.layout_hash = 0x2222ull;
        e.bundle_crc32 = 0xBBBBu;
        e.stage = 2;
        e.aux_hash = 0xAAAAull;
        e.blob = {1, 2, 3};
        input.push_back(e);
    }
    {
        PsoCacheEntry e;
        e.layout_hash = 0x1111ull;
        e.bundle_crc32 = 0xAAAAu;
        e.stage = 0;
        e.aux_hash = 0;
        e.blob = {9, 8, 7, 6, 5, 4, 3, 2, 1};  // 9 bytes -> padding a 8
        input.push_back(e);
    }
    {
        PsoCacheEntry e;  // duplicado de (0x1111,0,AAAA,0) que reemplaza al anterior
        e.layout_hash = 0x1111ull;
        e.bundle_crc32 = 0xAAAAu;
        e.stage = 0;
        e.aux_hash = 0;
        e.blob = {42, 43};
        input.push_back(e);
    }
    {
        PsoCacheEntry e;
        e.layout_hash = 0x2222ull;
        e.bundle_crc32 = 0xBBBBu;
        e.stage = 3;
        e.aux_hash = 0;
        e.blob = {7, 7, 7, 7, 7, 7, 7, 7};
        input.push_back(e);
    }
    std::string serr;
    Check(SavePsoCache(cachePath.wstring(), 0x1122334455667788ull, 0x0001000200030004ull, input, &serr),
          "pso_cache Save roundtrip");
    Check(serr.empty(), "pso_cache Save err vacio");

    // Inspeccion binaria de cabecera/tabla.
    {
        std::ifstream in(cachePath, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Check(bytes.size() >= kHeaderSize, "pso_cache fichero >= header");
        if (bytes.size() >= kHeaderSize) {
            FileHeader h{};
            std::memcpy(&h, bytes.data(), sizeof(h));
            Check(h.magic == kMagic && h.version == kVersion && h.header_size == 64 && h.entry_size == 48,
                  "pso_cache header campos");
            Check(h.entry_count == 3, "pso_cache dedupe count=3");
            Check(h.adapter_luid == 0x1122334455667788ull && h.driver_version == 0x0001000200030004ull,
                  "pso_cache identity");
            Check(h.total_size == bytes.size() && (h.total_size % 8) == 0, "pso_cache total_size alineado");
            Check(h.flags == 0 && h.reserved0 == 0 && h.reserved[0] == 0 && h.reserved[1] == 0 &&
                      h.reserved[2] == 0,
                  "pso_cache header reservados");
            std::vector<uint8_t> zeroed = bytes;
            std::memset(zeroed.data() + offsetof(FileHeader, crc32), 0, 4);
            Check(Crc32Ieee(zeroed.data(), zeroed.size()) == h.crc32, "pso_cache crc global");
            Check(bytes[bytes.size() - 1] != 0xEE, "pso_cache padding/trailing");
        }
    }

    {
        uint64_t luid = 0, dv = 0;
        std::vector<PsoCacheEntry> loaded;
        std::string lerr;
        Check(LoadPsoCache(cachePath.wstring(), luid, dv, loaded, &lerr), "pso_cache Load roundtrip");
        Check(lerr.empty(), "pso_cache Load err vacio");
        Check(luid == 0x1122334455667788ull && dv == 0x0001000200030004ull, "pso_cache Load identity");
        Check(loaded.size() == 3, "pso_cache Load 3 entradas");
        if (loaded.size() == 3) {
            // Orden: (0x1111, stage0), (0x2222, stage2), (0x2222, stage3)
            Check(loaded[0].layout_hash == 0x1111ull && loaded[0].stage == 0 &&
                      loaded[0].blob == std::vector<uint8_t>({42, 43}),
                  "pso_cache dedupe ultimo gana");
            Check(loaded[1].layout_hash == 0x2222ull && loaded[1].stage == 2 &&
                      loaded[1].blob == std::vector<uint8_t>({1, 2, 3}),
                  "pso_cache orden/entrada 1");
            Check(loaded[2].layout_hash == 0x2222ull && loaded[2].stage == 3 && loaded[2].blob.size() == 8,
                  "pso_cache orden/entrada 2");
        }
        const PsoCacheEntry* found = FindPsoCacheEntry(loaded, 0x2222ull, 0xBBBBu, 2, 0xAAAAull);
        Check(found != nullptr && found->blob.size() == 3, "FindPsoCacheEntry encontrada");
        Check(FindPsoCacheEntry(loaded, 0x2222ull, 0xBBBBu, 2, 0) == nullptr,
              "FindPsoCacheEntry aux_hash distinto");
        Check(FindPsoCacheEntry(loaded, 0xFFFFull, 0xBBBBu, 2, 0xAAAAull) == nullptr,
              "FindPsoCacheEntry layout distinto");
    }

    // Validacion de entradas invalidas en Save.
    {
        PsoCacheEntry bad;
        bad.layout_hash = 1;
        bad.stage = 6;  // Hito 8B: stages 0..5 son validos (5 = PsoStage::GfxTier0).
        bad.blob = {1};
        std::string err;
        Check(!SavePsoCache(cachePath.wstring(), 1, 2, {bad}, &err) && !err.empty(),
              "Save stage invalido rechazado");
        bad.stage = 0;
        bad.blob.clear();
        Check(!SavePsoCache(cachePath.wstring(), 1, 2, {bad}, &err), "Save blob vacio rechazado");
        bad.blob.assign(kMaxBlobBytes + 1, 0);
        Check(!SavePsoCache(cachePath.wstring(), 1, 2, {bad}, &err), "Save blob demasiado grande rechazado");
        std::vector<PsoCacheEntry> tooMany(kMaxEntries + 1);
        for (auto& e : tooMany) {
            e.blob = {1};
        }
        Check(!SavePsoCache(cachePath.wstring(), 1, 2, tooMany, &err), "Save demasiadas entradas rechazado");
    }

    // Corrupciones -> Load false sin lanzar.
    {
        std::ifstream in(cachePath, std::ios::binary);
        std::vector<uint8_t> good((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        auto writeAll = [&](const fs::path& p, const std::vector<uint8_t>& b) {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
        };
        const fs::path badPath = root / "bad.bin";
        uint64_t luid = 0, dv = 0;
        std::vector<PsoCacheEntry> entries;
        std::string err;

        auto tamper = [&](size_t off, uint8_t value, const char* what) {
            std::vector<uint8_t> b = good;
            if (off < b.size()) b[off] ^= value;
            writeAll(badPath, b);
            Check(!LoadPsoCache(badPath.wstring(), luid, dv, entries, &err) && !err.empty(), what);
            Check(entries.empty() && luid == 0 && dv == 0, what);
        };
        tamper(0, 0xFF, "Load magic corrupto");
        tamper(48, 0x01, "Load crc global corrupto");
        tamper(64 + 12, 0x01, "Load stage corrupto");  // stage byte de la primera entrada (0 -> 1?) y crc
        tamper(good.size() - 1, 0x01, "Load ultimo byte corrupto");

        // Fichero truncado y basura.
        std::vector<uint8_t> tiny(good.begin(), good.begin() + 10);
        writeAll(badPath, tiny);
        Check(!LoadPsoCache(badPath.wstring(), luid, dv, entries, &err), "Load truncado");
        std::vector<uint8_t> garbage(128, 0xAB);
        writeAll(badPath, garbage);
        Check(!LoadPsoCache(badPath.wstring(), luid, dv, entries, &err), "Load basura");

        // L-2: cota practica kMaxFileBytes. Cabecera valida que declara un
        // total_size por encima del limite -> rechazo sin reservar/cargar.
        Check(kMaxFileBytes == (256u << 20), "pso_cache kMaxFileBytes=256MiB");
        {
            FileHeader huge{};
            huge.magic = kMagic;
            huge.version = kVersion;
            huge.header_size = static_cast<uint16_t>(kHeaderSize);
            huge.entry_count = 0;
            huge.entry_size = kEntrySize;
            huge.total_size = static_cast<uint64_t>(kMaxFileBytes) + 8ull;
            std::vector<uint8_t> hb(kHeaderSize, 0);
            std::memcpy(hb.data(), &huge, sizeof(huge));
            writeAll(badPath, hb);
            err.clear();
            Check(!LoadPsoCache(badPath.wstring(), luid, dv, entries, &err) && err == "file too large",
                  "Load total_size > kMaxFileBytes rechazado");
            Check(entries.empty() && luid == 0 && dv == 0, "Load total_size > limite limpia salidas");
        }

        // Hito 6.1: regresiones pso_cache.bin v2 (version=2, rechazo v1, stages 0..3,
        // ComputeGfxAuxHash e IsSafePodGfxSubobject).
        {
            Check(kVersion == 2u, "pso_cache kVersion == 2");
            // Rechazo fail-safe de fichero con version 1.
            std::vector<uint8_t> v1 = good;
            FileHeader vh{};
            std::memcpy(&vh, v1.data(), sizeof(vh));
            vh.version = 1u;
            vh.crc32 = 0u;
            std::memcpy(v1.data(), &vh, sizeof(vh));
            vh.crc32 = Crc32Ieee(v1.data(), v1.size());
            std::memcpy(v1.data(), &vh, sizeof(vh));
            writeAll(badPath, v1);
            err.clear();
            Check(!LoadPsoCache(badPath.wstring(), luid, dv, entries, &err) && err == "unsupported version",
                  "pso_cache v1 rechazado limpiamente");

            // ComputeGfxAuxHash determinista y sensible a gfx_state y PS.
            const uint8_t s1[] = {1, 2, 3, 4, 5, 6, 7, 8};
            const uint8_t s2[] = {1, 2, 3, 4, 5, 6, 7, 9};
            const uint8_t ps1[] = {0xAA, 0xBB};
            const uint8_t ps2[] = {0xAA, 0xBC};
            const uint64_t h1 = ComputeGfxAuxHash(s1, sizeof(s1), ps1, sizeof(ps1));
            const uint64_t h1b = ComputeGfxAuxHash(s1, sizeof(s1), ps1, sizeof(ps1));
            const uint64_t h2 = ComputeGfxAuxHash(s2, sizeof(s2), ps1, sizeof(ps1));
            const uint64_t h3 = ComputeGfxAuxHash(s1, sizeof(s1), ps2, sizeof(ps2));
            const uint64_t h4 = ComputeGfxAuxHash(s1, sizeof(s1), nullptr, 0);
            Check(h1 == h1b && h1 != 0, "ComputeGfxAuxHash determinista");
            Check(h1 != h2 && h1 != h3 && h1 != h4, "ComputeGfxAuxHash sensible a estado/PS");

            // Roundtrip con los 4 stages (CsFast, CsFallback, GfxFast, GfxFallback).
            const fs::path v2Path = root / "v2_all_stages.bin";
            std::vector<PsoCacheEntry> all4 = {
                {0xCAFEull, 0x1234u, static_cast<uint32_t>(PsoStage::CsFast), 0ull, {10, 11}},
                {0xCAFEull, 0x1234u, static_cast<uint32_t>(PsoStage::CsFallback), 0ull, {12, 13}},
                {0xCAFEull, 0x1234u, static_cast<uint32_t>(PsoStage::GfxFast), h1, {14, 15, 16}},
                {0xCAFEull, 0x1234u, static_cast<uint32_t>(PsoStage::GfxFallback), h1, {17, 18, 19, 20}},
            };
            std::string serr2, lerr2;
            Check(SavePsoCache(v2Path.wstring(), 0x1111ull, 0x2222ull, all4, &serr2), "pso_cache v2 Save 4 stages");
            std::vector<PsoCacheEntry> loaded4;
            Check(LoadPsoCache(v2Path.wstring(), luid, dv, loaded4, &lerr2) && loaded4.size() == 4,
                  "pso_cache v2 Load 4 stages");
            Check(FindPsoCacheEntry(loaded4, 0xCAFEull, 0x1234u, 2u, h1) != nullptr,
                  "pso_cache v2 Find GfxFast");
            Check(FindPsoCacheEntry(loaded4, 0xCAFEull, 0x1234u, 3u, h1) != nullptr,
                  "pso_cache v2 Find GfxFallback");

            // IsSafePodGfxSubobject (valores verificados contra d3d12.h 10.0.26100.0).
            const uint32_t safe[] = {8u, 9u, 10u, 11u, 13u, 15u, 16u, 17u, 18u, 20u, 21u, 26u, 27u, 28u};
            for (uint32_t t : safe) Check(IsSafePodGfxSubobject(t), "IsSafePodGfxSubobject acepta POD");
            const uint32_t unsafe[] = {0u, 1u, 2u, 7u, 12u, 14u, 19u, 22u, 24u, 25u};
            for (uint32_t t : unsafe) Check(!IsSafePodGfxSubobject(t), "IsSafePodGfxSubobject rechaza no-POD");
        }
    }

    fs::remove_all(root, ec);
}

void TestPipelineLibCache() {
    namespace fs = std::filesystem;
    namespace pl = mh::pipeline_lib;
    const std::wstring k1 = pl::MakePipelineKey(0x0123456789abcdefull, 2u, 0xdeadbeefu, 0xfeedfacecafebeefull);
    const std::wstring k2 = pl::MakePipelineKey(0x0123456789abcdefull, 2u, 0xdeadbeefu, 0xfeedfacecafebeefull);
    const std::wstring k3 = pl::MakePipelineKey(0x0123456789abcdefull, 0u, 0xdeadbeefu, 0ull);
    Check(k1 == k2, "pipeline_lib MakePipelineKey determinista");
    Check(k1 != k3, "pipeline_lib MakePipelineKey distingue stage/aux");
    Check(k1 == L"mh_0123456789abcdef_2_deadbeef_feedfacecafebeef", "pipeline_lib MakePipelineKey formato canonico");

    const fs::path root = fs::temp_directory_path() / L"mh_test_pipeline_lib";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const std::wstring path = (root / L"pipeline_lib.bin").wstring();

    const std::vector<uint8_t> sampleBlob = {0x10, 0x20, 0x30, 0x40, 0x55, 0xAA, 0xDE, 0xAD};
    std::string err;
    Check(pl::SavePipelineLibrary(path, 0x1111ull, 0x2222ull, 11u, 4u, sampleBlob.data(), sampleBlob.size(), &err),
          "pipeline_lib SavePipelineLibrary ok");
    uint32_t entries = 0;
    std::vector<uint8_t> loaded;
    Check(pl::LoadPipelineLibrary(path, 0x1111ull, 0x2222ull, 11u, entries, loaded, &err),
          "pipeline_lib LoadPipelineLibrary roundtrip ok");
    Check(entries == 4u && loaded == sampleBlob, "pipeline_lib roundtrip payload/entries exactos");
    Check(!pl::LoadPipelineLibrary(path, 0x9999ull, 0x2222ull, 11u, entries, loaded, &err) &&
              err == "adapter_luid mismatch",
          "pipeline_lib rechaza adapter_luid distinto");
    Check(!pl::LoadPipelineLibrary(path, 0x1111ull, 0x9999ull, 11u, entries, loaded, &err) &&
              err == "driver_version mismatch",
          "pipeline_lib rechaza driver_version distinto");
    Check(!pl::LoadPipelineLibrary(path, 0x1111ull, 0x2222ull, 10u, entries, loaded, &err) &&
              err == "convert_abi mismatch",
          "pipeline_lib rechaza convert_abi distinto");

    // Corrupcion de payload.
    {
        std::vector<uint8_t> raw;
        std::ifstream in(path, std::ios::binary);
        raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        raw.back() ^= 0xFFu;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }
    Check(!pl::LoadPipelineLibrary(path, 0x1111ull, 0x2222ull, 11u, entries, loaded, &err) &&
              err == "blob crc mismatch",
          "pipeline_lib rechaza blob corrupto");

    // CLI --pipeline-lib y alias --target-exe.
    {
        WarmerOptions opts;
        std::string cerr;
        const CliResult cr = ParseCli({L"--pipeline-lib", L"C:\\x\\pl.bin", L"--target-exe", L"game.exe"}, opts, cerr);
        Check(cr == CliResult::Ok && opts.pipelineLib == L"C:\\x\\pl.bin" && opts.exeName == L"game.exe",
              "CLI acepta --pipeline-lib y --target-exe");
    }

    fs::remove_all(root, ec);
}

void TestV0106Block3Helpers() {
    // GfxRootSignatureFlags: limpia TODO DENY_*, preserva STREAM_OUTPUT/heap,
    // fuerza ALLOW_IA y descarta LOCAL_ROOT/desconocidos.
    const uint32_t denyAll = 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x100u | 0x200u;  // 0x33e
    Check(mh::warmer::GfxRootSignatureFlags(0u) == 0x1u, "v0106 warmer: orig=0 -> 0x1");
    Check(mh::warmer::GfxRootSignatureFlags(denyAll) == 0x1u, "v0106 warmer: all DENY -> 0x1");
    const uint32_t origAll = denyAll | 0x80u | 0x40u | 0x400u | 0x800u | 0x10000u;
    Check(mh::warmer::GfxRootSignatureFlags(origAll) == (0x1u | 0x40u | 0x400u | 0x800u),
          "v0106 warmer: gfx flags preserva STREAM_OUTPUT + heap, limpia DENY/LOCAL/otros");
    Check((mh::warmer::GfxRootSignatureFlags(origAll) & denyAll) == 0u, "v0106 warmer: 0 bits DENY");

    // SanitizeGfxPipelineFlags: mascara 0x3.
    Check(mh::warmer::SanitizeGfxPipelineFlags(0xFFFFu) == 0x3u, "v0106 warmer: flags 0xFFFF -> 0x3");
    Check(mh::warmer::SanitizeGfxPipelineFlags(0xDEADu) == 0x1u, "v0106 warmer: flags 0xDEAD -> 0x1");
    Check(mh::warmer::SanitizeGfxPipelineFlags(0x4u) == 0u, "v0106 warmer: DYNAMIC_DEPTH_BIAS -> 0");

    // Orden canonico de subobjetos (paridad Rust build_gfx_stream v0.10.6).
    Check((mh::warmer::GfxStreamSubobjectOrder(true) ==
           std::vector<uint32_t>{12u, 0u, 2u, 1u, 14u}),
          "v0106 warmer: orden minimal INPUT_LAYOUT,RS,PS,VS,TOPOLOGY");
    Check((mh::warmer::GfxStreamSubobjectOrder(false) ==
           std::vector<uint32_t>{10u, 8u, 11u, 15u, 17u, 12u, 0u, 2u, 1u, 14u}),
          "v0106 warmer: orden completo RASTERIZER..SAMPLE_DESC, INPUT_LAYOUT, RS, PS, VS, TOPOLOGY");

    // SanitizeGfxStateFlagsBytes: solo FLAGS cambia; resto byte a byte igual.
    auto addSub = [](std::vector<uint8_t>& b, uint32_t type, size_t size, uint8_t fill) -> size_t {
        const size_t off = b.size();
        b.resize(off + size, fill);
        uint8_t tb[4] = {static_cast<uint8_t>(type), static_cast<uint8_t>(type >> 8),
                         static_cast<uint8_t>(type >> 16), static_cast<uint8_t>(type >> 24)};
        std::memcpy(b.data() + off, tb, 4);
        return off;
    };
    auto writeU32 = [](std::vector<uint8_t>& b, size_t off, uint32_t v) {
        uint8_t vb[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8),
                         static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 24)};
        std::memcpy(b.data() + off, vb, 4);
    };
    auto readU32 = [](const std::vector<uint8_t>& b, size_t off) -> uint32_t {
        return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8) |
               (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24);
    };

    std::vector<uint8_t> state;
    addSub(state, 8u, 336u, 0xA5);   // BLEND
    addSub(state, 9u, 8u, 0x11);     // SAMPLE_MASK
    addSub(state, 10u, 48u, 0x22);   // RASTERIZER
    addSub(state, 11u, 56u, 0x33);   // DEPTH_STENCIL
    addSub(state, 12u, 24u, 0x44);   // INPUT_LAYOUT
    addSub(state, 13u, 8u, 0x55);    // IB_STRIP_CUT_VALUE
    addSub(state, 15u, 40u, 0x66);   // RENDER_TARGET_FORMATS
    addSub(state, 16u, 8u, 0x77);    // DEPTH_STENCIL_FORMAT
    addSub(state, 17u, 16u, 0x88);   // SAMPLE_DESC
    addSub(state, 18u, 8u, 0x99);    // NODE_MASK
    const size_t flagsOff = addSub(state, 20u, 8u, 0x00);  // FLAGS
    writeU32(state, flagsOff + 4, 0xDEADu);
    addSub(state, 21u, 64u, 0xAA);   // DEPTH_STENCIL1
    addSub(state, 22u, 32u, 0xBB);   // VIEW_INSTANCING
    addSub(state, 26u, 64u, 0xCC);   // DEPTH_STENCIL2
    addSub(state, 27u, 48u, 0xDD);   // RASTERIZER1
    addSub(state, 28u, 48u, 0xEE);   // RASTERIZER2
    Check((state.size() & 7u) == 0u, "v0106 warmer: gfx_state alineado");

    const auto sanitized = mh::warmer::SanitizeGfxStateFlagsBytes(state);
    Check(sanitized.has_value() && sanitized->size() == state.size(),
          "v0106 warmer: sanitize gfx_state OK mismo tamano");
    if (sanitized) {
        Check(readU32(*sanitized, flagsOff + 4) == (0xDEADu & 0x3u),
              "v0106 warmer: FLAGS saneado a 0xDEAD & 3 = 1");
        bool othersIntact = true;
        for (size_t i = 0; i < state.size(); ++i) {
            if (i >= flagsOff + 4 && i < flagsOff + 8) continue;
            if ((*sanitized)[i] != state[i]) {
                othersIntact = false;
                break;
            }
        }
        Check(othersIntact, "v0106 warmer: resto de subobjetos intacto byte a byte");
    }

    // Sin FLAGS: identidad exacta.
    std::vector<uint8_t> noFlags;
    addSub(noFlags, 10u, 48u, 0x22);
    addSub(noFlags, 17u, 16u, 0x88);
    const auto sanNoFlags = mh::warmer::SanitizeGfxStateFlagsBytes(noFlags);
    Check(sanNoFlags.has_value() && *sanNoFlags == noFlags, "v0106 warmer: sin FLAGS identidad");

    // Streams invalidos -> nullopt.
    Check(!mh::warmer::SanitizeGfxStateFlagsBytes(std::vector<uint8_t>{}).has_value(),
          "v0106 warmer: vacio -> nullopt");
    Check(!mh::warmer::SanitizeGfxStateFlagsBytes(std::vector<uint8_t>(7, 0)).has_value(),
          "v0106 warmer: len 7 no multiplo de 8 -> nullopt");
    std::vector<uint8_t> unknown;
    addSub(unknown, 99u, 8u, 0);
    Check(!mh::warmer::SanitizeGfxStateFlagsBytes(unknown).has_value(),
          "v0106 warmer: tipo desconocido -> nullopt");
    std::vector<uint8_t> rootSigSub;
    addSub(rootSigSub, 0u, 8u, 0);
    Check(!mh::warmer::SanitizeGfxStateFlagsBytes(rootSigSub).has_value(),
          "v0106 warmer: ROOT_SIGNATURE no permitido -> nullopt");
    std::vector<uint8_t> truncated;
    addSub(truncated, 8u, 16u, 0);
    truncated.resize(16);
    Check(!mh::warmer::SanitizeGfxStateFlagsBytes(truncated).has_value(),
          "v0106 warmer: BLEND truncado -> nullopt");
}

}  // namespace

int test_warmer_logic_main() {
    g_failures = 0;
    TestCli();
    TestFormatAndFailure();
    TestDiscoveryAndPlanning();
    TestRegistryDiscoveryAndFailure();
    TestSidecarDirCandidates();
    TestScheduler();
    TestFailureAndReportJson();
    TestPsoCacheHeader();
    TestPipelineLibCache();
    TestV0106Block3Helpers();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_warmer_logic\n", g_failures);
        return 1;
    }
    std::printf("test_warmer_logic: OK\n");
    return 0;
}
