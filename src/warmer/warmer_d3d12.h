// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// src/warmer/warmer_d3d12.h — Hito 4: parte D3D12/DXGI del warmer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "dxil_converter.h"
#include "warmer_logic.h"

namespace mh::warmer {

struct BundleArtifacts {
    mh::dxil::MetaFile meta{};
    std::wstring dir;  // Hito 6.1: directorio del bundle para leer gfx_state.bin si existe
    std::vector<uint8_t> fastCs;
    std::vector<uint8_t> fastVs;
    std::vector<uint8_t> fallbackCs;
    std::vector<uint8_t> fallbackVs;
    std::vector<uint8_t> asCs;
    std::vector<uint8_t> tier0Vs;
};

struct CachedPsoBlobResult {
    uint32_t stage = 0;
    uint64_t layoutHash = 0;
    uint32_t bundleCrc32 = 0;
    uint64_t auxHash = 0;
    std::vector<uint8_t> blob;
};

struct D3DWarmResult {
    bool fatal = false;
    std::string fatalError;
    std::string adapter = "unknown";
    std::string commitStatus = "not_run";
    uint64_t adapterLuid = 0;
    uint64_t driverVersion = 0;
    bool identityOk = false;
    std::string identityError;
    // Solo blobs de jobs COMPUTE (CsFast stage 0 / CsFallback stage 1, aux_hash=0);
    // los PSO gfx se crean pero su blob sintetico no se persiste.
    std::vector<CachedPsoBlobResult> cachedBlobs;
    std::wstring psoCachePath;
    bool psoCacheWritten = false;
    uint32_t psoCacheEntries = 0;
    std::string psoCacheError;
    // Hito 7 Fase 2: ID3D12PipelineLibrary serializada (cache/pipeline_lib.bin).
    std::wstring pipelineLibPath;
    bool pipelineLibWritten = false;
    uint32_t pipelineLibEntries = 0;
    uint64_t pipelineLibBytes = 0;
    std::string pipelineLibError;
    // Hito 8A: indice Zero-Parse O(1) (cache/meta_index.bin, MHMI v1).
    std::wstring metaIndexPath;
    bool metaIndexWritten = false;
    uint32_t metaIndexEntries = 0;
    uint32_t metaIndexBlobs = 0;
    uint64_t metaIndexBytes = 0;
    std::string metaIndexError;
    // Hotfix v0.10.3 (Issue #2): runtime Agility + Debug Layer/InfoQueue.
    std::string d3d12CorePath;
    std::string d3d12CoreVersion;
    bool debugRequested = false;
    bool debugLayerAvailable = false;
    std::string debugStatus;
    std::vector<std::string> debugMessages;
    uint64_t infoQueueErrors = 0;
    uint64_t infoQueueWarnings = 0;
    uint64_t infoQueueMessages = 0;
    std::string sdkStatus;
    std::vector<JobOutcome> outcomes;
    uint64_t schedulerTimeMs = 0;
};

// Estado del Agility SDK configurado para este proceso (exports del EXE +
// SetSDKVersion solo como override con diagnostico).
struct AgilitySdkStatus {
    bool requested = false;
    bool exportsEnabled = false;
    bool corePresent = false;
    std::string sdkPath;
    std::string status = "not_requested";
};

// Fija D3D12SDKVersion/D3D12SDKPath exportados antes de cargar/usar d3d12.dll.
// Sin peticion explicita (o sin D3D12Core.dll) neutraliza los exports para
// degradar al runtime inbox sin romper ejecuciones sin Agility.
void ConfigureAgilitySdkExports(const WarmerOptions& opts, const std::wstring& exeDir) noexcept;
AgilitySdkStatus GetAgilitySdkStatus() noexcept;

// Smoke interno opt-in (--d3d12-debug-smoke): crea device (Agility si aplica),
// root signature minima y un PSO compute trivial con Debug Layer/InfoQueue.
struct D3DSmokeResult {
    bool skipped = false;
    bool ok = false;
    std::string skipReason;
    std::string error;
    std::string adapter;
    bool debugRequested = false;
    bool debugLayerAvailable = false;
    std::string debugStatus;
    std::vector<std::string> debugMessages;
    uint64_t infoQueueErrors = 0;
    uint64_t infoQueueWarnings = 0;
    uint64_t infoQueueMessages = 0;
    std::string corePath;
    std::string coreVersion;
    std::string sdkStatus;
};

bool RunD3D12DebugSmoke(const WarmerOptions& opts, const std::wstring& exeDir, D3DSmokeResult& out) noexcept;

// --emit-sample-rs: serializa la root signature canonica del sample
// MeshletRender (CBV(b0), RootConstants(b1,2), SRV(t0..t3)) y sus variantes
// gfx/compute con los 4 params emu space999. No crea device. Escribe
// <dir>\rs\<hash16>.{orig,gfx,compute}.bin y rellena outJson (linea JSON).
bool EmitSampleRootSignatures(const std::wstring& dir, std::string& outJson, std::string& err);

// Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): reescribe flags de un blob
// de root signature con D3D12CreateVersionedRootSignatureDeserializer +
// GetRootSignatureDescAtVersion(1.1) + D3D12SerializeVersionedRootSignature.
std::optional<std::vector<uint8_t>> RewriteRootSignatureFlags(
    const std::vector<uint8_t>& blob, const std::function<uint32_t(uint32_t)>& mapFlags, std::string& err);
// Normaliza un sidecar .gfx.bin con GfxRootSignatureFlags.
std::optional<std::vector<uint8_t>> NormalizeGfxRootSignatureBlob(const std::vector<uint8_t>& blob,
                                                                   std::string& err);

// Crea device oculto, root signatures (sidecars o minimas), compila los jobs en
// paralelo con `threads` hilos y ejecuta el commit de cache del driver con
// timeout. `artifacts` se indexa por PlannedJob::bundleIndex.
D3DWarmResult RunD3D12Warm(const WarmerOptions& opts, const std::wstring& registryPath,
                           const std::wstring& logDir, const std::wstring& cacheRoot, const std::wstring& exeDir,
                           const std::wstring& cwd, const std::vector<PlannedJob>& jobs,
                           const std::vector<BundleArtifacts>& artifacts, int threads);

}  // namespace mh::warmer
