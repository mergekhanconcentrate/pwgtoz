// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias Hito 7 Fase 3: soporte de Amplification Shaders (AS + MS),
// topologia LINE (raw 1 -> contrato 2), PsoStage::AsCs / JobStage::AsCs y
// campos reserved[0..2] de MetaFile (sin cambiar el layout ABI 11).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../../shared/pso_cache.h"
#include "../../src/dxil/dxil_converter.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/ms_meta.h"
#include "../../src/warmer/warmer_logic.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito7_as: %s\n", what);
        ++g_failures;
    }
}

using mh::dxil::IsLineMsTopology;
using mh::dxil::IsLineOutputTopology;
using mh::dxil::IsSupportedMsTopology;
using mh::dxil::IsSupportedOutputTopology;
using mh::dxil::IsTriangleMsTopology;
using mh::dxil::IsTriangleOutputTopology;
using mh::emu::FastReject;
using mh::emu::FallbackCheckInput;
using mh::emu::ValidateFallbackVariant;
using mh::pso_cache::IsValidStage;
using mh::pso_cache::PsoStage;
using mh::warmer::BundleSummary;
using mh::warmer::IsGraphicsStage;
using mh::warmer::JobStage;
using mh::warmer::PlanBundleJobs;
using mh::warmer::StageName;
using mh::warmer::StageVariant;

const char* kLineMsFixture =
    "; Function Attrs: nounwind\n"
    "define void @main() {\n"
    "  ret void\n"
    "}\n"
    "!dx.shaderModel = !{!3}\n"
    "!dx.entryPoints = !{!5}\n"
    "!3 = !{!\"ms\", i32 6, i32 5}\n"
    "!5 = !{void ()* @main, !\"main\", !6, null, !13}\n"
    "!6 = !{null, !7, null}\n"
    "!7 = !{!8}\n"
    "!8 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}\n"
    "!9 = !{i32 0}\n"
    "!10 = !{i32 3, i32 1}\n"
    "!13 = !{i32 0, i64 0, i32 9, !14}\n"
    "!14 = !{!15, i32 8, i32 12, i32 1, i32 0}\n"
    "!15 = !{i32 32, i32 1, i32 1}\n";

}  // namespace

int test_hito7_as_main() {
    g_failures = 0;

    // 1. Helpers de topologia y constantes de scratch AS.
    Check(IsTriangleOutputTopology(3u), "output topo 3 es triangle");
    Check(!IsTriangleOutputTopology(2u), "output topo 2 no es triangle");
    Check(IsLineOutputTopology(2u), "output topo 2 es line");
    Check(IsSupportedOutputTopology(2u) && IsSupportedOutputTopology(3u), "output topo 2 y 3 soportadas");
    Check(!IsSupportedOutputTopology(0u) && !IsSupportedOutputTopology(1u) && !IsSupportedOutputTopology(4u),
          "output topo desconocida rechazada");
    Check(IsTriangleMsTopology(2) && !IsLineMsTopology(2), "ms raw 2 es triangle");
    Check(IsLineMsTopology(1) && !IsTriangleMsTopology(1), "ms raw 1 es line");
    Check(IsSupportedMsTopology(1) && IsSupportedMsTopology(2) && !IsSupportedMsTopology(0),
          "ms raw 1 y 2 soportadas");
    Check(mh::dxil::kAsHeaderOffset == mh::dxil::kTrashOffset + mh::dxil::kTrashRegionBytes,
          "kAsHeaderOffset contiguo tras trash");
    Check(mh::dxil::kScratchTotal == mh::dxil::kAsPayloadPoolOffset + mh::dxil::kAsPayloadPoolBytes,
          "kScratchTotal incluye payload pool");
    Check(mh::dxil::kMetaHeaderSize == 208u && sizeof(mh::dxil::MetaFile) == 208u,
          "MetaFile mantiene 208 B sin romper ABI 11");

    // 2. ParseMsDisassembly acepta topologia LINE (raw 1 -> outputTopology 2).
    mh::emu::MsMeta meta;
    Check(mh::emu::ParseMsDisassembly(kLineMsFixture, meta), "ParseMsDisassembly acepta LINE");
    Check(meta.outputTopology == 2u, "LINE mapea a outputTopology == 2");
    Check(meta.shaderMaxVerts == 8u && meta.shaderMaxPrims == 12u, "LINE maxVerts/maxPrims correctos");
    Check(meta.numthreadsX == 32u && meta.numthreadsY == 1u && meta.numthreadsZ == 1u,
          "LINE numthreads correctos");

    // 3. ValidateFallbackVariant acepta AMPLIFICATION (0x10) y LINE (2) con 8 B/prim.
    FallbackCheckInput fb{};
    fb.convertOk = true;
    fb.metaMagic = mh::dxil::kMetaMagic;
    fb.metaVersion = mh::dxil::kMetaVersion;
    fb.metaHeaderSize = mh::dxil::kMetaHeaderSize;
    fb.metaConvertAbi = mh::registry::kConvertAbiCurrent;
    fb.convertAbiCurrent = mh::registry::kConvertAbiCurrent;
    fb.metaLayoutHash = 0x1234ull;
    fb.computedLayoutHash = 0x1234ull;
    fb.fallbackAvailable = true;
    fb.fallbackFlags = mh::dxil::kVariantFlagAvailable | mh::dxil::kVariantFlagNanSanitized |
                       mh::dxil::kVariantFlagAmplification;
    fb.fallbackMaxVerts = 8u;
    fb.fallbackMaxPrims = 12u;
    fb.fallbackVertexBytes = 16u;
    const uint64_t idxPerGroupLine = 12ull * 8ull;  // 96 B/grupo
    const uint64_t vtxPerGroupLine = 8ull * 16ull;  // 128 B/grupo
    const uint64_t cap = mh::dxil::kScratchCap;
    uint64_t maxG = cap / (idxPerGroupLine + vtxPerGroupLine);
    uint64_t idxReg = (maxG * idxPerGroupLine + 255ull) & ~255ull;
    while (maxG > 0 && idxReg + maxG * vtxPerGroupLine > cap) --maxG;
    fb.fallbackMaxGroups = static_cast<uint32_t>(maxG);
    fb.fallbackIdxRegion = static_cast<uint32_t>(idxReg);
    fb.fallbackNumThreadsX = 32u;
    fb.fallbackNumThreadsY = 1u;
    fb.fallbackNumThreadsZ = 1u;
    fb.fallbackCsSize = 100u;
    fb.fallbackVsSize = 200u;
    fb.actualCsSize = 100u;
    fb.actualVsSize = 200u;
    fb.fallbackIndexSize = 4u;
    fb.fallbackDrawArgsOffset = mh::dxil::kDrawArgsOffset;
    fb.fallbackTrashOffset = mh::dxil::kTrashOffset;
    fb.scratchCap = mh::dxil::kScratchCap;
    fb.metaParsed = true;
    fb.parsedMaxVerts = 8u;
    fb.parsedMaxPrims = 12u;
    fb.parsedNumThreadsX = 32u;
    fb.parsedNumThreadsY = 1u;
    fb.parsedNumThreadsZ = 1u;
    fb.parsedOutputTopology = 2u;  // LINE
    Check(ValidateFallbackVariant(fb) == FastReject::kNone, "ValidateFallbackVariant acepta AS+LINE");

    // 4. PsoStage::AsCs (4) y JobStage::AsCs (4) en cache y warmer.
    Check(static_cast<uint32_t>(PsoStage::AsCs) == 4u, "PsoStage::AsCs == 4");
    Check(IsValidStage(4u) && IsValidStage(5u) && !IsValidStage(6u),
          "IsValidStage(4..5)=true, IsValidStage(6)=false");
    Check(std::string(StageName(JobStage::AsCs)) == "as_cs", "StageName(AsCs) == as_cs");
    Check(std::string(StageVariant(JobStage::AsCs)) == "fallback", "StageVariant(AsCs) == fallback");
    Check(!IsGraphicsStage(JobStage::AsCs), "AsCs no es graphics stage");

    BundleSummary bs{};
    bs.valid = true;
    bs.layoutHash = 0xCAFEull;
    bs.fallbackAvailable = true;
    bs.fallbackCsSize = 100u;
    bs.fallbackVsSize = 200u;
    bs.asCsSize = 300u;
    const auto jobs = PlanBundleJobs(bs, 0);
    Check(jobs.size() == 3u, "PlanBundleJobs incluye cs_fallback, as_cs, vs_fallback");
    bool sawAs = false;
    for (const auto& j : jobs) {
        if (j.stage == JobStage::AsCs) sawAs = true;
    }
    Check(sawAs, "PlanBundleJobs emitio job AsCs");

    // 5. Roundtrip de PsoCache con stage AsCs (4).
    const auto tmp = std::filesystem::temp_directory_path() / L"mh_hito7_as_pso_cache.bin";
    mh::pso_cache::PsoCacheEntry e{};
    e.layout_hash = 0xCAFEull;
    e.bundle_crc32 = 0x11223344u;
    e.stage = static_cast<uint32_t>(PsoStage::AsCs);
    e.aux_hash = 0ull;
    e.blob = {0xAA, 0xBB, 0xCC, 0xDD};
    std::string err;
    Check(mh::pso_cache::SavePsoCache(tmp.wstring(), 11ull, 22ull, {e}, &err), "SavePsoCache AsCs OK");
    uint64_t luid = 0, drv = 0;
    std::vector<mh::pso_cache::PsoCacheEntry> loaded;
    Check(mh::pso_cache::LoadPsoCache(tmp.wstring(), luid, drv, loaded, &err) && loaded.size() == 1u &&
              loaded[0].stage == 4u && loaded[0].blob == e.blob,
          "LoadPsoCache AsCs roundtrip OK");
    std::error_code ec;
    std::filesystem::remove(tmp, ec);

    if (g_failures == 0) {
        std::printf("test_hito7_as: OK\n");
    }
    return g_failures;
}
