// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// src/warmer/warmer_logic.h — Hito 4: logica pura (sin D3D12/DXC/GPU) del
// precalentador offline mesh_warmer.exe.
//
// Contiene:
//  - parseo CLI (contrato docs/HITO4_CONTRACT.md §2)
//  - descubrimiento/planificacion de bundles y jobs (§1/§3)
//  - scheduler paralelo determinista con funcion de compilacion inyectable
//  - JSON de fallo (<failed_dir>/<mgid|unknown>_<ms_hash16>.json, §4)
//  - JSON determinista del reporte final (§5)
//
// Testeable de forma aislada por tests/cpp/test_warmer_logic.cpp (sin GPU).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace mh::warmer {

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------
enum class Priority { Below = 0, Normal = 1, Idle = 2 };
const char* PriorityName(Priority p) noexcept;

// Mapeo puro priority -> constante Win32 de clase de prioridad de proceso
// (IDLE_PRIORITY_CLASS=0x40, BELOW_NORMAL_PRIORITY_CLASS=0x4000,
// NORMAL_PRIORITY_CLASS=0x20) para poder testearlo sin D3D12/Windows.
uint32_t PriorityClassValue(Priority p) noexcept;

struct WarmerOptions {
    std::wstring registry;       // --registry (vacio = resolver como proxy)
    std::wstring cacheRoot;      // --cache-root
    std::wstring logDir;         // --log-dir
    std::wstring failedDir;      // --failed-dir
    std::wstring report;         // --report
    int threads = 0;             // --threads N (0 = auto hardware_concurrency)
    Priority priority = Priority::Below;
    std::wstring exeName;       // --exe-name <game.exe>
    bool staged = false;         // --staged
    std::wstring shadersDir;     // --shaders-dir
    std::wstring rsDir;          // --rs-dir
    std::wstring psDir;          // --ps-dir
    std::wstring psoCache;       // --pso-cache <path>
    std::wstring pipelineLib;    // --pipeline-lib <path> (Hito 7 Fase 2)
    int commitTimeoutMs = 30000; // --commit-timeout-ms
    bool dryRun = false;         // --dry-run
    bool quiet = false;          // --quiet
    bool prepare = false;        // --prepare
    bool emitSampleRs = false;   // --emit-sample-rs <dir>
    std::wstring emitSampleRsDir;
    bool d3d12Debug = false;     // --d3d12-debug / MESH_HYBRID_WARMER_DEBUG=1
    bool d3d12DebugSmoke = false;  // --d3d12-debug-smoke (smoke interno opt-in)
    bool help = false;           // --help/-h
    // Opcionales (contrato §3; no listados en §2 pero tolerados):
    uint32_t sdkVersion = 0;
    std::wstring sdkPath;
    bool keepStage = false;      // --keep-stage (extra; script -KeepStage)
};

// Variable de entorno MESH_HYBRID_WARMER_DEBUG: solo "1" activa el opt-in.
bool ParseDebugEnvValue(const char* value) noexcept;
bool ShouldEnableD3D12Debug(bool flag, const char* envValue) noexcept;

enum class CliResult { Ok = 0, Error = 1, Help = 2 };

// Parsea args SIN argv[0]. Devuelve Error y rellena err (UTF-8) si uso incorrecto.
CliResult ParseCli(const std::vector<std::wstring>& args, WarmerOptions& out, std::string& err);
std::string UsageText();

// Hilos efectivos: requested<=0 usa hw; resultado acotado a [1,32].
int ClampThreadCount(int requested, unsigned hardwareThreads) noexcept;

// ---------------------------------------------------------------------------
// Utilidades de formato / JSON
// ---------------------------------------------------------------------------
std::string FormatHex16(uint64_t v);          // 16 hex minusculas (u64)
std::string FormatHex32(uint32_t v);          // 8 hex minusculas
std::string HashHex64(uint64_t v);            // "0x" + 16 hex
std::string JsonEscape(const std::string& utf8);

// ---------------------------------------------------------------------------
// Descubrimiento de bundles
// ---------------------------------------------------------------------------
struct DiscoveredBundle {
    std::wstring dirPath;
    std::string dirName;
    uint64_t layoutHash = 0;
    bool nameValid = false;
};

// Nombre exactamente 16 digitos hex (valor = parse interpretando texto como
// %016llx, igual que FormatHex16).
bool ParseLayoutHashDirName(const std::string& name, uint64_t& out) noexcept;

// Escanea <cache_root>\v<convertAbi>\<layout_hash_hex16>\ (solo directorios),
// ordenado deterministicamente por nombre. Nunca lanza; si no existe devuelve
// vacio.
std::vector<DiscoveredBundle> DiscoverBundles(const std::wstring& cacheRoot, uint32_t convertAbi);

// ---------------------------------------------------------------------------
// Hito 4.1: autodescubrimiento de registro y cache root (solo cuando no hay
// flag/env explicito).
// ---------------------------------------------------------------------------
std::vector<std::wstring> BuildRegistryCandidates(const std::wstring& logDir, const std::wstring& exeDir,
                                                  const std::wstring& cwd);
// Devuelve el primer fichero existente (existsOut=true) o el primer candidato
// por defecto (existsOut=false). Cadena vacia solo si no hay candidatos.
std::wstring DiscoverRegistryPath(const std::vector<std::wstring>& candidates, bool* existsOut = nullptr) noexcept;

std::vector<std::wstring> BuildCacheRootCandidates(const std::wstring& exeDir, const std::wstring& cwd);
// Devuelve el primer candidato con bundles (hasBundlesOut=true) o el primero
// por defecto (hasBundlesOut=false; el caller avisa no_bundles).
std::wstring DiscoverCacheRoot(const std::vector<std::wstring>& candidates, uint32_t convertAbi,
                               bool* hasBundlesOut = nullptr) noexcept;

// Directorios de sidecars (RS o shaders/PS): ordenados y deduplicados por ruta
// normalizada (case-insensitive en Windows). Prioridad: explicitos
// (--rs-dir/--ps-dir/--shaders-dir), <logDir>\<rs|shaders>, relativos al
// registro (<dir(registry)>\<sub> y, si el directorio del registro se llama
// "reg", <padre de reg>\<sub>), relativos a cacheRoot (<parent>\<sub> y
// <abuelo>\<sub>), base de cwd y ancestros de cwd/exeDir hasta 4 niveles con
// <sub>, warm_sample\<sub> y build\warm_sample\<sub>. Si nada existe, el
// caller conserva el fallback fail-safe (root signature minima / sin PS).
enum class SidecarDirKind { RootSignature = 0, Shaders = 1 };
std::vector<std::wstring> BuildSidecarDirCandidates(
    SidecarDirKind kind, const std::vector<std::wstring>& explicitDirs, const std::wstring& registryPath,
    const std::wstring& cacheRoot, const std::wstring& logDir, const std::wstring& exeDir,
    const std::wstring& cwd);

// Artefacto de fallo de registro: unknown_registry_<fnv16>.json con
// hresult/hr 0x%08x, source="mesh_warmer", stage="registry", variant="",
// layout_hash/root_sig_hash/flags/mesh_group_id=null y searched[].
std::string RegistryFailureFileName(const std::wstring& registryPath, const std::string& reason);
std::string BuildRegistryFailureJson(int32_t hresult, const std::string& reason,
                                     const std::vector<std::wstring>& searched,
                                     const std::wstring& registryPath = std::wstring());

// ---------------------------------------------------------------------------
// Resumen de bundle + planificacion de jobs
// ---------------------------------------------------------------------------
struct BundleSummary {
    bool valid = false;
    uint64_t layoutHash = 0;
    uint64_t meshGroupId = 0;
    uint64_t msHash = 0;
    uint64_t psHash = 0;
    uint64_t asHash = 0;
    uint64_t rootSigHash = 0;
    uint32_t flags = 0;
    bool fastAvailable = false;
    bool fallbackAvailable = false;
    uint32_t fastCsSize = 0;
    uint32_t fastVsSize = 0;
    uint32_t fallbackCsSize = 0;
    uint32_t fallbackVsSize = 0;
    uint32_t asCsSize = 0;
    uint32_t tier0VsSize = 0;
    std::string dirName;
    std::string invalidReason;  // vacio si valid
};

enum class JobStage : uint32_t { CsFast = 0, CsFallback = 1, VsFast = 2, VsFallback = 3, AsCs = 4, VsTier0 = 5 };
const char* StageName(JobStage s) noexcept;
const char* StageVariant(JobStage s) noexcept;
bool IsGraphicsStage(JobStage s) noexcept;

struct PlannedJob {
    size_t bundleIndex = 0;
    uint64_t layoutHash = 0;
    uint64_t meshGroupId = 0;
    uint64_t msHash = 0;
    uint64_t psHash = 0;
    uint64_t asHash = 0;
    uint64_t rootSigHash = 0;
    JobStage stage = JobStage::CsFast;

    const char* stageName() const noexcept { return StageName(stage); }
    const char* variantName() const noexcept { return StageVariant(stage); }
};

// Plan deterministico: por bundle valido, orden cs_fast, cs_fallback, vs_fast,
// vs_fallback. Un job solo se planifica si la variante esta AVAILABLE y su
// artefacto tiene tamano > 0.
std::vector<PlannedJob> PlanBundleJobs(const BundleSummary& bundle, size_t bundleIndex);
std::vector<PlannedJob> PlanAllJobs(const std::vector<BundleSummary>& bundles);

// ---------------------------------------------------------------------------
// Scheduler paralelo determinista (funcion de compilacion inyectable)
// ---------------------------------------------------------------------------
struct JobOutcome {
    bool ok = false;
    int32_t hresult = static_cast<int32_t>(0x80004005u);  // E_FAIL
    std::string reason;
    std::string psSource = "none";
    std::string rootSigSource = "minimal";
    bool minimalRetry = false;
    uint64_t timeMs = 0;
};

using JobFn = std::function<JobOutcome(const PlannedJob&)>;

// Ejecuta jobs con `threads` hilos cooperativos (minimo 1) contra fn. Los
// resultados se devuelven en el MISMO orden que jobs. Cada outcome.timeMs se
// mide con steady_clock alrededor de fn (se sobrescribe). Excepciones de fn se
// capturan y se convierten en fallo E_FAIL reason="exception". Si totalTimeMs
// no es nulo guarda el tiempo de pared del scheduler.
std::vector<JobOutcome> RunJobsParallel(const std::vector<PlannedJob>& jobs, int threads, const JobFn& fn,
                                        uint64_t* totalTimeMs = nullptr);

// ---------------------------------------------------------------------------
// Fallos (contrato §4) y reporte final (§5)
// ---------------------------------------------------------------------------
// "<mesh_group_id|unknown>_<ms_hash16>.json"
std::string FailureFileName(uint64_t meshGroupId, uint64_t msHash64);

struct FailureRecord {
    uint64_t layoutHash = 0;
    uint64_t rootSigHash = 0;
    uint32_t flags = 0;
    uint64_t meshGroupId = 0;
    uint64_t msHash = 0;
    uint64_t psHash = 0;
    uint64_t asHash = 0;
    std::string reason = "create_failed";
    std::string source = "mesh_warmer";
    std::string stage;          // cs_fast|cs_fallback|vs_fast|vs_fallback|bundle
    std::string variant;        // fast|fallback|""
    std::string psSource = "none";
    std::string rootSigSource = "none";
    int32_t hresult = static_cast<int32_t>(0x80004005u);  // E_FAIL
};

// JSON con el esquema Hito 3 (+ stage/variant/ps_source/root_sig_source).
// hresult/hr como "0x%08x"; hashes como "0x%016llx"; deterministico.
std::string BuildFailureJson(const FailureRecord& rec);

struct ReportFailedEntry {
    uint64_t meshGroupId = 0;
    uint64_t layoutHash = 0;
    uint64_t rootSigHash = 0;
    uint64_t msHash = 0;
    uint64_t psHash = 0;
    uint64_t asHash = 0;
    uint32_t flags = 0;
    int32_t hresult = static_cast<int32_t>(0x80004005u);
    std::string stage;
    std::string variant;
    std::string psSource = "none";
    std::string rootSigSource = "none";
    std::string reason;
    std::string source = "mesh_warmer";
    std::string file;
};

struct ReportJobEntry {
    uint64_t layoutHash = 0;
    uint64_t meshGroupId = 0;
    int32_t hresult = 0;
    uint64_t timeMs = 0;
    std::string stage;
    std::string variant;
    std::string state;  // "ok" | "failed" | "planned" | "skipped"
    std::string reason;
    std::string psSource = "none";
    std::string rootSigSource = "minimal";
    bool minimalRetry = false;
};

struct WarmerReport {
    std::string timestampUtc;
    std::string exeName;
    std::string registry;
    std::string cacheRoot;
    std::string failedDir;
    std::string priority = "below";
    std::string commitStatus = "not_run";
    std::string adapter = "unknown";
    std::string warning;
    std::string fatalError;
    std::string fatalHresult;
    std::vector<std::string> registryCandidates;
    std::vector<std::string> rsDirs;
    std::vector<std::string> psDirs;
    bool dryRun = false;
    bool registryLoaded = false;
    bool priorityApplied = false;
    std::string priorityError;
    uint32_t threads = 0;
    uint32_t bundlesTotal = 0;
    uint32_t bundlesValid = 0;
    uint32_t bundlesInvalid = 0;
    uint32_t psosTotal = 0;
    uint32_t psosCompiled = 0;
    uint32_t psosFailed = 0;
    uint32_t prepareConverted = 0;
    uint32_t prepareFailed = 0;
    std::string psoCachePath;
    bool psoCacheWritten = false;
    uint32_t psoCacheEntries = 0;
    std::string psoCacheError;
    // Hito 7 Fase 2: ID3D12PipelineLibrary serializada (cache/pipeline_lib.bin).
    std::string pipelineLibPath;
    bool pipelineLibWritten = false;
    uint32_t pipelineLibEntries = 0;
    uint64_t pipelineLibBytes = 0;
    std::string pipelineLibError;
    // Hito 8A: indice Zero-Parse O(1) (cache/meta_index.bin, MHMI v1).
    std::string metaIndexPath;
    bool metaIndexWritten = false;
    uint32_t metaIndexEntries = 0;
    uint32_t metaIndexBlobs = 0;
    uint64_t metaIndexBytes = 0;
    std::string metaIndexError;
    // Hotfix v0.10.3 (Issue #2): runtime Agility/InfoQueue/Debug Layer.
    std::string d3d12CorePath;
    std::string d3d12CoreVersion;
    bool d3d12Debug = false;
    bool d3d12DebugLayer = false;
    std::string d3d12DebugStatus;
    std::vector<std::string> d3d12DebugMessages;
    uint32_t d3d12InfoQueueErrors = 0;
    uint32_t d3d12InfoQueueWarnings = 0;
    uint32_t d3d12InfoQueueMessages = 0;
    std::string d3d12SdkStatus;
    uint64_t totalTimeMs = 0;
    std::vector<ReportFailedEntry> failed;
    std::vector<ReportJobEntry> jobs;
};

// JSON UTF-8 con claves ordenadas alfabeticamente (arrays en el orden dado).
std::string BuildReportJson(const WarmerReport& r);

// ---------------------------------------------------------------------------
// Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): flags y streams gfx
// ---------------------------------------------------------------------------
// Flags GFX/host de root signature: limpia TODOS los DENY_*_ROOT_ACCESS,
// conserva ALLOW_STREAM_OUTPUT y los flags heap-direct, y fuerza
// ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
uint32_t GfxRootSignatureFlags(uint32_t orig) noexcept;
// D3D12_PIPELINE_STATE_FLAGS saneados: solo TOOL_DEBUG (0x1) y
// ALLOW_DERIVATION (0x2 documentado, sin macro en d3d12.h).
uint32_t SanitizeGfxPipelineFlags(uint32_t flags) noexcept;
// Sanea el subobjeto FLAGS de un gfx_state.bin (resto de bytes intacto).
// nullopt si el stream no es parseable o contiene un subobjeto no permitido.
std::optional<std::vector<uint8_t>> SanitizeGfxStateFlagsBytes(const std::vector<uint8_t>& gfxState) noexcept;
// Orden canonico de subobjetos del stream gfx del warmer (tipos
// D3D12_PIPELINE_STATE_SUBOBJECT_TYPE): [estado POD], INPUT_LAYOUT, RS, PS, VS,
// TOPOLOGY (paridad Rust build_gfx_stream v0.10.6).
std::vector<uint32_t> GfxStreamSubobjectOrder(bool minimal);

// Helper de rutas Windows (sin D3D12).
std::wstring JoinPathW(const std::wstring& dir, const std::wstring& name);
std::wstring ParentPathW(const std::wstring& path);
std::wstring FileNameOfPathW(const std::wstring& path);
std::wstring RemoveExtensionW(const std::wstring& name);

}  // namespace mh::warmer
