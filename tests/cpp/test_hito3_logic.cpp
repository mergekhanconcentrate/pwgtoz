// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Pruebas Hito 3 (logica pura del proxy):
//  - parseo de metadata MS desde desensamblado DXIL (fixture sintetico)
//  - SFI0 native16 + SHA-256[:8] LE
//  - clave O(1) de dispatch (patron de bindings)
//  - validacion exacta FAST vs FALLBACK y seleccion
//  - chunking MeshEmu v10
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/ms_meta.h"
#include "../../src/proxy/sha256.h"
#include "mesh_registry.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito3: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::emu;

const char* kMsFixture =
    "; Function Attrs: nounwind\n"
    "define void @main() {\n"
    "  ret void\n"
    "}\n"
    "!dx.shaderModel = !{!3}\n"
    "!dx.entryPoints = !{!5}\n"
    "!3 = !{!\"ms\", i32 6, i32 6}\n"
    "!5 = !{void ()* @main, !\"main\", !6, null, !13}\n"
    "!6 = !{null, !7, null}\n"
    "!7 = !{!8, !11}\n"
    "!8 = !{i32 0, !\"SV_Position\", i8 9, i8 3, !9, i8 4, i32 1, i8 4, i32 0, i8 0, !10}\n"
    "!9 = !{i32 0}\n"
    "!10 = !{i32 3, i32 15}\n"
    "!11 = !{i32 1, !\"NORMAL\", i8 9, i8 0, !9, i8 2, i32 1, i8 3, i32 1, i8 0, !12}\n"
    "!12 = !{i32 3, i32 7}\n"
    "!13 = !{i32 9, !14}\n"
    "!14 = !{!15, i32 64, i32 126, i32 2, i32 0}\n"
    "!15 = !{i32 128, i32 1, i32 1}\n";

void TestMsMeta() {
    MsMeta m;
    Check(ParseMsDisassembly(kMsFixture, m), "parsea fixture MS");
    Check(m.parsed && m.numthreadsX == 128 && m.numthreadsY == 1 && m.numthreadsZ == 1, "numthreads 128/1/1");
    Check(m.shaderMaxVerts == 64 && m.shaderMaxPrims == 126, "max verts/prims 64/126");
    Check(m.outputTopology == 3, "topology DXIL 2 -> registry 3");
    Check(!m.needsLower16, "fixture sin tipos 16-bit -> needsLower16 false");

    // M9: half/i16 reales en el IR cuentan; cadenas/metadatos/comentarios no.
    {
        MsMeta h;
        const std::string fixture = kMsFixture;
        std::string withHalf = fixture + "define half @f(half %x) { ret half %x }\n";
        Check(ParseMsDisassembly(withHalf, h) && h.needsLower16, "half en IR -> needsLower16 true");
        std::string onlyMeta = fixture + "!20 = !{!\"half\"} ; half en comentario\n";
        Check(ParseMsDisassembly(onlyMeta, h) && !h.needsLower16, "half solo en metadato/comentario -> false");
        std::string flag20 = kMsFixture;
        const std::string oldProps = "!13 = !{i32 9, !14}";
        const size_t p13 = flag20.find(oldProps);
        if (p13 != std::string::npos) flag20.replace(p13, oldProps.size(), "!13 = !{i32 0, i64 32, i32 9, !14}");
        Check(ParseMsDisassembly(flag20, h) && h.needsLower16, "shader flag 0x20 -> needsLower16 true");
    }

    MsMeta bad;
    std::string notMs = kMsFixture;
    const size_t p = notMs.find("!\"ms\"");
    notMs.replace(p, 5, "!\"ps\"");
    Check(!ParseMsDisassembly(notMs, bad), "rechaza shader no-ms");
    std::string badTopo = kMsFixture;
    badTopo.replace(badTopo.find("i32 2, i32 0"), 14, "i32 1, i32 0");
    Check(!ParseMsDisassembly(badTopo, bad), "rechaza topologia no triangulo");
    std::string badThreads = kMsFixture;
    badThreads.replace(badThreads.find("i32 128, i32 1, i32 1"), 23, "i32 2048, i32 1, i32 1");
    Check(!ParseMsDisassembly(badThreads, bad), "rechaza numthreads > 1024");
    Check(!ParseMsDisassembly("", bad), "rechaza texto vacio");

    // SFI0 native16: contenedor DXBC minimo con 1 parte SFI0.
    uint8_t buf[128] = {};
    std::memcpy(buf, "DXBC", 4);
    const uint32_t parts = 1;
    std::memcpy(buf + 28, &parts, 4);
    const uint32_t off = 64;
    std::memcpy(buf + 32, &off, 4);
    std::memcpy(buf + 64, "SFI0", 4);
    uint64_t flags = 0;
    std::memcpy(buf + 64 + 8, &flags, 8);
    Check(!ShaderNeedsNative16(buf, sizeof buf), "SFI0 flags 0 -> no native16");
    flags = 0x40000ull;
    std::memcpy(buf + 64 + 8, &flags, 8);
    Check(ShaderNeedsNative16(buf, sizeof buf), "SFI0 0x40000 -> native16");
    flags = 0x40001ull;
    std::memcpy(buf + 64 + 8, &flags, 8);
    Check(ShaderNeedsNative16(buf, sizeof buf), "SFI0 0x40001 -> native16");
    Check(!ShaderNeedsNative16(nullptr, 100), "ShaderNeedsNative16 null");
    uint8_t junk[40] = {};
    Check(!ShaderNeedsNative16(junk, sizeof junk), "ShaderNeedsNative16 no DXBC");
}

void TestHashAndKey() {
    const uint64_t h8 = mh::Sha256First8Le("abc", 3);
    Check(h8 == 0xeacf018fbf1678baull, "Sha256First8Le(abc)");

    DispatchPattern p;
    p.args.push_back({0, DispatchArgPattern::kCbv, 0x1000, 0});
    p.args.push_back({2, DispatchArgPattern::kSrv, 0x2000, 0});
    p.args.push_back({1, DispatchArgPattern::kConsts, 0, 2});
    p.hasIb = true;
    p.ibLocation = 0x3000;
    p.ibSize = 1024;
    p.ibFormat = 42;
    p.vbs.push_back({0, 0x4000, 512, 24});
    p.vbs.push_back({1, 0x5000, 256, 16});

    const uint64_t hp = HashDispatchPattern(p);
    const uint64_t k = MakeDispatchKey(0x1111, 0x2222, p);
    Check(k == mh::registry::Mix64(0x1111ull ^ 0x2222ull ^ hp), "MakeDispatchKey = mix64(root^ms^pattern)");
    Check(MakeDispatchKey(0x1111, 0x2222, p) == k, "clave estable");
    Check(MakeDispatchKey(0x1112, 0x2222, p) != k, "root_sig_hash cambia clave");
    Check(MakeDispatchKey(0x1111, 0x2223, p) != k, "pso_ms_hash cambia clave");

    DispatchPattern p2 = p;
    p2.args[0].value = 0x1008;
    Check(HashDispatchPattern(p2) != hp, "VA de root arg cambia patron");
    DispatchPattern p3 = p;
    p3.ibSize = 2048;
    Check(HashDispatchPattern(p3) != hp, "tamano IB cambia patron");
    DispatchPattern p4 = p;
    p4.vbs[1].location = 0x5008;
    Check(HashDispatchPattern(p4) != hp, "VA VB cambia patron");
    DispatchPattern p5 = p;
    p5.vbs[0].stride = 32;
    Check(HashDispatchPattern(p5) != hp, "stride VB cambia patron");
    DispatchPattern p6 = p;
    p6.args.pop_back();
    Check(HashDispatchPattern(p6) != hp, "num root args cambia patron");
    DispatchPattern p7 = p;
    std::swap(p7.vbs[0], p7.vbs[1]);
    // Emu entrega vbs ordenados por slot; el orden canonico es parte del contrato.
    Check(HashDispatchPattern(p7) != hp, "orden de VBs es parte del patron canonico");
    // M8: el hash de root constants forma parte del patron.
    DispatchPattern p8 = p;
    p8.args[2].constHash = 0x123456789abcdef0ull;
    Check(HashDispatchPattern(p8) != hp, "constHash de root constants cambia patron");
}

FastCheckInput MakeValidFast() {
    FastCheckInput f;
    f.resolveFound = true;
    f.resolveUseFastPath = true;
    f.resolveRejected = false;
    f.resolveEffectiveClassification = static_cast<uint32_t>(mh::registry::MregClassification::STATIC_FAST_PATH);
    f.entryPresent = true;
    f.entryClassification = static_cast<uint32_t>(mh::registry::MregClassification::STATIC_FAST_PATH);
    f.entryFlags = static_cast<uint32_t>(mh::registry::MregFlags::INDEX_ONLY_FASTPATH) |
                   static_cast<uint32_t>(mh::registry::MregFlags::ASSET_VERIFIED);
    f.entryConvertAbi = 11;
    f.entryMeshGroupId = 0x1234567890abcdefull;
    f.entryLayoutHash = 0xaaaa;
    f.entryMsHash = 0x1111;
    f.entryPsHash = 0x2222;
    f.entryAsHash = 0;
    f.entryRootSigHash = 0x3333;
    f.entryVertexStride = 0;
    f.entryArtifactCrc32 = 0xdeadbeef;
    f.entryMaxVerts = 64;
    f.entryMaxPrims = 126;
    f.entryNumThreadsX = 128;
    f.entryNumThreadsY = 1;
    f.entryNumThreadsZ = 1;
    f.entryOutputTopology = 3;
    f.convertOk = true;
    f.streamHasAs = false;
    f.convertAbiCurrent = 11;
    f.convertAbi = 11;
    f.computedLayoutHash = 0xaaaa;
    f.computedMsHash = 0x1111;
    f.computedPsHash = 0x2222;
    f.computedAsHash = 0;
    f.computedRootSigHash = 0x3333;
    f.metaParsed = true;
    f.parsedNumThreadsX = 128;
    f.parsedNumThreadsY = 1;
    f.parsedNumThreadsZ = 1;
    f.parsedMaxVerts = 64;
    f.parsedMaxPrims = 126;
    f.parsedOutputTopology = 3;
    f.metaMagic = 0x544D484D;
    f.metaVersion = 1;
    f.metaHeaderSize = 208;
    f.metaConvertAbi = 11;
    f.metaLayoutHash = 0xaaaa;
    f.metaBundleCrc32 = 0xdeadbeef;
    f.artifactCrc32 = 0xdeadbeef;
    f.fastAvailable = true;
    f.fastIndexOnly = true;
    f.fastMaxVerts = 64;
    f.fastMaxPrims = 126;
    f.fastVertexBytes = 0;
    f.fastMaxGroups = 1000;
    f.fastIdxRegion = 1000 * 126 * 12;
    f.fastNumThreadsX = 128;
    f.fastNumThreadsY = 1;
    f.fastNumThreadsZ = 1;
    f.fastCsSize = 100;
    f.fastVsSize = 200;
    f.actualCsSize = 100;
    f.actualVsSize = 200;
    // Hito 5B (ABI 11): FAST legacy non-compacted R32 por defecto.
    f.fastIndexSize = 4;
    f.fastIndexR16 = false;
    f.fastCompacted = false;
    f.fastDrawArgsOffset = 256u << 20;
    f.fastTrashOffset = (256u << 20) + (64u * 1024u);
    return f;
}

void TestFastFallbackValidation() {
    {
        const FastCheckInput f = MakeValidFast();
        Check(ValidateFastVariant(f) == FastReject::kNone, "FAST valido pasa");
    }
    auto expectReject = [](FastCheckInput f, FastReject want, const char* what) {
        const FastReject r = ValidateFastVariant(f);
        if (r != want) {
            std::fprintf(stderr, "FAIL hito3: %s (got %s want %s)\n", what, FastRejectName(r),
                         FastRejectName(want));
            ++g_failures;
        }
    };
    { FastCheckInput f = MakeValidFast(); f.resolveFound = false; expectReject(f, FastReject::kResolveNotFound, "not found"); }
    { FastCheckInput f = MakeValidFast(); f.resolveUseFastPath = false; expectReject(f, FastReject::kResolveNotFastPath, "no useFastPath"); }
    { FastCheckInput f = MakeValidFast(); f.resolveRejected = true; expectReject(f, FastReject::kResolveRejected, "rejected"); }
    { FastCheckInput f = MakeValidFast(); f.entryClassification = 2; expectReject(f, FastReject::kClassificationNotFast, "classification"); }
    { FastCheckInput f = MakeValidFast(); f.entryMeshGroupId = 0; expectReject(f, FastReject::kResolveNotFastPath, "mgid 0"); }
    { FastCheckInput f = MakeValidFast();
      f.entryFlags |= static_cast<uint32_t>(mh::registry::MregFlags::SKINNING);
      expectReject(f, FastReject::kFlagsFallbackRequired, "flags fallback"); }
    { FastCheckInput f = MakeValidFast(); f.entryFlags |= 1u << 20; expectReject(f, FastReject::kFlagsFallbackRequired, "flag desconocido"); }
    // Hito 6 (Objetivo 2): defensa en profundidad NanFreeFast solo con asset verificado.
    {
        FastCheckInput f = MakeValidFast();
        f.fastNanFreeFast = true;
        f.trustAssetFinite = false;
        expectReject(f, FastReject::kNanFreeFastNotTrusted, "NanFreeFast sin trust_asset_finite rechazado");
    }
    {
        FastCheckInput f = MakeValidFast();
        f.fastFlags = (1u << 0) | (1u << 1) | (1u << 6);  // AVAILABLE|INDEX_ONLY|NAN_FREE_FAST
        f.fastNanFreeFast = false;
        expectReject(f, FastReject::kNanFreeFastNotTrusted, "bit crudo NanFreeFast sin trust rechazado");
    }
    {
        FastCheckInput f = MakeValidFast();
        f.fastNanFreeFast = true;
        f.fastFlags = (1u << 0) | (1u << 1) | (1u << 6);
        f.trustAssetFinite = true;
        Check(ValidateFastVariant(f) == FastReject::kNone, "NanFreeFast con trust_asset_finite verificado pasa");
    }
    { FastCheckInput f = MakeValidFast(); f.streamHasAs = true; expectReject(f, FastReject::kAsPresent, "AS stream"); }
    { FastCheckInput f = MakeValidFast(); f.entryAsHash = 0x9; expectReject(f, FastReject::kAsPresent, "AS entry"); }
    { FastCheckInput f = MakeValidFast(); f.entryConvertAbi = 9; expectReject(f, FastReject::kEntryConvertAbiMismatch, "entry abi"); }
    { FastCheckInput f = MakeValidFast(); f.metaConvertAbi = 9; expectReject(f, FastReject::kConvertAbiMismatch, "meta abi"); }
    { FastCheckInput f = MakeValidFast(); f.entryOutputTopology = 2; expectReject(f, FastReject::kOutputTopologyNotTriangle, "entry topo"); }
    { FastCheckInput f = MakeValidFast(); f.entryArtifactCrc32 = 0; expectReject(f, FastReject::kArtifactMissing, "artifact 0"); }
    { FastCheckInput f = MakeValidFast(); f.convertOk = false; expectReject(f, FastReject::kConvertNotOk, "convert fail"); }
    { FastCheckInput f = MakeValidFast(); f.artifactCrc32 = 0x1; expectReject(f, FastReject::kArtifactCrcMismatch, "crc mismatch"); }
    { FastCheckInput f = MakeValidFast(); f.metaBundleCrc32 = 0x1; expectReject(f, FastReject::kArtifactCrcMismatch, "bundle crc mismatch"); }
    { FastCheckInput f = MakeValidFast(); f.metaMagic = 0; expectReject(f, FastReject::kMetaAbiMismatch, "meta magic"); }
    { FastCheckInput f = MakeValidFast(); f.metaLayoutHash = 0xbbbb; expectReject(f, FastReject::kMetaLayoutHashMismatch, "meta layout"); }
    { FastCheckInput f = MakeValidFast(); f.fastAvailable = false; expectReject(f, FastReject::kFastNotAvailable, "fast unavailable"); }
    { FastCheckInput f = MakeValidFast(); f.fastIndexOnly = false; expectReject(f, FastReject::kFastNotIndexOnly, "fast not index_only"); }
    { FastCheckInput f = MakeValidFast(); f.fastMaxVerts = 32; expectReject(f, FastReject::kEntryVertsMismatch, "fast verts"); }
    { FastCheckInput f = MakeValidFast(); f.fastMaxPrims = 64; expectReject(f, FastReject::kEntryPrimsMismatch, "fast prims"); }
    { FastCheckInput f = MakeValidFast(); f.fastVertexBytes = 32; expectReject(f, FastReject::kMetaVertexBytesMismatch, "fast vertex bytes"); }
    { FastCheckInput f = MakeValidFast(); f.entryVertexStride = 24; expectReject(f, FastReject::kMetaVertexBytesMismatch, "entry vertex stride"); }
    { FastCheckInput f = MakeValidFast(); f.computedMsHash = 0x9999; expectReject(f, FastReject::kHashesMismatch, "ms hash"); }
    { FastCheckInput f = MakeValidFast(); f.parsedMaxVerts = 32; expectReject(f, FastReject::kParsedMetaMismatch, "parsed metadata"); }
    { FastCheckInput f = MakeValidFast(); f.actualCsSize = 99; expectReject(f, FastReject::kVariantSizeMismatch, "cs size"); }

    // La metadata parseada no invalida el peso de la entrada si difiere: en FAST si falla.
    {
        FastCheckInput f = MakeValidFast();
        f.parsedMaxPrims = 64;
        Check(ValidateFastVariant(f) != FastReject::kNone, "FAST rechaza metadata parseada distinta");
    }
    // B3: el bit INDEX_ONLY_FASTPATH/ASSET_VERIFIED en la entrada no es
    // obligatorio (solo lo es en VariantMeta.fast); flags=0 es valido en FAST.
    {
        FastCheckInput f = MakeValidFast();
        f.entryFlags = 0;
        Check(ValidateFastVariant(f) == FastReject::kNone, "FAST no exige INDEX_ONLY_FASTPATH en la entrada");
    }

    // FALLBACK valido.
    FallbackCheckInput fb;
    fb.convertOk = true;
    fb.metaMagic = 0x544D484D;
    fb.metaVersion = 1;
    fb.metaHeaderSize = 208;
    fb.metaConvertAbi = 11;
    fb.convertAbiCurrent = 11;
    fb.metaLayoutHash = 0xaaaa;
    fb.computedLayoutHash = 0xaaaa;
    fb.fallbackAvailable = true;
    fb.fallbackMaxVerts = 64;
    fb.fallbackMaxPrims = 126;
    fb.fallbackVertexBytes = 32;
    fb.fallbackMaxGroups = 100;
    fb.fallbackIdxRegion = 100 * 126 * 12;
    fb.fallbackNumThreadsX = 128;
    fb.fallbackNumThreadsY = 1;
    fb.fallbackNumThreadsZ = 1;
    fb.fallbackCsSize = 100;
    fb.fallbackVsSize = 200;
    fb.actualCsSize = 100;
    fb.actualVsSize = 200;
    fb.metaParsed = true;
    fb.parsedMaxVerts = 64;
    fb.parsedMaxPrims = 126;
    fb.parsedNumThreadsX = 128;
    fb.parsedNumThreadsY = 1;
    fb.parsedNumThreadsZ = 1;
    fb.parsedOutputTopology = 3;
    fb.entryPresent = true;
    fb.entryMaxVerts = 64;
    fb.entryMaxPrims = 126;
    fb.entryNumThreadsX = 128;
    fb.entryNumThreadsY = 1;
    fb.entryNumThreadsZ = 1;
    fb.entryOutputTopology = 3;
    fb.scratchCap = 256u << 20;
    fb.fallbackIndexSize = 4;
    fb.fallbackIndexR16 = false;
    fb.fallbackCompacted = false;
    fb.fallbackDrawArgsOffset = 256u << 20;
    fb.fallbackTrashOffset = (256u << 20) + (64u * 1024u);
    Check(ValidateFallbackVariant(fb) == FastReject::kNone, "FALLBACK valido pasa");
    {
        // Hito 6 (B4): flags de VariantMeta.fallback (ABI 11).
        FallbackCheckInput f2 = fb;
        f2.fallbackFlags = 0x1u;  // AVAILABLE sin NAN_SANITIZED
        Check(ValidateFallbackVariant(f2) == FastReject::kFallbackFlagsInvalid,
              "FALLBACK exige NAN_SANITIZED");
        f2.fallbackFlags = 0x45u;  // AVAILABLE|NAN_SANITIZED|NAN_FREE_FAST
        Check(ValidateFallbackVariant(f2) == FastReject::kFallbackFlagsInvalid,
              "FALLBACK rechaza NAN_FREE_FAST");
        f2.fallbackFlags = 0x185u;  // AVAILABLE|NAN_SANITIZED|INDEX_R16|COMPACTED
        Check(ValidateFallbackVariant(f2) == FastReject::kFallbackFlagsInvalid,
              "FALLBACK rechaza flags solo-FAST (INDEX_R16/COMPACTED)");
        f2.fallbackFlags = 0xdu;  // AVAILABLE|NAN_SANITIZED|NEEDS_LOWER16
        Check(ValidateFallbackVariant(f2) == FastReject::kNone,
              "FALLBACK acepta NEEDS_LOWER16 con NAN_SANITIZED");
        f2.fallbackFlags = 0x5u;
        Check(ValidateFallbackVariant(f2) == FastReject::kNone, "FALLBACK flags por defecto validos");
    }
    {
        // entry.geometry.vertex_stride: 0 es legitimo (provisional/VS mode);
        // un valor no nulo debe coincidir con meta.fallback.vertex_bytes.
        FallbackCheckInput f2 = fb;
        f2.entryVertexStride = 0;
        Check(ValidateFallbackVariant(f2) == FastReject::kNone,
              "FALLBACK tolera entry.vertex_stride==0 (provisional/VS mode)");
        f2.entryVertexStride = 32;  // == fb.fallbackVertexBytes
        Check(ValidateFallbackVariant(f2) == FastReject::kNone,
              "FALLBACK acepta entry.vertex_stride == fallbackVertexBytes");
        f2.entryVertexStride = 24;  // != meta fallback
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertexBytesMismatch,
              "FALLBACK rechaza entry.vertex_stride != fallbackVertexBytes");
        f2.entryVertexStride = 16;
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertexBytesMismatch,
              "FALLBACK rechaza cualquier discrepancia de vertex_stride");
    }
    {
        FallbackCheckInput f2 = fb;
        f2.entryMaxPrims = 64;  // discrepancia con registro: se degrada a fallback, no se rechaza
        Check(ValidateFallbackVariant(f2) == FastReject::kNone, "FALLBACK tolera mismatch con registro");
    }
    {
        FallbackCheckInput f2 = fb;
        f2.parsedMaxPrims = 64;
        Check(ValidateFallbackVariant(f2) == FastReject::kParsedMetaMismatch, "FALLBACK rechaza meta parseada incoherente");
    }
    {
        FallbackCheckInput f2 = fb;
        f2.fallbackAvailable = false;
        Check(ValidateFallbackVariant(f2) == FastReject::kFastNotAvailable, "FALLBACK requiere AVAILABLE");
    }
    {
        FallbackCheckInput f2 = fb;
        f2.fallbackMaxGroups = 0;
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertsMismatch, "FALLBACK maxGroups > 0");
    }
    {
        FallbackCheckInput f2 = fb;
        f2.fallbackIdxRegion = 256u << 20;
        f2.fallbackVertexBytes = 32;
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertsMismatch, "FALLBACK scratch overflow");
    }
    // M4: valores extremos no desbordan uint64 y se rechazan limpiamente.
    {
        FallbackCheckInput f2 = fb;
        f2.fallbackMaxGroups = 0xFFFFFFFFu;
        f2.fallbackMaxVerts = 256;
        f2.fallbackVertexBytes = 4096;
        f2.fallbackIdxRegion = 0;
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertsMismatch, "FALLBACK extremo 4 GiB grupos rechazado");
        f2.fallbackMaxGroups = 0xFFFFFFFFu;
        f2.fallbackVertexBytes = 0xFFFFFFFFu;
        Check(ValidateFallbackVariant(f2) == FastReject::kMetaVertsMismatch, "FALLBACK vertexBytes UINT32_MAX rechazado");
        FallbackCheckInput f3 = fb;
        f3.fallbackIdxRegion = (256u << 20) + 1u;
        Check(ValidateFallbackVariant(f3) == FastReject::kMetaVertsMismatch, "FALLBACK idx_region > scratchCap");
        // frontera exacta de layout de scratch (indices + vertices)
        FallbackCheckInput f4 = fb;
        const uint64_t cap = 256ull << 20;
        const uint64_t idxPerGroup = 126ull * 12ull;
        uint64_t maxG = cap / (idxPerGroup + 64ull * 32ull);
        uint64_t idxReg = (maxG * idxPerGroup + 255ull) & ~255ull;
        while (idxReg + maxG * 64ull * 32ull > cap) {
            --maxG;
            idxReg = (maxG * idxPerGroup + 255ull) & ~255ull;
        }
        f4.fallbackMaxVerts = 64;
        f4.fallbackVertexBytes = 32;
        f4.fallbackMaxGroups = static_cast<uint32_t>(maxG);
        f4.fallbackIdxRegion = static_cast<uint32_t>(idxReg);
        Check(ValidateFallbackVariant(f4) == FastReject::kNone, "FALLBACK frontera exacta de scratch valida");
        f4.fallbackMaxGroups = static_cast<uint32_t>(maxG + 1);
        Check(ValidateFallbackVariant(f4) == FastReject::kMetaVertsMismatch,
              "FALLBACK un grupo sobre la frontera rechazado");
    }

    // Seleccion FAST vs FALLBACK.
    Check(ChooseVariant(true, true, false) == VariantChoice::kFast, "FAST si grupo valido y fast listo");
    Check(ChooseVariant(false, true, true) == VariantChoice::kFallback, "FALLBACK si sin grupo valido");
    Check(ChooseVariant(true, false, true) == VariantChoice::kFallback, "FALLBACK si fast no validado");
    Check(ChooseVariant(true, true, true) == VariantChoice::kFast, "FAST preferente sobre fallback");
    Check(ChooseVariant(false, false, false) == VariantChoice::kNone, "NONE sin variantes");
}

void TestFastCompactedValidation() {
    using namespace mh::registry;
    constexpr uint32_t kCap = 256u << 20;
    constexpr uint32_t kDrawArgsOffset = 256u << 20;
    constexpr uint32_t kArgsRegion = 64u * 1024u;
    constexpr uint32_t kTrashOffset = kCap + kArgsRegion;
    auto expectFast = [](FastCheckInput f, FastReject want, const char* what) {
        const FastReject r = ValidateFastVariant(f);
        if (r != want) {
            std::fprintf(stderr, "FAIL hito3: %s (got %s want %s)\n", what, FastRejectName(r),
                         FastRejectName(want));
            ++g_failures;
        }
    };
    auto makeCompactedR16 = [kDrawArgsOffset, kTrashOffset]() {
        FastCheckInput f = MakeValidFast();
        f.fastAvailable = true;
        f.fastIndexOnly = true;
        f.fastIndexSize = 2;
        f.fastIndexR16 = true;
        f.fastCompacted = true;
        // R16 compacted: limit = min(3264, 65536 / max_verts); max_verts=64 -> 1024.
        f.fastMaxGroups = 1024;
        const uint64_t idxBytes = 126ull * 3ull * 2ull;  // 756
        const uint64_t raw = 1024ull * idxBytes;         // 774144 (multiplo de 256)
        f.fastIdxRegion = static_cast<uint32_t>((raw + 255ull) & ~255ull);
        f.fastDrawArgsOffset = kDrawArgsOffset;
        f.fastTrashOffset = kTrashOffset;
        return f;
    };

    // FAST compacted R16 valido (max_groups = min(3264, 65536/64) = 1024).
    {
        const FastCheckInput f = makeCompactedR16();
        Check(f.fastIdxRegion == 774144u, "fixture compacted R16 max_groups=1024 idx_region=774144");
        Check(ValidateFastVariant(f) == FastReject::kNone, "FAST compacted R16 valido pasa");
    }
    // R16 compacted con max_verts=256: limit = 65536/256 = 256.
    {
        FastCheckInput f = makeCompactedR16();
        f.entryMaxVerts = 256;
        f.fastMaxVerts = 256;
        f.parsedMaxVerts = 256;
        f.fastMaxGroups = 256;
        const uint64_t idxBytes = 126ull * 3ull * 2ull;  // 756
        const uint64_t raw = 256ull * idxBytes;           // 193536 (multiplo de 256)
        f.fastIdxRegion = static_cast<uint32_t>((raw + 255ull) & ~255ull);
        Check(ValidateFastVariant(f) == FastReject::kNone, "FAST compacted R16 max_verts=256 -> max_groups=256");
    }
    // FAST compacted R32 valido (sin limite R16: max_verts=64 -> 3264).
    {
        FastCheckInput f = makeCompactedR16();
        f.fastIndexR16 = false;
        f.fastIndexSize = 4;
        const uint64_t idxBytes = 126ull * 3ull * 4ull;  // 1512
        const uint64_t raw = 3264ull * idxBytes;
        f.fastIdxRegion = static_cast<uint32_t>((raw + 255ull) & ~255ull);
        f.fastMaxGroups = 3264;
        Check(ValidateFastVariant(f) == FastReject::kNone, "FAST compacted R32 valido pasa");
    }
    // index_size incoherente con INDEX_R16.
    {
        FastCheckInput f = makeCompactedR16();
        f.fastIndexSize = 4;
        expectFast(f, FastReject::kFastIndexR16Mismatch, "INDEX_R16 exige index_size==2");
    }
    // Hito 7 Fase 1: INDEX_R16 sin COMPACTED es valido (FAST_R16_DIRECT).
    {
        FastCheckInput f = makeCompactedR16();
        f.fastCompacted = false;
        expectFast(f, FastReject::kNone, "FAST_R16_DIRECT (INDEX_R16 sin COMPACTED) aceptado");
    }
    {
        FastCheckInput f = MakeValidFast();
        f.fastIndexSize = 2;  // sin INDEX_R16
        expectFast(f, FastReject::kFastIndexR16Mismatch, "index_size 2 sin INDEX_R16 rechazado");
    }
    {
        FastCheckInput f = MakeValidFast();
        f.fastIndexSize = 3;
        expectFast(f, FastReject::kFastIndexSizeInvalid, "index_size fuera de {2,4} rechazado");
    }
    // max_groups > 3264 / formula de layout exacta.
    {
        FastCheckInput f = makeCompactedR16();
        f.fastMaxGroups = 3265;
        expectFast(f, FastReject::kFastLayoutMismatch, "compacted max_groups 3265 rechazado");
        f.fastMaxGroups = 3263;
        expectFast(f, FastReject::kFastLayoutMismatch, "compacted max_groups 3263 rechazado");
    }
    // R16 compacted: max_groups*max_verts no puede exceder 65536 (max_verts=64 -> 1024).
    {
        FastCheckInput f = makeCompactedR16();
        f.fastMaxGroups = 1025;  // 1025*64 = 65600 > 65536
        const uint64_t raw = 1025ull * 126ull * 3ull * 2ull;
        f.fastIdxRegion = static_cast<uint32_t>((raw + 255ull) & ~255ull);
        expectFast(f, FastReject::kFastLayoutMismatch, "R16 compacted max_groups*max_verts > 65536 rechazado");
        f.fastMaxGroups = 3265;  // formula R16 tambien rechaza >3264
        f.fastIdxRegion = 2467584u;
        expectFast(f, FastReject::kFastLayoutMismatch, "R16 compacted max_groups 3265 rechazado");
    }
    {
        FastCheckInput f = makeCompactedR16();
        f.fastIdxRegion += 256u;
        expectFast(f, FastReject::kFastLayoutMismatch, "compacted idx_region incoherente (>align) rechazado");
        f.fastIdxRegion = 774144u - 256u;
        expectFast(f, FastReject::kFastLayoutMismatch, "compacted idx_region incoherente (<align) rechazado");
        f.fastIdxRegion = kCap + 256u;  // > cap: rechazado por rango del scratch
        expectFast(f, FastReject::kMetaVertsMismatch, "compacted idx_region > scratchCap rechazado");
    }
    // Offsets ABI 11.
    {
        FastCheckInput f = makeCompactedR16();
        f.fastDrawArgsOffset = 0x1234;
        expectFast(f, FastReject::kMetaOffsetsMismatch, "draw_args_offset incoherente rechazado");
        FastCheckInput f2 = makeCompactedR16();
        f2.fastTrashOffset = (256u << 20) + 256u;  // offset ABI 10
        expectFast(f2, FastReject::kMetaOffsetsMismatch, "trash_offset ABI10 rechazado");
    }
    // FALLBACK: index_size==4 y sin INDEX_R16/COMPACTED; offsets ABI 11.
    {
        FallbackCheckInput fb;
        fb.convertOk = true;
        fb.metaMagic = 0x544D484D;
        fb.metaVersion = 1;
        fb.metaHeaderSize = 208;
        fb.metaConvertAbi = 11;
        fb.convertAbiCurrent = 11;
        fb.metaLayoutHash = 0xaaaa;
        fb.computedLayoutHash = 0xaaaa;
        fb.fallbackAvailable = true;
        fb.fallbackMaxVerts = 64;
        fb.fallbackMaxPrims = 126;
        fb.fallbackVertexBytes = 32;
        fb.fallbackMaxGroups = 100;
        fb.fallbackIdxRegion = 100 * 126 * 12;
        fb.fallbackNumThreadsX = 128;
        fb.fallbackNumThreadsY = 1;
        fb.fallbackNumThreadsZ = 1;
        fb.fallbackCsSize = 100;
        fb.fallbackVsSize = 200;
        fb.actualCsSize = 100;
        fb.actualVsSize = 200;
        fb.entryPresent = true;
        fb.entryMaxVerts = 64;
        fb.entryMaxPrims = 126;
        fb.entryNumThreadsX = 128;
        fb.entryNumThreadsY = 1;
        fb.entryNumThreadsZ = 1;
        fb.entryOutputTopology = 3;
        fb.scratchCap = kCap;
        auto expectFb = [&fb](FallbackCheckInput f, FastReject want, const char* what) {
            const FastReject r = ValidateFallbackVariant(f);
            if (r != want) {
                std::fprintf(stderr, "FAIL hito3: %s (got %s want %s)\n", what, FastRejectName(r),
                             FastRejectName(want));
                ++g_failures;
            }
        };
        Check(ValidateFallbackVariant(fb) == FastReject::kNone, "FALLBACK ABI11 base valido");
        {
            FallbackCheckInput f = fb;
            f.fallbackIndexR16 = true;
            expectFb(f, FastReject::kFallbackFlagsInvalid, "R16 rechazado en FALLBACK");
        }
        {
            FallbackCheckInput f = fb;
            f.fallbackCompacted = true;
            expectFb(f, FastReject::kFallbackFlagsInvalid, "COMPACTED rechazado en FALLBACK");
        }
        {
            FallbackCheckInput f = fb;
            f.fallbackIndexSize = 2;
            expectFb(f, FastReject::kFallbackIndexSizeInvalid, "index_size!=4 rechazado en FALLBACK");
        }
        {
            FallbackCheckInput f = fb;
            f.fallbackDrawArgsOffset = kDrawArgsOffset + 20u;
            expectFb(f, FastReject::kMetaOffsetsMismatch, "draw_args_offset FALLBACK incoherente");
        }
        {
            FallbackCheckInput f = fb;
            f.fallbackTrashOffset = kTrashOffset - 16u;
            expectFb(f, FastReject::kMetaOffsetsMismatch, "trash_offset FALLBACK incoherente");
        }
    }
    // Nombres de rechazo especificos (diagnostico logs/failed).
    Check(std::string(FastRejectName(FastReject::kFastIndexSizeInvalid)) == "fast_index_size_invalid",
          "FastRejectName kFastIndexSizeInvalid");
    Check(std::string(FastRejectName(FastReject::kFastIndexR16Mismatch)) == "fast_index_r16_mismatch",
          "FastRejectName kFastIndexR16Mismatch");
    Check(std::string(FastRejectName(FastReject::kFastCompactedInvalid)) == "fast_compacted_invalid",
          "FastRejectName kFastCompactedInvalid");
    Check(std::string(FastRejectName(FastReject::kFastLayoutMismatch)) == "fast_layout_mismatch",
          "FastRejectName kFastLayoutMismatch");
    Check(std::string(FastRejectName(FastReject::kMetaOffsetsMismatch)) == "meta_offsets_mismatch",
          "FastRejectName kMetaOffsetsMismatch");
    Check(std::string(FastRejectName(FastReject::kFallbackIndexSizeInvalid)) == "fallback_index_size_invalid",
          "FastRejectName kFallbackIndexSizeInvalid");
    Check(std::string(FastRejectName(FastReject::kFallbackFlagsInvalid)) == "fallback_flags_invalid",
          "FastRejectName kFallbackFlagsInvalid");
    Check(std::string(FastRejectName(FastReject::kNanFreeFastNotTrusted)) == "nan_free_fast_not_trusted",
          "FastRejectName kNanFreeFastNotTrusted");
    Check(std::string(FastRejectName(FastReject::kAutoFastNanSanitizedMissing)) == "auto_fast_nan_sanitized_missing",
          "FastRejectName kAutoFastNanSanitizedMissing");
}

void TestChunking() {
    uint32_t cx = 0, cy = 0, cz = 0;
    ComputeChunkDims(4, 4, 4, 64, cx, cy, cz);
    Check(cx == 4 && cy == 4 && cz == 4, "chunk sin partir");

    ComputeChunkDims(8, 8, 4, 20, cx, cy, cz);
    Check(cx == 8 && cy == 2 && cz == 1, "chunk filas Y");
    {
        uint64_t covered = 0;
        for (uint32_t oz = 0; oz < 4; oz += cz)
            for (uint32_t oy = 0; oy < 8; oy += cy)
                for (uint32_t ox = 0; ox < 8; ox += cx) {
                    const uint32_t nx = (std::min)(cx, 8u - ox);
                    const uint32_t ny = (std::min)(cy, 8u - oy);
                    const uint32_t nz = (std::min)(cz, 4u - oz);
                    covered += static_cast<uint64_t>(nx) * ny * nz;
                }
        Check(covered == 8ull * 8ull * 4ull, "chunk filas Y cubre todos los grupos");
    }
    ComputeChunkDims(4, 8, 4, 16, cx, cy, cz);
    Check(cx == 4 && cy == 4 && cz == 1, "chunk filas Y con x*y > mg");
    ComputeChunkDims(30, 2, 1, 12, cx, cy, cz);
    Check(cx == 12 && cy == 1 && cz == 1, "chunk runs X");
    {
        uint64_t covered = 0;
        for (uint32_t ox = 0; ox < 30; ox += cx) covered += (std::min)(cx, 30u - ox);
        Check(covered == 30, "chunk runs X cubre todos los grupos");
    }
    ComputeChunkDims(2, 3, 10, 6, cx, cy, cz);
    Check(cx == 2 && cy == 3 && cz == 1, "chunk slices Z (no cabe 1 slice)");
    ComputeChunkDims(2, 3, 10, 12, cx, cy, cz);
    Check(cx == 2 && cy == 3 && cz == 2, "chunk slices Z");
    ComputeChunkDims(4, 4, 4, 0, cx, cy, cz);
    Check(cx == 0 && cy == 0 && cz == 0, "maxGroups 0");

    // M1: presupuesto de slots del upload ring.
    {
        const UploadChunkBudget b1 = LimitChunksToUploadSlots(5, 10);
        Check(b1.accepted == 5 && !b1.truncated, "M1 5 chunks con 10 slots libres");
        const UploadChunkBudget b2 = LimitChunksToUploadSlots(5000, 4096);
        Check(b2.accepted == 4096 && b2.truncated, "M1 trunca a slots libres");
        const UploadChunkBudget b3 = LimitChunksToUploadSlots(0, 0);
        Check(b3.accepted == 0 && !b3.truncated, "M1 0 chunks");
        const UploadChunkBudget b4 = LimitChunksToUploadSlots(4097, 4096);
        Check(b4.accepted == 4096 && b4.truncated, "M1 >4096 truncado");
    }
    // M2: limite de bytecode.
    Check(!ValidBytecodeLength(0), "M2 len 0 invalido");
    Check(ValidBytecodeLength(1), "M2 len 1 valido");
    Check(ValidBytecodeLength(64ull << 20), "M2 64 MiB valido");
    Check(!ValidBytecodeLength((64ull << 20) + 1), "M2 >64 MiB invalido");

    // Hito 4 (residual Medio): ownerGen/reservaId por slot del upload ring.
    {
        std::vector<uint64_t> pending(4, 0ull);
        std::vector<uint64_t> owner(4, 0ull);
        uint64_t counter = 0;
        const uint64_t ridA = NextUploadReservationId(counter);
        Check(ridA == 1, "reservaId inicial 1");
        Check(UploadSlotFreeForReserve(pending[2], 0), "slot libre sin pendiente");
        ReserveUploadSlot(2, ridA, pending, owner);
        Check(pending[2] == kUploadSlotReserved && owner[2] == ridA, "reserva slot 2 por A");
        Check(!UploadSlotFreeForReserve(pending[2], 100), "slot reservado no reutilizable");
        // Asignacion de ejecucion por dueno incorrecto no toca el slot.
        Check(!AssignUploadSlotExecution(2, 999, 5, pending, owner), "fence con reservaId ajeno rechazado");
        Check(pending[2] == kUploadSlotReserved, "slot sigue reservado tras intento ajeno");
        Check(AssignUploadSlotExecution(2, ridA, 7, pending, owner), "fence de A asignado");
        Check(pending[2] == 7, "pending = fence de A");
        Check(!ReleaseReservedUploadSlot(2, ridA, pending, owner), "Reset tardio de A no libera ejecutado");
        Check(pending[2] == 7, "pending sigue siendo fence tras Reset tardio");
        Check(!UploadSlotFreeForReserve(pending[2], 6), "fence 7 no libre con completed 6");
        Check(UploadSlotFreeForReserve(pending[2], 7), "fence 7 libre con completed 7");

        // Tras completar, B reserva el mismo slot; Reset tardio de A no debe liberarlo.
        const uint64_t ridB = NextUploadReservationId(counter);
        Check(ridB != ridA && ridB != 0, "reservaId B distinto");
        ReserveUploadSlot(2, ridB, pending, owner);
        Check(pending[2] == kUploadSlotReserved && owner[2] == ridB, "slot 2 re-reservado por B");
        Check(!ReleaseReservedUploadSlot(2, ridA, pending, owner), "Reset tardio de A no libera reserva de B");
        Check(pending[2] == kUploadSlotReserved && owner[2] == ridB, "reserva de B intacta");
        Check(!AssignUploadSlotExecution(2, ridA, 12, pending, owner), "ejecucion tardia de A no pisa B");
        Check(pending[2] == kUploadSlotReserved && owner[2] == ridB, "slot sigue pendiente de B");
        Check(ReleaseReservedUploadSlot(2, ridB, pending, owner), "Reset de B libera su reserva");
        Check(pending[2] == 0 && owner[2] == 0, "slot liberado a 0");

        // Slots fuera de rango / reservaId 0 no acceden memoria.
        Check(!ReleaseReservedUploadSlot(99, ridB, pending, owner), "slot fuera de rango rechazado");
        Check(!AssignUploadSlotExecution(2, 0, 1, pending, owner), "reservaId 0 rechazado");
        ReserveUploadSlot(1, 0, pending, owner);
        Check(pending[1] == 0, "Reserve con reservaId 0 ignorado");
        // Contador monotono no genera 0/UINT64_MAX al envolver.
        uint64_t wrap = UINT64_MAX - 1;
        const uint64_t r1 = NextUploadReservationId(wrap);
        const uint64_t r2 = NextUploadReservationId(wrap);
        Check(r1 != 0 && r1 != kUploadSlotReserved && r2 != 0 && r2 != kUploadSlotReserved && r1 != r2,
              "reservaId envuelve sin 0/UINT64_MAX");

        // Multi-cola deshabilitado: no se asigna fence; la reserva sigue
        // UINT64_MAX y OnClReset la libera por ownerGen (sin pisar otra CL).
        {
            std::vector<uint64_t> p(2, 0ull), own(2, 0ull);
            uint64_t c = 0;
            const uint64_t rid = NextUploadReservationId(c);
            ReserveUploadSlot(0, rid, p, own);
            Check(p[0] == kUploadSlotReserved, "multi-cola: slot reservado sin fence");
            Check(!UploadSlotFreeForReserve(p[0], UINT64_MAX), "multi-cola: slot reservado no reutilizable");
            Check(!ReleaseReservedUploadSlot(0, rid + 1, p, own), "multi-cola: otro token no libera");
            Check(ReleaseReservedUploadSlot(0, rid, p, own), "multi-cola: Reset libera por ownerGen");
            Check(p[0] == 0 && own[0] == 0, "multi-cola: slot libre tras Reset");
        }
    }
}

}  // namespace

int test_hito3_logic_main() {
    g_failures = 0;
    TestMsMeta();
    TestHashAndKey();
    TestFastFallbackValidation();
    TestFastCompactedValidation();
    TestChunking();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_hito3_logic\n", g_failures);
        return 1;
    }
    std::printf("test_hito3_logic: OK\n");
    return 0;
}
