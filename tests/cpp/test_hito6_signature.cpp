// Pruebas Hito 6 (Objetivo 1): parseo puro de command signatures con
// DISPATCH_MESH (offsets, prefijos soportados/rechazados), validacion contra
// root signature, rangos de argument buffer y chunking del pre-pass de count.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../src/proxy/emu_logic.h"
#include "mesh_registry.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

using mh::emu::CommandSignatureLayout;
using mh::emu::FastCheckInput;
using mh::emu::IndirectArgDescInput;
using mh::emu::IndirectArgType;
using mh::emu::IndirectBatchRange;
using mh::emu::RootParamSigInfo;
using mh::emu::RootParamType;

uint32_t T(IndirectArgType t) { return static_cast<uint32_t>(t); }

IndirectArgDescInput Arg(uint32_t type) {
    IndirectArgDescInput a;
    a.type = type;
    return a;
}

IndirectArgDescInput RootConst(uint32_t rootParam, uint32_t dest, uint32_t numDwords) {
    IndirectArgDescInput a;
    a.type = T(IndirectArgType::kRootConstant);
    a.rootParamIndex = rootParam;
    a.destOffsetDwords = dest;
    a.numDwords = numDwords;
    return a;
}

IndirectArgDescInput View(uint32_t type, uint32_t rootParam) {
    IndirectArgDescInput a;
    a.type = type;
    a.rootParamIndex = rootParam;
    return a;
}

CommandSignatureLayout Analyze(const std::vector<IndirectArgDescInput>& args, uint32_t stride) {
    return mh::emu::AnalyzeCommandSignature(args.empty() ? nullptr : args.data(),
                                            static_cast<uint32_t>(args.size()), stride);
}

void TestSimpleAndGeneralLayout() {
    // Firma simple: 1 arg DISPATCH_MESH, stride 12.
    {
        std::vector<IndirectArgDescInput> a = {Arg(T(IndirectArgType::kDispatchMesh))};
        const CommandSignatureLayout l = Analyze(a, 12);
        Check(l.supported && l.reason && std::strcmp(l.reason, "ok") == 0, "simple: soportada");
        Check(l.simple, "simple: flag simple");
        Check(l.numArgs == 1 && l.meshArgIndex == 0 && l.meshOffset == 0, "simple: indices");
        Check(l.prefixBytes == 0 && l.totalArgBytes == 12 && l.byteStride == 12, "simple: offsets/total");
        Check(!l.hasPrefixArgs && l.prefixArgs.empty(), "simple: sin prefijos");
    }
    // DISPATCH_MESH con padding final (stride 16): soportada, no simple.
    {
        std::vector<IndirectArgDescInput> a = {Arg(T(IndirectArgType::kDispatchMesh))};
        const CommandSignatureLayout l = Analyze(a, 16);
        Check(l.supported, "mesh stride 16: soportada");
        Check(!l.simple, "mesh stride 16: no simple");
        Check(l.meshOffset == 0 && l.totalArgBytes == 12 && l.byteStride == 16, "mesh stride 16: offsets");
    }
    // Layout con todos los prefijos soportados.
    {
        std::vector<IndirectArgDescInput> a = {
            RootConst(0, 1, 2),                                   // offset 0, size 8
            View(T(IndirectArgType::kConstantBufferView), 1),     // offset 8, size 8
            View(T(IndirectArgType::kShaderResourceView), 2),     // offset 16, size 8
            View(T(IndirectArgType::kUnorderedAccessView), 3),    // offset 24, size 8
            Arg(T(IndirectArgType::kDispatchMesh)),               // offset 32, size 12
        };
        const CommandSignatureLayout l = Analyze(a, 44);
        Check(l.supported, "prefijos completos: soportada");
        Check(!l.simple && l.hasPrefixArgs, "prefijos completos: flags");
        Check(l.prefixBytes == 32 && l.meshOffset == 32 && l.totalArgBytes == 44, "prefijos completos: offsets");
        Check(l.prefixArgs.size() == 4, "prefijos completos: 4 prefijos");
        if (l.prefixArgs.size() == 4) {
            Check(l.prefixArgs[0].offset == 0 && l.prefixArgs[0].size == 8 &&
                      l.prefixArgs[0].rootParamIndex == 0 && l.prefixArgs[0].destOffsetDwords == 1 &&
                      l.prefixArgs[0].numDwords == 2,
                  "prefijos completos: root constant");
            Check(l.prefixArgs[1].offset == 8 && l.prefixArgs[1].size == 8 &&
                      l.prefixArgs[1].type == T(IndirectArgType::kConstantBufferView),
                  "prefijos completos: cbv");
            Check(l.prefixArgs[2].offset == 16 && l.prefixArgs[2].size == 8 &&
                      l.prefixArgs[2].type == T(IndirectArgType::kShaderResourceView),
                  "prefijos completos: srv");
            Check(l.prefixArgs[3].offset == 24 && l.prefixArgs[3].size == 8 &&
                      l.prefixArgs[3].type == T(IndirectArgType::kUnorderedAccessView),
                  "prefijos completos: uav");
        }
    }
    // Root constant 1 dword + CBV + padding hasta stride 24.
    {
        std::vector<IndirectArgDescInput> a = {
            RootConst(4, 0, 1), View(T(IndirectArgType::kConstantBufferView), 5),
            Arg(T(IndirectArgType::kDispatchMesh))};
        const CommandSignatureLayout l = Analyze(a, 24);
        Check(l.supported && l.prefixBytes == 12 && l.meshOffset == 12 && l.totalArgBytes == 24,
              "prefijo mixto: offsets");
        Check(l.prefixArgs.size() == 2 && l.prefixArgs[1].offset == 4, "prefijo mixto: cbv offset 4");
    }
}

void TestRejections() {
    // Sin argumentos / null.
    {
        const CommandSignatureLayout l = mh::emu::AnalyzeCommandSignature(nullptr, 0, 12);
        Check(!l.supported && std::strcmp(l.reason, "no_arguments") == 0, "rechaza null/0 args");
    }
    // Stride invalido.
    {
        std::vector<IndirectArgDescInput> a = {Arg(T(IndirectArgType::kDispatchMesh))};
        CommandSignatureLayout l = Analyze(a, 0);
        Check(!l.supported && std::strcmp(l.reason, "stride_zero") == 0, "rechaza stride 0");
        l = Analyze(a, 14);
        Check(!l.supported && std::strcmp(l.reason, "stride_not_multiple_of_4") == 0,
              "rechaza stride no multiple de 4");
        l = Analyze(a, 8);
        Check(!l.supported && std::strcmp(l.reason, "stride_too_small") == 0, "rechaza stride < 12");
    }
    // Sin DISPATCH_MESH / multiples / argumentos posteriores.
    {
        std::vector<IndirectArgDescInput> a = {Arg(T(IndirectArgType::kDispatch))};
        CommandSignatureLayout l = Analyze(a, 12);
        Check(!l.supported && std::strcmp(l.reason, "no_dispatch_mesh") == 0, "rechaza sin mesh");
        a = {Arg(T(IndirectArgType::kDispatchMesh)), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 24);
        Check(!l.supported && std::strcmp(l.reason, "multiple_dispatch_mesh") == 0, "rechaza doble mesh");
        a = {Arg(T(IndirectArgType::kDispatchMesh)),
             View(T(IndirectArgType::kConstantBufferView), 0)};
        l = Analyze(a, 20);
        Check(!l.supported && std::strcmp(l.reason, "args_after_dispatch_mesh") == 0,
              "rechaza args tras mesh");
    }
    // Tipos prefijo no soportados con motivo explicito.
    {
        std::vector<IndirectArgDescInput> a = {Arg(T(IndirectArgType::kVertexBufferView)),
                                               Arg(T(IndirectArgType::kDispatchMesh))};
        CommandSignatureLayout l = Analyze(a, 28);
        Check(!l.supported && std::strcmp(l.reason, "vertex_buffer_view_unsupported") == 0,
              "rechaza VBV prefijo");
        a = {Arg(T(IndirectArgType::kIndexBufferView)), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 20);
        Check(!l.supported && std::strcmp(l.reason, "index_buffer_view_unsupported") == 0,
              "rechaza IBV prefijo");
        a = {Arg(T(IndirectArgType::kDispatchRays)), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 52);
        Check(!l.supported && std::strcmp(l.reason, "dispatch_rays_unsupported") == 0,
              "rechaza DISPATCH_RAYS prefijo");
        a = {Arg(999u), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 20);
        Check(!l.supported && std::strcmp(l.reason, "unknown_arg_type_unsupported") == 0,
              "rechaza tipo desconocido prefijo");
    }
    // Root constant invalido.
    {
        std::vector<IndirectArgDescInput> a = {RootConst(0, 0, 0), Arg(T(IndirectArgType::kDispatchMesh))};
        CommandSignatureLayout l = Analyze(a, 12);
        Check(!l.supported && std::strcmp(l.reason, "root_constant_invalid") == 0,
              "rechaza root constant 0 dwords");
        a = {RootConst(0, 0, 65), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 272);
        Check(!l.supported && std::strcmp(l.reason, "root_constant_invalid") == 0,
              "rechaza root constant >64 dwords");
        a = {RootConst(0, 60, 8), Arg(T(IndirectArgType::kDispatchMesh))};
        l = Analyze(a, 44);
        Check(!l.supported && std::strcmp(l.reason, "root_constant_range") == 0,
              "rechaza root constant dest+num>64");
    }
    // Prefijos que no caben en ByteStride.
    {
        std::vector<IndirectArgDescInput> a = {
            View(T(IndirectArgType::kConstantBufferView), 0), Arg(T(IndirectArgType::kDispatchMesh))};
        const CommandSignatureLayout l = Analyze(a, 16);
        Check(!l.supported && std::strcmp(l.reason, "stride_too_small") == 0,
              "rechaza stride < suma args");
    }
}

void TestRootParamValidation() {
    std::vector<IndirectArgDescInput> a = {
        RootConst(0, 1, 2),
        View(T(IndirectArgType::kConstantBufferView), 1),
        View(T(IndirectArgType::kShaderResourceView), 2),
        View(T(IndirectArgType::kUnorderedAccessView), 3),
        Arg(T(IndirectArgType::kDispatchMesh)),
    };
    const CommandSignatureLayout l = Analyze(a, 44);
    Check(l.supported, "root validation: layout base");

    std::vector<RootParamSigInfo> params(4);
    params[0].type = static_cast<uint32_t>(RootParamType::k32BitConstants);
    params[0].numDwords = 4;
    params[1].type = static_cast<uint32_t>(RootParamType::kConstantBufferView);
    params[2].type = static_cast<uint32_t>(RootParamType::kShaderResourceView);
    params[3].type = static_cast<uint32_t>(RootParamType::kUnorderedAccessView);
    Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, params.data(),
                                                                   static_cast<uint32_t>(params.size())),
                      "ok") == 0,
          "root validation: layout valido");

    // Root param fuera de rango.
    {
        auto p = params;
        p.resize(3);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 3),
                          "root_param_out_of_range") == 0,
              "root validation: parametro fuera de rango");
    }
    // Root constant fuera de rango del parametro (dest+num > Num32BitValues).
    {
        auto p = params;
        p[0].numDwords = 2;
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 4),
                          "root_constant_range") == 0,
              "root validation: root constant excede Num32BitValues");
    }
    // Tipos incompatibles.
    {
        auto p = params;
        p[0].type = static_cast<uint32_t>(RootParamType::kShaderResourceView);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 4),
                          "root_constant_param_mismatch") == 0,
              "root validation: root constant no es 32BIT_CONSTANTS");
    }
    {
        auto p = params;
        p[1].type = static_cast<uint32_t>(RootParamType::k32BitConstants);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 4),
                          "cbv_param_mismatch") == 0,
              "root validation: CBV mismatch");
    }
    {
        auto p = params;
        p[2].type = static_cast<uint32_t>(RootParamType::kConstantBufferView);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 4),
                          "srv_param_mismatch") == 0,
              "root validation: SRV mismatch");
    }
    {
        auto p = params;
        p[3].type = static_cast<uint32_t>(RootParamType::kShaderResourceView);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(l, p.data(), 4),
                          "uav_param_mismatch") == 0,
              "root validation: UAV mismatch");
    }
    // Layout sin prefijos siempre es valido aunque no haya root signature.
    {
        std::vector<IndirectArgDescInput> simple = {Arg(T(IndirectArgType::kDispatchMesh))};
        const CommandSignatureLayout sl = Analyze(simple, 12);
        Check(std::strcmp(mh::emu::ValidatePrefixArgsAgainstRootParams(sl, nullptr, 0), "ok") == 0,
              "root validation: simple sin params ok");
    }
}

void TestBatchRangeAndNorm() {
    // maxCount==0 => no-op ok.
    {
        const IndirectBatchRange r = mh::emu::ComputeIndirectBatchRange(123, 0, 12, 0);
        Check(r.ok && r.totalBytes == 0, "range: maxCount 0 no-op");
    }
    {
        const IndirectBatchRange r = mh::emu::ComputeIndirectBatchRange(64, 4, 12, 200);
        Check(r.ok && r.totalBytes == 48, "range: normal");
    }
    {
        const IndirectBatchRange r = mh::emu::ComputeIndirectBatchRange(64, 5, 12, 100);
        Check(!r.ok && std::strcmp(r.reason, "args_out_of_range") == 0, "range: excede buffer");
    }
    {
        const IndirectBatchRange r = mh::emu::ComputeIndirectBatchRange(UINT64_MAX - 8, 2, 12, UINT64_MAX);
        Check(!r.ok && std::strcmp(r.reason, "args_range_overflow") == 0, "range: overflow offset");
    }
    {
        const IndirectBatchRange r = mh::emu::ComputeIndirectBatchRange(0, 0xFFFFFFFFu, 0xFFFFFFFFu, UINT64_MAX);
        Check(r.ok, "range: u32*u32 cabe en u64");
        const IndirectBatchRange r0 = mh::emu::ComputeIndirectBatchRange(0, 1, 0, 100);
        Check(!r0.ok && std::strcmp(r0.reason, "stride_zero") == 0, "range: stride 0");
    }
    // Norm buffer: capacity exacta y excedida.
    {
        uint64_t bytes = 0;
        Check(mh::emu::IndirectNormRange(128, 16, 128ull * 16ull, &bytes) && bytes == 2048,
              "norm: cabe exacto");
        Check(!mh::emu::IndirectNormRange(129, 16, 128ull * 16ull, &bytes),
              "norm: excede capacity");
        Check(mh::emu::IndirectNormRange(0, 16, 0, &bytes) && bytes == 0, "norm: maxCount 0");
    }
    // Chunk groups del pre-pass.
    {
        Check(mh::emu::CountPrepChunkGroups(0, 64, 65535) == 0, "chunk prep: 0");
        Check(mh::emu::CountPrepChunkGroups(1, 64, 65535) == 1, "chunk prep: 1 comando");
        Check(mh::emu::CountPrepChunkGroups(64, 64, 65535) == 1, "chunk prep: 64 comandos");
        Check(mh::emu::CountPrepChunkGroups(65, 64, 65535) == 2, "chunk prep: 65 comandos");
        Check(mh::emu::CountPrepChunkGroups(4096, 64, 65535) == 64, "chunk prep: 4096 comandos");
        Check(mh::emu::CountPrepChunkGroups(0xFFFFFFFFu, 64, 65535) == 65535,
              "chunk prep: acota maxGroupsPerDispatch");
        Check(mh::emu::CountPrepChunkGroups(10, 0, 65535) == 0, "chunk prep: threads 0");
    }
}

void TestAutoFastPolicy() {
    using mh::emu::AutoFastPolicyFromEnv;
    Check(AutoFastPolicyFromEnv(nullptr, false), "auto_fast ausente -> ON por defecto");
    Check(AutoFastPolicyFromEnv("", true), "auto_fast vacio -> ON");
    Check(AutoFastPolicyFromEnv("1", true), "auto_fast=1 -> ON");
    Check(!AutoFastPolicyFromEnv("0", true), "auto_fast=0 -> OFF");
    Check(AutoFastPolicyFromEnv(nullptr, true), "auto_fast valor nulo -> ON");
}

FastCheckInput MakeValidAutoFast() {
    using namespace mh::registry;
    constexpr uint32_t kCap = 256u << 20;
    constexpr uint32_t kDrawArgsOffset = 256u << 20;
    constexpr uint32_t kArgsRegion = 64u * 1024u;
    constexpr uint32_t kTrashOffset = kCap + kArgsRegion;
    constexpr uint32_t kAvail = 1u << 0;
    constexpr uint32_t kIndexOnly = 1u << 1;
    constexpr uint32_t kNanSanitized = 1u << 2;
    constexpr uint32_t kCompacted = 1u << 8;
    constexpr uint32_t kIndexR16 = 1u << 7;

    FastCheckInput f;
    // Sin entrada de registro: los campos entry*/resolve* quedan a cero.
    f.convertOk = true;
    f.streamHasAs = false;
    f.convertAbiCurrent = kConvertAbiCurrent;
    f.convertAbi = kConvertAbiCurrent;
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
    f.metaConvertAbi = kConvertAbiCurrent;
    f.metaLayoutHash = 0xaaaa;
    f.metaBundleCrc32 = 0xdeadbeef;
    f.artifactCrc32 = 0xdeadbeef;
    f.fastAvailable = true;
    f.fastIndexOnly = true;
    f.fastMaxVerts = 64;
    f.fastMaxPrims = 126;
    f.fastVertexBytes = 0;
    f.fastMaxGroups = 1024;
    f.fastIdxRegion = 774144;  // 1024 * 126*3*2 (R16), alineado 256
    f.fastNumThreadsX = 128;
    f.fastNumThreadsY = 1;
    f.fastNumThreadsZ = 1;
    f.fastCsSize = 100;
    f.fastVsSize = 200;
    f.actualCsSize = 100;
    f.actualVsSize = 200;
    f.fastIndexSize = 2;
    f.fastIndexR16 = true;
    f.fastCompacted = true;
    f.fastDrawArgsOffset = kDrawArgsOffset;
    f.fastTrashOffset = kTrashOffset;
    f.fastFlags = kAvail | kIndexOnly | kNanSanitized | kCompacted | kIndexR16;
    f.fastNanSanitized = true;
    f.fastNanFreeFast = false;
    f.trustAssetFinite = false;
    return f;
}

void TestAutoFastValidation() {
    using mh::emu::FastReject;
    using mh::emu::ValidateAutoFastVariant;
    constexpr uint32_t kAvail = 1u << 0;
    constexpr uint32_t kIndexOnly = 1u << 1;
    constexpr uint32_t kNanSanitized = 1u << 2;
    constexpr uint32_t kRejectedFlag = 1u << 5;
    constexpr uint32_t kNanFree = 1u << 6;
    constexpr uint32_t kIndexR16 = 1u << 7;
    constexpr uint32_t kCompacted = 1u << 8;

    auto expectAuto = [](FastCheckInput f, FastReject want, const char* what) {
        const FastReject r = ValidateAutoFastVariant(f);
        if (r != want) {
            std::fprintf(stderr, "FAIL hito6: %s (got %s want %s)\n", what, mh::emu::FastRejectName(r),
                         mh::emu::FastRejectName(want));
            ++g_failures;
        }
    };

    Check(ValidateAutoFastVariant(MakeValidAutoFast()) == FastReject::kNone,
          "auto-FAST compacted R16 saneado sin entrada valido");
    // R32 compacted saneado sin entrada.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastIndexSize = 4;
        f.fastIndexR16 = false;
        f.fastMaxGroups = 3264;
        f.fastIdxRegion = 3264u * 126u * 3u * 4u;  // 4935168, alineado 256
        f.fastFlags = kAvail | kIndexOnly | kNanSanitized | kCompacted;
        Check(ValidateAutoFastVariant(f) == FastReject::kNone,
              "auto-FAST compacted R32 saneado sin entrada valido");
    }
    // Legacy R32 non-compacted saneado sin entrada (dentro de limites).
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastIndexSize = 4;
        f.fastIndexR16 = false;
        f.fastCompacted = false;
        f.fastMaxGroups = 177536;
        f.fastIdxRegion = 177536u * 126u * 12u;  // 268434432 <= cap
        f.fastFlags = kAvail | kIndexOnly | kNanSanitized;
        Check(ValidateAutoFastVariant(f) == FastReject::kNone,
              "auto-FAST legacy R32 saneado sin entrada valido");
    }

    // NanFreeFast prohibido (bool y bit crudo, incluso con NAN_SANITIZED).
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastNanFreeFast = true;
        expectAuto(f, FastReject::kNanFreeFastNotTrusted, "auto-FAST rechaza NanFreeFast bool");
        FastCheckInput f2 = MakeValidAutoFast();
        f2.fastFlags |= kNanFree;
        expectAuto(f2, FastReject::kNanFreeFastNotTrusted, "auto-FAST rechaza bit crudo NanFreeFast");
    }
    // NAN_SANITIZED obligatorio.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastNanSanitized = false;
        f.fastFlags = kAvail | kIndexOnly | kCompacted | kIndexR16;
        expectAuto(f, FastReject::kAutoFastNanSanitizedMissing, "auto-FAST exige NAN_SANITIZED");
    }
    // Flags invalidos / incoherentes.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastFlags |= 1u << 20;
        expectAuto(f, FastReject::kFlagsFallbackRequired, "auto-FAST rechaza flag desconocido");
        FastCheckInput f2 = MakeValidAutoFast();
        f2.fastFlags |= kRejectedFlag;
        expectAuto(f2, FastReject::kFlagsFallbackRequired, "auto-FAST rechaza flag REJECTED");
        FastCheckInput f3 = MakeValidAutoFast();
        f3.fastFlags &= ~kAvail;
        expectAuto(f3, FastReject::kFlagsFallbackRequired, "auto-FAST rechaza AVAILABLE incoherente");
        FastCheckInput f4 = MakeValidAutoFast();
        f4.fastFlags &= ~kCompacted;
        expectAuto(f4, FastReject::kFastCompactedInvalid, "auto-FAST rechaza COMPACTED incoherente");
        FastCheckInput f5 = MakeValidAutoFast();
        f5.fastFlags &= ~kIndexR16;
        expectAuto(f5, FastReject::kFastIndexR16Mismatch, "auto-FAST rechaza INDEX_R16 incoherente");
    }
    // AS, conversion, ABI, metadata y hashes.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.streamHasAs = true;
        expectAuto(f, FastReject::kAsPresent, "auto-FAST rechaza AS stream");
        FastCheckInput f2 = MakeValidAutoFast();
        f2.computedAsHash = 0x9;
        expectAuto(f2, FastReject::kAsPresent, "auto-FAST rechaza asHash");
        FastCheckInput f3 = MakeValidAutoFast();
        f3.convertOk = false;
        expectAuto(f3, FastReject::kConvertNotOk, "auto-FAST rechaza conversion fallida");
        FastCheckInput f4 = MakeValidAutoFast();
        f4.metaConvertAbi = 9;
        expectAuto(f4, FastReject::kConvertAbiMismatch, "auto-FAST rechaza ABI");
        FastCheckInput f5 = MakeValidAutoFast();
        f5.metaLayoutHash = 0xbbbb;
        expectAuto(f5, FastReject::kMetaLayoutHashMismatch, "auto-FAST rechaza layout hash");
        FastCheckInput f6 = MakeValidAutoFast();
        f6.computedLayoutHash = 0;
        f6.metaLayoutHash = 0;
        expectAuto(f6, FastReject::kMetaLayoutHashMismatch, "auto-FAST rechaza layout hash cero");
        FastCheckInput f7 = MakeValidAutoFast();
        f7.computedMsHash = 0;
        expectAuto(f7, FastReject::kHashesMismatch, "auto-FAST rechaza ms hash cero");
        FastCheckInput f8 = MakeValidAutoFast();
        f8.metaParsed = false;
        expectAuto(f8, FastReject::kParsedMetaMismatch, "auto-FAST rechaza metadata no parseada");
        FastCheckInput f9 = MakeValidAutoFast();
        f9.parsedOutputTopology = 2;
        expectAuto(f9, FastReject::kOutputTopologyNotTriangle, "auto-FAST rechaza topologia no triangulo");
        FastCheckInput f10 = MakeValidAutoFast();
        f10.parsedNumThreadsX = 64;
        expectAuto(f10, FastReject::kMetaNumThreadsMismatch, "auto-FAST rechaza numthreads inconsistentes");
        FastCheckInput f11 = MakeValidAutoFast();
        f11.parsedMaxVerts = 32;
        expectAuto(f11, FastReject::kParsedMetaMismatch, "auto-FAST rechaza metadata inconsistente");
    }
    // CRC, tamano, vertex bytes, index_size/R16/COMPACTED.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.artifactCrc32 = 0;
        expectAuto(f, FastReject::kArtifactMissing, "auto-FAST rechaza artifact_crc32 0");
        FastCheckInput f2 = MakeValidAutoFast();
        f2.metaBundleCrc32 = 0;
        expectAuto(f2, FastReject::kArtifactMissing, "auto-FAST rechaza bundle crc 0");
        FastCheckInput f3 = MakeValidAutoFast();
        f3.artifactCrc32 ^= 1u;
        expectAuto(f3, FastReject::kArtifactCrcMismatch, "auto-FAST rechaza CRC distinto");
        FastCheckInput f4 = MakeValidAutoFast();
        f4.fastVertexBytes = 4;
        expectAuto(f4, FastReject::kMetaVertexBytesMismatch, "auto-FAST rechaza vertex_bytes != 0");
        FastCheckInput f5 = MakeValidAutoFast();
        f5.actualCsSize = 99;
        expectAuto(f5, FastReject::kVariantSizeMismatch, "auto-FAST rechaza tamano CS");
        FastCheckInput f6 = MakeValidAutoFast();
        f6.fastIndexSize = 3;
        expectAuto(f6, FastReject::kFastIndexSizeInvalid, "auto-FAST rechaza index_size fuera de {2,4}");
        FastCheckInput f7 = MakeValidAutoFast();
        f7.fastIndexSize = 4;  // INDEX_R16 con R32
        expectAuto(f7, FastReject::kFastIndexR16Mismatch, "auto-FAST INDEX_R16 exige index_size 2");
        FastCheckInput f8 = MakeValidAutoFast();
        f8.fastCompacted = false;  // Hito 7: FAST_R16_DIRECT valido
        f8.fastFlags &= ~kCompacted;
        expectAuto(f8, FastReject::kNone, "auto-FAST FAST_R16_DIRECT aceptado");
        FastCheckInput f9 = MakeValidAutoFast();
        f9.fastIndexSize = 2;
        f9.fastIndexR16 = false;
        f9.fastFlags &= ~kIndexR16;
        expectAuto(f9, FastReject::kFastIndexR16Mismatch, "auto-FAST index_size 2 exige INDEX_R16");
    }
    // Layout/offsets.
    {
        FastCheckInput f = MakeValidAutoFast();
        f.fastMaxGroups = 1023;
        expectAuto(f, FastReject::kFastLayoutMismatch, "auto-FAST rechaza max_groups incoherente");
        FastCheckInput f2 = MakeValidAutoFast();
        f2.fastIdxRegion += 256u;
        expectAuto(f2, FastReject::kFastLayoutMismatch, "auto-FAST rechaza idx_region incoherente");
        FastCheckInput f3 = MakeValidAutoFast();
        f3.fastMaxGroups = 0;
        expectAuto(f3, FastReject::kFastLayoutMismatch, "auto-FAST rechaza max_groups 0");
        FastCheckInput f4 = MakeValidAutoFast();
        f4.fastDrawArgsOffset = 0x1000;
        expectAuto(f4, FastReject::kMetaOffsetsMismatch, "auto-FAST rechaza draw_args_offset");
        FastCheckInput f5 = MakeValidAutoFast();
        f5.fastTrashOffset = (256u << 20) + 256u;
        expectAuto(f5, FastReject::kMetaOffsetsMismatch, "auto-FAST rechaza trash_offset");
    }
}

void TestAutoFastSelection() {
    using mh::emu::ChooseVariantForPso;
    using mh::emu::VariantChoice;

    // Auto-FAST sin evidencia b1[0] promociona FAST si el PSO esta validado.
    Check(ChooseVariantForPso(true, false, false, true, true, true) == VariantChoice::kFast,
          "auto-FAST sin evidencia b1 promociona FAST");
    // Evidencia presente y discrepante => FALLBACK.
    Check(ChooseVariantForPso(true, true, true, true, true, true) == VariantChoice::kFallback,
          "auto-FAST con indexMismatch degrada a FALLBACK");
    // Sin match de patron => FALLBACK.
    Check(ChooseVariantForPso(false, false, false, true, true, true) == VariantChoice::kFallback,
          "auto-FAST sin validGroupMatch degrada a FALLBACK");
    // Entrada de registro: sin evidencia b1[0] sigue FALLBACK (comportamiento actual).
    Check(ChooseVariantForPso(true, false, false, false, true, true) == VariantChoice::kFallback,
          "entrada de registro sin evidencia b1 sigue FALLBACK");
    Check(ChooseVariantForPso(true, true, false, false, true, true) == VariantChoice::kFast,
          "entrada de registro con evidencia b1 promociona FAST");
    Check(ChooseVariantForPso(true, true, true, false, true, true) == VariantChoice::kFallback,
          "entrada de registro con indexMismatch degrada a FALLBACK");
    // Auto-FAST desactivado / entrada explicita fallback / validacion rechazada.
    Check(ChooseVariantForPso(true, false, false, false, false, true) == VariantChoice::kFallback,
          "auto-FAST off no promociona (fast no validado)");
    Check(ChooseVariantForPso(true, true, false, false, false, true) == VariantChoice::kFallback,
          "entrada explicita fallback no promociona");
    Check(ChooseVariantForPso(true, false, false, true, false, true) == VariantChoice::kFallback,
          "auto-FAST con validacion rechazada degrada a FALLBACK");
    Check(ChooseVariantForPso(true, false, false, true, false, false) == VariantChoice::kNone,
          "auto-FAST sin fallback ni fast valido => NONE");
}

void TestLargeSignatureArgCounts() {
    // Hito 6.1: firmas indirectas con >16 argumentos hasta el limite de 64.
    // 17 args: 16 prefijos ROOT_CONSTANT(1 dword) + DISPATCH_MESH (stride 76).
    {
        std::vector<IndirectArgDescInput> a;
        a.reserve(17);
        for (uint32_t i = 0; i < 16; ++i) a.push_back(RootConst(i, 0, 1));
        a.push_back(Arg(T(IndirectArgType::kDispatchMesh)));
        const CommandSignatureLayout l = Analyze(a, 16u * 4u + 12u);
        Check(l.supported && !l.simple && l.hasPrefixArgs, "17 args: soportada");
        Check(l.numArgs == 17 && l.meshArgIndex == 16 && l.meshOffset == 64 && l.prefixArgs.size() == 16,
              "17 args: offsets e indices");
    }
    // 64 args: 63 prefijos ROOT_CONSTANT(1 dword) + DISPATCH_MESH (stride 264 <= 512).
    {
        std::vector<IndirectArgDescInput> a;
        a.reserve(64);
        for (uint32_t i = 0; i < 63; ++i) a.push_back(RootConst(i, 0, 1));
        a.push_back(Arg(T(IndirectArgType::kDispatchMesh)));
        const CommandSignatureLayout l = Analyze(a, 63u * 4u + 12u);
        Check(l.supported && !l.simple && l.hasPrefixArgs, "64 args: soportada");
        Check(l.numArgs == 64 && l.meshArgIndex == 63 && l.meshOffset == 252 && l.prefixArgs.size() == 63,
              "64 args: offsets e indices");
    }
    // 65 args: supera kMaxCommandSignatureArgs (64) -> rechazo explicito.
    {
        std::vector<IndirectArgDescInput> a;
        a.reserve(65);
        for (uint32_t i = 0; i < 64; ++i) a.push_back(RootConst(i, 0, 1));
        a.push_back(Arg(T(IndirectArgType::kDispatchMesh)));
        const CommandSignatureLayout l = Analyze(a, 64u * 4u + 12u);
        Check(!l.supported, "65 args: rechazada");
    }
}

}  // namespace

int test_hito6_signature_main() {
    g_failures = 0;
    TestSimpleAndGeneralLayout();
    TestRejections();
    TestRootParamValidation();
    TestBatchRangeAndNorm();
    TestAutoFastPolicy();
    TestAutoFastValidation();
    TestAutoFastSelection();
    TestLargeSignatureArgCounts();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_hito6_signature\n", g_failures);
        return 1;
    }
    std::printf("test_hito6_signature: OK\n");
    return 0;
}
