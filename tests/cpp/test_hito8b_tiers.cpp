// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias Hito 8B: Tier-1 Packed Vertex Scratch (FP16) y
// Tier-0 Direct Pull-VS (elegibilidad, conversion, metadata y politicas).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../../shared/pso_cache.h"
#include "../../src/dxil/dxil_converter.h"
#include "../../src/dxil/llvm_ir.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/warmer/warmer_logic.h"

#ifdef MESH_HYBRID_TEST_WITH_DXIL
#include "../../src/dxil/dxc_com.h"
#endif

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito8b_tiers: %s\n", what);
        ++g_failures;
    }
}

const char* kMsTriLl =
    "target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"\n"
    "target triple = \"dxil-ms-dx\"\n"
    "%dx.types.Handle = type { i8* }\n"
    "define void @main() {\n"
    "  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)\n"
    "  call void @dx.op.setMeshOutputCounts(i32 168, i32 3, i32 1)\n"
    "  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 0, i32 1, i32 2)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float 1.000000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float 0.000000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float 0.000000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.000000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 0, float 0.500000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 1, float 0.250000e+00, i32 %tid)\n"
    "  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 2, float 0.750000e+00, i32 %tid)\n"
    "  ret void\n"
    "}\n"
    "declare i32 @dx.op.threadIdInGroup.i32(i32, i32) #0\n"
    "declare void @dx.op.setMeshOutputCounts(i32, i32, i32) #1\n"
    "declare void @dx.op.emitIndices(i32, i32, i32, i32, i32) #1\n"
    "declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32) #1\n"
    "attributes #0 = { nounwind readnone }\n"
    "attributes #1 = { nounwind }\n"
    "!dx.shaderModel = !{!0}\n"
    "!dx.entryPoints = !{!1}\n"
    "!0 = !{!\"ms\", i32 6, i32 5}\n"
    "!1 = !{void ()* @main, !\"main\", !2, null, !7}\n"
    "!2 = !{null, !3, null}\n"
    "!3 = !{!4, !5}\n"
    "!4 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !6, i8 4, i32 1, i8 4, i32 0, i8 0, null}\n"
    "!5 = !{i32 1, !\"NORMAL\", i8 9, i8 0, !6, i8 2, i32 1, i8 3, i32 1, i8 0, null}\n"
    "!6 = !{i32 0}\n"
    "!7 = !{i32 0, i64 0, i32 9, !8}\n"
    "!8 = !{!9, i32 3, i32 1, i32 2, i32 0}\n"
    "!9 = !{i32 32, i32 1, i32 1}\n";

std::string ReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

}  // namespace

int test_hito8b_tiers_main() {
    g_failures = 0;

    // 1. Env parsing (Tier-0 & Tier-1).
    using mh::emu::PackedAttrEnabledFromEnv;
    using mh::emu::Tier0Mode;
    using mh::emu::Tier0ModeFromEnv;
    Check(Tier0ModeFromEnv(nullptr) == Tier0Mode::kAuto, "tier0 default auto");
    Check(Tier0ModeFromEnv("") == Tier0Mode::kAuto, "tier0 empty auto");
    Check(Tier0ModeFromEnv("  Auto ") == Tier0Mode::kAuto, "tier0 trim auto");
    Check(Tier0ModeFromEnv("off") == Tier0Mode::kOff, "tier0 off");
    Check(Tier0ModeFromEnv("0") == Tier0Mode::kOff, "tier0 0");
    Check(Tier0ModeFromEnv("false") == Tier0Mode::kOff, "tier0 false");
    Check(Tier0ModeFromEnv("force") == Tier0Mode::kForce, "tier0 force");
    Check(Tier0ModeFromEnv("on") == Tier0Mode::kForce, "tier0 on");
    Check(Tier0ModeFromEnv("1") == Tier0Mode::kForce, "tier0 1");

    Check(PackedAttrEnabledFromEnv(nullptr), "packed_attr default on");
    Check(PackedAttrEnabledFromEnv(""), "packed_attr empty on");
    Check(PackedAttrEnabledFromEnv("auto"), "packed_attr auto on");
    Check(PackedAttrEnabledFromEnv("1"), "packed_attr 1 on");
    Check(!PackedAttrEnabledFromEnv("off"), "packed_attr off");
    Check(!PackedAttrEnabledFromEnv("0"), "packed_attr 0");
    Check(!PackedAttrEnabledFromEnv("false"), "packed_attr false");

    // 2. PsoStage::GfxTier0 (5) y JobStage::VsTier0 (5).
    using mh::pso_cache::IsValidStage;
    using mh::pso_cache::PsoStage;
    using mh::warmer::BundleSummary;
    using mh::warmer::IsGraphicsStage;
    using mh::warmer::JobStage;
    using mh::warmer::PlanBundleJobs;
    using mh::warmer::StageName;
    using mh::warmer::StageVariant;
    Check(static_cast<uint32_t>(PsoStage::GfxTier0) == 5u, "PsoStage::GfxTier0 == 5");
    Check(IsValidStage(5u) && !IsValidStage(6u), "IsValidStage allows 0..5 only");
    Check(static_cast<uint32_t>(JobStage::VsTier0) == 5u, "JobStage::VsTier0 == 5");
    Check(std::string(StageName(JobStage::VsTier0)) == "vs_tier0", "StageName VsTier0");
    Check(std::string(StageVariant(JobStage::VsTier0)) == "tier0", "StageVariant VsTier0");
    Check(IsGraphicsStage(JobStage::VsTier0), "VsTier0 is graphics stage");

    BundleSummary bs{};
    bs.valid = true;
    bs.fastAvailable = true;
    bs.fastCsSize = 100u;
    bs.fastVsSize = 100u;
    bs.fallbackAvailable = true;
    bs.fallbackCsSize = 100u;
    bs.fallbackVsSize = 100u;
    bs.asCsSize = 100u;
    bs.tier0VsSize = 100u;
    const auto jobs = PlanBundleJobs(bs, 0);
    Check(jobs.size() == 6u, "PlanBundleJobs emits all 6 stages including VsTier0");

    // 3. Flags PACKED_ATTR (0x200) y helpers MetaFile Tier-0.
    Check(mh::dxil::kVariantFlagPackedAttr == (1u << 9), "kVariantFlagPackedAttr == 1<<9");
    Check(mh::dxil::kKnownVariantFlagsMask == 0x3FFu, "kKnownVariantFlagsMask == 0x3FF");
    mh::dxil::MetaFile mf{};
    mf.dxil_as_hash = 0ull;
    mh::dxil::SetTier0VsMeta(mf, 1234u, 0xABCD1234u);
    const auto t0m = mh::dxil::Tier0VsMeta(mf);
    Check(t0m.has_value() && t0m->first == 1234u && t0m->second == 0xABCD1234u, "Set/Get Tier0VsMeta");
    mf.dxil_as_hash = 1ull;
    Check(!mh::dxil::Tier0VsMeta(mf).has_value(), "Tier0VsMeta ignores AS bundle");

    // 4. IsCompressibleAttr y PlanLayoutPacked.
    using mh::dxil::ir::IsCompressibleAttr;
    using mh::dxil::ir::PlanLayoutPacked;
    using mh::dxil::ir::SigElem;
    SigElem pos{};
    pos.id = 0; pos.name = "SV_Position"; pos.comp = 9; pos.interp = 4; pos.rows = 1; pos.cols = 4; pos.sem_idx = {0};
    SigElem norm{};
    norm.id = 1; norm.name = "NORMAL"; norm.comp = 9; norm.interp = 2; norm.rows = 1; norm.cols = 3; norm.sem_idx = {0};
    SigElem uv{};
    uv.id = 2; uv.name = "TEXCOORD"; uv.comp = 9; uv.interp = 2; uv.rows = 1; uv.cols = 2; uv.sem_idx = {0};
    SigElem flat{};
    flat.id = 3; flat.name = "COLOR"; flat.comp = 9; flat.interp = 1; flat.rows = 1; flat.cols = 4; flat.sem_idx = {0};
    Check(!IsCompressibleAttr(pos), "SV_Position never compressible");
    Check(IsCompressibleAttr(norm), "interpolated f32 NORMAL compressible");
    Check(IsCompressibleAttr(uv), "interpolated f32 TEXCOORD compressible");
    Check(!IsCompressibleAttr(flat), "nointerpolation never compressible");
    std::vector<SigElem> outs = {pos, norm, uv};
    std::vector<SigElem> psIn = {pos, norm, uv};
    auto [playout, pstride] = PlanLayoutPacked(outs, &psIn);
    Check(playout.at(0) == 0, "SV_Position stays at offset 0");
    // SV_Position (16B) + NORMAL (3*2=6B) + TEXCOORD (2*2=4B) = 26 -> align4 = 28 B.
    Check(pstride == 28, "PlanLayoutPacked packs 16 + 6 + 4 -> 28 B");

    // 5. Elegibilidad y conversion Tier-0 Direct Pull-VS sobre IR sintetico.
    using mh::dxil::ir::AnalyzePullVsEligibility;
    using mh::dxil::ir::ConvertMsToPullVs;
    const auto elig = AnalyzePullVsEligibility(kMsTriLl);
    Check(elig.eligible && elig.max_verts == 3 && elig.max_prims == 1 && elig.nthreads == 32,
          "synthetic MS_TRI eligible for Tier-0");
    Check(!AnalyzePullVsEligibility(ReplaceOnce(kMsTriLl, "!\"ms\"", "!\"as\"")).eligible,
          "rejects non-MS shader");
    Check(!AnalyzePullVsEligibility(ReplaceOnce(kMsTriLl, "SV_Position", "MY_POS")).eligible,
          "rejects missing SV_Position");
    Check(!AnalyzePullVsEligibility(ReplaceOnce(kMsTriLl, "i32 2, i32 0", "i32 1, i32 0")).eligible,
          "rejects LINE topology");
    Check(!AnalyzePullVsEligibility(
               ReplaceOnce(kMsTriLl, "ret void",
                           "call void @dx.op.barrier(i32 80, i32 1)\n  ret void"))
               .eligible,
          "rejects barrier op");
    Check(!AnalyzePullVsEligibility(
               ReplaceOnce(kMsTriLl, "emitIndices(i32 169, i32 %tid,",
                           "emitIndices(i32 169, i32 0,"))
               .eligible,
          "rejects emitIndices not indexed by thread id");

    const auto pvsSan = ConvertMsToPullVs(kMsTriLl, true);
    Check(pvsSan.nan_sanitized, "ConvertMsToPullVs sanitize=true marks nan_sanitized");
    Check(pvsSan.ll.find("!\"vs\"") != std::string::npos, "Pull-VS shader model is vs");
    Check(pvsSan.ll.find("emu.invalid:") != std::string::npos, "Pull-VS has emu.invalid block");
    Check(pvsSan.ll.find("2143289344") != std::string::npos, "Pull-VS emits NaN sentinel");
    Check(pvsSan.ll.find("@dx.op.cbufferLoadLegacy.i32") == std::string::npos,
          "Pull-VS omits unused group bounds CBV load");
    const auto pvsUnsan = ConvertMsToPullVs(kMsTriLl, false);
    Check(!pvsUnsan.nan_sanitized, "ConvertMsToPullVs sanitize=false skips sanitization");

    // 6. Tier-1 ConvertMs(packed_attr=true) y fallback automatico cuando no hay compresibles.
    const auto fbPacked = mh::dxil::ir::ConvertMs(kMsTriLl, &psIn, false, 0, true, false, 4, false, 0, true);
    Check(fbPacked.meta.packed_attr, "ConvertMs packed_attr=true activates on NORMAL");
    Check(fbPacked.meta.vertex_bytes == 24, "ConvertMs packed_attr packs 32 -> 24 B");
    Check(fbPacked.ll.find("@dx.op.legacyF32ToF16") != std::string::npos,
          "ConvertMs packed_attr emits legacyF32ToF16");
    Check(fbPacked.ll.find("@dx.op.rawBufferStore.i16") != std::string::npos,
          "ConvertMs packed_attr emits rawBufferStore.i16");
    const std::string vsHlsl = mh::dxil::ir::GenVs(fbPacked.meta, fbPacked.outputs, &psIn);
    Check(vsHlsl.find("f16tof32") != std::string::npos, "GenVs packed emits f16tof32");

    std::vector<SigElem> posOnly = {pos};
    const auto fbNoComp = mh::dxil::ir::ConvertMs(kMsTriLl, &posOnly, false, 0, true, false, 4, false, 0, true);
    Check(!fbNoComp.meta.packed_attr, "ConvertMs packed_attr falls back when no compressible attr");

#ifdef MESH_HYBRID_TEST_WITH_DXIL
    // 7. Validacion DXC/IDxcValidator de VariantMeta con PACKED_ATTR.
    {
        mh::dxil::VariantMeta vm{};
        vm.max_verts = 64u;
        vm.max_prims = 126u;
        vm.vertex_bytes = 0u;
        vm.index_size = 2u;
        vm.flags = mh::dxil::kVariantFlagAvailable | mh::dxil::kVariantFlagIndexOnly |
                   mh::dxil::kVariantFlagIndexR16 | mh::dxil::kVariantFlagPackedAttr;
        std::string verr;
        Check(!mh::dxil::ValidateVariantMetaForTest(vm, true, &verr),
              "ValidateVariantMetaForTest rejects PACKED_ATTR on FAST");
    }
#endif

    // 8. ValidateFallbackVariant acepta PACKED_ATTR (0x200).
    {
        mh::emu::FallbackCheckInput fb{};
        fb.convertOk = true;
        fb.metaMagic = mh::dxil::kMetaMagic;
        fb.metaVersion = mh::dxil::kMetaVersion;
        fb.metaHeaderSize = mh::dxil::kMetaHeaderSize;
        fb.metaConvertAbi = mh::registry::kConvertAbiCurrent;
        fb.convertAbiCurrent = mh::registry::kConvertAbiCurrent;
        fb.metaLayoutHash = 0x5678ull;
        fb.computedLayoutHash = 0x5678ull;
        fb.fallbackAvailable = true;
        fb.fallbackFlags = mh::dxil::kVariantFlagAvailable | mh::dxil::kVariantFlagNanSanitized |
                           mh::dxil::kVariantFlagPackedAttr;
        fb.fallbackMaxVerts = 64u;
        fb.fallbackMaxPrims = 126u;
        fb.fallbackVertexBytes = 36u;
        const uint64_t idxPerGroup = 126ull * 12ull;
        const uint64_t vtxPerGroup = 64ull * 36ull;
        uint64_t maxG = mh::dxil::kScratchCap / (idxPerGroup + vtxPerGroup);
        uint64_t idxReg = (maxG * idxPerGroup + 255ull) & ~255ull;
        while (maxG > 0 && idxReg + maxG * vtxPerGroup > mh::dxil::kScratchCap) --maxG;
        fb.fallbackMaxGroups = static_cast<uint32_t>(maxG);
        fb.fallbackIdxRegion = static_cast<uint32_t>(idxReg);
        fb.fallbackNumThreadsX = 128u;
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
        Check(mh::emu::ValidateFallbackVariant(fb) == mh::emu::FastReject::kNone,
              "ValidateFallbackVariant accepts PACKED_ATTR");
    }

    if (g_failures == 0) {
        std::printf("test_hito8b_tiers: OK\n");
    }
    return g_failures;
}
