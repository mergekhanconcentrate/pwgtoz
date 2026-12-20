// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias Hito 9 (v0.10.0, paridad con Rust affa8fe):
//  - static_topo (Bloque 1): elegibilidad de topologia estatica sobre IR
//    sintetico, rechazos (UAV/payload/topologia/no-MS/getMeshPayload) y
//    fixtures reales opcionales.
//  - ConvertMsToVs (Bloque 0): division magica 32-bit (fdiv/sdiv/djoin),
//    redireccion de phis hacia emu.djoin y DCE por liveness.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "../../src/dxil/dxil_converter.h"
#include "../../src/dxil/llvm_ir.h"
#include "../../src/dxil/static_topo.h"

#ifdef MESH_HYBRID_TEST_WITH_DXIL
#include "../../src/dxil/dxc_com.h"
#endif

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito9_dxil: %s\n", what);
        ++g_failures;
    }
}

std::string ReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos != std::string::npos) s.replace(pos, from.size(), to);
    return s;
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool FileExists(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return in.good();
}

std::vector<uint8_t> ReadFileBytes(const std::string& path) {
    std::vector<uint8_t> bytes;
    std::ifstream in(path, std::ios::binary);
    if (!in) return bytes;
    in.seekg(0, std::ios::end);
    const std::streamoff n = in.tellg();
    in.seekg(0, std::ios::beg);
    if (n > 0) {
        bytes.resize(static_cast<size_t>(n));
        in.read(reinterpret_cast<char*>(bytes.data()), n);
    }
    return bytes;
}

std::string FindExisting(const std::vector<std::string>& candidates) {
    for (const std::string& c : candidates) {
        if (FileExists(c)) return c;
    }
    return std::string();
}

// Fixture de static_topo.rs (SYNTH_STATIC_MS).
const char* kSynthStaticMs = R"IR(target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"
%dx.types.Handle = type { i8* }
%dx.types.ResBind = type { i32, i32, i32, i8 }
%dx.types.ResourceProperties = type { i32, i32 }
%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }
%dx.types.CBufRet.f32 = type { float, float, float, float }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %h_srv_r = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 2, i32 2, i32 0, i8 0 }, i32 2, i1 false)
  %h_srv = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h_srv_r, %dx.types.ResourceProperties { i32 11, i32 0 })
  %h_cam_r = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 0, i8 2 }, i32 0, i1 false)
  %h_cam = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %h_cam_r, %dx.types.ResourceProperties { i32 13, i32 64 })
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 96)
  %cam = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %h_cam, i32 0)
  %cx = extractvalue %dx.types.CBufRet.f32 %cam, 0
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float %cx, i32 %tid)
  %ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle %h_srv, i32 %tid, i32 undef, i8 7, i32 4)
  %i0 = extractvalue %dx.types.ResRet.i32 %ld, 0
  %i1 = extractvalue %dx.types.ResRet.i32 %ld, 1
  %i2 = extractvalue %dx.types.ResRet.i32 %ld, 2
  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 %i0, i32 %i1, i32 %i2)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32)
declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)
declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)
declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32)
declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32)
declare void @dx.op.setMeshOutputCounts(i32, i32, i32)
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32)
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32)
!dx.shaderModel = !{!0}
!dx.entryPoints = !{!1}
!0 = !{!"ms", i32 6, i32 6}
!1 = !{void ()* @main, !"main", !2, null, !4}
!2 = !{null, !3, null}
!3 = !{!5}
!4 = !{i32 0, i64 0, i32 9, !6}
!5 = !{i32 0, !"SV_Position", i8 9, i8 3, !7, i8 0, i32 1, i8 4, i32 0, i8 0, null}
!6 = !{!8, i32 64, i32 126, i32 2, i32 0}
!7 = !{i32 0}
!8 = !{i32 128, i32 1, i32 1}
)IR";

// MS minimo tipo kMsTriLl con groupId/tid vivos, una instruccion muerta usada
// solo por emitIndices, y un phi original que referencia el bloque de entrada.
const char* kMsMagicLith = R"IR(target datalayout = "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-ms-dx"
%dx.types.Handle = type { i8* }
define void @main() {
  %tid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)
  %gid = call i32 @dx.op.groupId.i32(i32 94, i32 0)
  %gidy = call i32 @dx.op.groupId.i32(i32 94, i32 1)
  %gidz = call i32 @dx.op.groupId.i32(i32 94, i32 2)
  %dead = urem i32 %tid, 7
  %tidf = sitofp i32 %tid to float
  %gidf = sitofp i32 %gid to float
  %gidfy = sitofp i32 %gidy to float
  %gidfz = sitofp i32 %gidz to float
  call void @dx.op.setMeshOutputCounts(i32 168, i32 64, i32 126)
  call void @dx.op.emitIndices(i32 169, i32 %tid, i32 %dead, i32 1, i32 2)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 0, float %tidf, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 1, float %gidf, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 2, float %gidfy, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 0, i32 0, i8 3, float 1.000000e+00, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 0, float %gidfz, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 1, float 0.500000e+00, i32 %tid)
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 2, float 0.250000e+00, i32 %tid)
  %c = icmp sgt i32 %tid, 0
  br i1 %c, label %10, label %12
; <label>:10
  br label %12
; <label>:12
  %p = phi i32 [ 1, %0 ], [ 2, %10 ]
  %pf = sitofp i32 %p to float
  call void @dx.op.storeVertexOutput.f32(i32 171, i32 1, i32 0, i8 1, float %pf, i32 %tid)
  ret void
}
declare i32 @dx.op.threadIdInGroup.i32(i32, i32) #0
declare i32 @dx.op.groupId.i32(i32, i32) #0
declare void @dx.op.setMeshOutputCounts(i32, i32, i32) #1
declare void @dx.op.emitIndices(i32, i32, i32, i32, i32) #1
declare void @dx.op.storeVertexOutput.f32(i32, i32, i32, i8, float, i32) #1
attributes #0 = { nounwind readnone }
attributes #1 = { nounwind }
!dx.shaderModel = !{!0}
!dx.version = !{!10}
!dx.valver = !{!11}
!dx.entryPoints = !{!1}
!0 = !{!"ms", i32 6, i32 5}
!10 = !{i32 1, i32 5}
!11 = !{i32 1, i32 9}
!1 = !{void ()* @main, !"main", !2, null, !7}
!2 = !{null, !3, null}
!3 = !{!4, !5}
!4 = !{i32 0, !"SV_Position", i8 9, i8 3, !6, i8 4, i32 1, i8 4, i32 0, i8 0, null}
!5 = !{i32 1, !"NORMAL", i8 9, i8 0, !6, i8 2, i32 1, i8 3, i32 1, i8 0, null}
!6 = !{i32 0}
!7 = !{i32 0, i64 0, i32 9, !8}
!8 = !{!9, i32 64, i32 126, i32 2, i32 0}
!9 = !{i32 32, i32 1, i32 1}
)IR";

void TestStaticTopo() {
    using mh::dxil::AnalyzeStaticTopologyEligibility;
    using mh::dxil::AnalyzeStaticTopologyEligibilityFromDxbc;
    using mh::dxil::StaticTopologyInfo;

    // 1. Fixture sintetico: excluye CBV camara, captura SRV y prim count const.
    {
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(kSynthStaticMs);
        Check(info.eligible, "static_topo synth eligible");
        Check(!info.blocker.has_value(), "static_topo synth no blocker");
        Check(info.srv_bindings.size() == 1 && info.srv_bindings[0].first == 0u &&
                  info.srv_bindings[0].second == 2u,
              "static_topo synth srv_bindings == {(0,2)}");
        Check(info.cbv_bindings.empty(), "static_topo synth excludes camera CBV b0");
        Check(info.const_prim_count.has_value() && *info.const_prim_count == 96u,
              "static_topo synth const_prim_count == 96");
        Check(info.max_verts == 64u, "static_topo synth max_verts == 64");
        Check(info.max_prims == 126u, "static_topo synth max_prims == 126");
        Check(!info.uses_group_id, "static_topo synth uses_group_id false");
    }

    // 2. UAV en el slice de topologia.
    {
        const std::string uavMs = ReplaceOnce(
            kSynthStaticMs, "%dx.types.ResBind { i32 2, i32 2, i32 0, i8 0 }",
            "%dx.types.ResBind { i32 2, i32 2, i32 0, i8 1 }");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(uavMs);
        Check(!info.eligible, "static_topo rejects UAV in slice");
        Check(info.blocker.has_value() && Contains(*info.blocker, "UAV"),
              "static_topo UAV blocker mentions UAV");
    }

    // 3. Payload de Amplification Shader.
    {
        const std::string asMs = ReplaceOnce(
            kSynthStaticMs, "!6 = !{!8, i32 64, i32 126, i32 2, i32 0}",
            "!6 = !{!8, i32 64, i32 126, i32 2, i32 16}");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(asMs);
        Check(!info.eligible, "static_topo rejects AS payload");
        Check(info.blocker.has_value() && Contains(*info.blocker, "payload"),
              "static_topo payload blocker mentions payload");
    }

    // 4. Topologia no-triangle (LINE).
    {
        const std::string lineMs = ReplaceOnce(
            kSynthStaticMs, "!6 = !{!8, i32 64, i32 126, i32 2, i32 0}",
            "!6 = !{!8, i32 64, i32 126, i32 1, i32 0}");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(lineMs);
        Check(!info.eligible, "static_topo rejects LINE topology");
        Check(info.blocker.has_value() && Contains(*info.blocker, "non-triangle"),
              "static_topo LINE blocker mentions non-triangle");
    }

    // 5. No es mesh shader.
    {
        const std::string asShader = ReplaceOnce(kSynthStaticMs, "!\"ms\"", "!\"as\"");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(asShader);
        Check(!info.eligible, "static_topo rejects non-MS shader");
        Check(info.blocker.has_value() && Contains(*info.blocker, "not a mesh shader"),
              "static_topo non-MS blocker");
    }

    // 6. getMeshPayload en el cuerpo.
    {
        const std::string payloadMs = ReplaceOnce(
            kSynthStaticMs, "  ret void\n",
            "  %pl = call i32 @dx.op.getMeshPayload.i32(i32 167)\n  ret void\n");
        const StaticTopologyInfo info = AnalyzeStaticTopologyEligibility(payloadMs);
        Check(!info.eligible, "static_topo rejects getMeshPayload");
        Check(info.blocker.has_value() && Contains(*info.blocker, "payload"),
              "static_topo getMeshPayload blocker mentions payload");
    }

    // 7. Fixtures reales (opcionales; no fallar si no estan presentes).
    {
        static const char* kSamples[] = {"MeshletRender", "MeshletInstancing"};
        for (const char* sample : kSamples) {
            const std::string rel =
                std::string("samples_validation/run/") + sample + "/bin/MeshletMS.cso";
            const std::string path = FindExisting({
                std::string("build/") + rel,
                rel,
                std::string("build/verify_hito8b/t0_") + sample + "/bin/MeshletMS.cso",
                std::string("verify_hito8b/t0_") + sample + "/bin/MeshletMS.cso",
            });
            if (path.empty()) continue;
            const std::vector<uint8_t> bytes = ReadFileBytes(path);
            if (bytes.empty()) continue;
            const StaticTopologyInfo info = AnalyzeStaticTopologyEligibilityFromDxbc(bytes);
            Check(info.eligible, "static_topo sample eligible");
            Check(info.max_verts == 64u, "static_topo sample max_verts == 64");
            Check(info.max_prims == 126u, "static_topo sample max_prims == 126");
        }
    }
    {
        const std::string path = FindExisting({
            "build/hito6_prof/ms_game.dxil",
            "hito6_prof/ms_game.dxil",
            "build/lazy_evidence/ms_game.dxil",
            "lazy_evidence/ms_game.dxil",
            "build/bench/ref/refrun/ms_game.dxil",
            "bench/ref/refrun/ms_game.dxil",
        });
        if (!path.empty()) {
            const std::vector<uint8_t> bytes = ReadFileBytes(path);
            if (!bytes.empty()) {
                const StaticTopologyInfo info = AnalyzeStaticTopologyEligibilityFromDxbc(bytes);
                Check(info.eligible, "static_topo ms_game eligible");
                Check(info.srv_bindings.empty(), "static_topo ms_game srv_bindings empty");
                Check(info.cbv_bindings.empty(), "static_topo ms_game cbv_bindings empty");
                Check(info.uses_group_id, "static_topo ms_game uses_group_id");
                Check(!info.const_prim_count.has_value(),
                      "static_topo ms_game const_prim_count None");
                Check(info.max_verts == 64u, "static_topo ms_game max_verts == 64");
                Check(info.max_prims == 98u, "static_topo ms_game max_prims == 98");
            }
        }
    }
}

void TestConvertMsToVs() {
    using mh::dxil::ir::ConvertMsToVs;
    using mh::dxil::ir::VsConvertResult;

    // 1. max_verts potencia de 2 (64): lshr/and + ruta magica + DCE + phis.
    {
        const VsConvertResult res = ConvertMsToVs(kMsMagicLith, true);
        const std::string& ll = res.ll;
        Check(Contains(ll, "emu.fdiv:"), "VS contains emu.fdiv block");
        Check(Contains(ll, "emu.sdiv:"), "VS contains emu.sdiv block");
        Check(Contains(ll, "emu.djoin:"), "VS contains emu.djoin block");
        Check(Contains(ll, "rawBufferLoad.i32(i32 139, %dx.types.Handle %emu.args, i32 16,"),
              "VS loads packed magic divisors at offset 16");
        Check(Contains(ll, "%emu.g = lshr i32 %emu.vid, 6"),
              "max_verts=64 uses lshr by 6");
        Check(Contains(ll, "%emu.t = and i32 %emu.vid, 63"),
              "max_verts=64 uses and 63");
        Check(!Contains(ll, "udiv i32 %emu.vid"), "max_verts=64 emits no udiv vid");
        Check(!Contains(ll, "urem i32 %emu.vid"), "max_verts=64 emits no urem vid");
        Check(!Contains(ll, "%emu.q = udiv i32 %emu.g, %emu.dimx"),
              "old udiv path removed from fast block");
        Check(!Contains(ll, "%emu.cx = urem i32 %emu.g, %emu.dimx"),
              "old urem path removed from fast block");
        // DCE: %dead solo lo usaba emitIndices (eliminado).
        Check(!Contains(ll, "%dead"), "DCE removes dead instruction %dead");
        Check(!Contains(ll, "urem i32 %tid, 7"), "DCE removes dead urem");
        // Codigo vivo permanece (storeOutput, ret, phis y redireccion).
        Check(Contains(ll, "@dx.op.storeOutput.f32"), "VS keeps storeOutput calls");
        Check(Contains(ll, "ret void"), "VS keeps ret void");
        Check(Contains(ll, "%emu.cx = phi i32"), "VS keeps emu.cx phi");
        Check(Contains(ll, "%emu.cy = phi i32"), "VS keeps emu.cy phi");
        Check(Contains(ll, "%emu.cz = phi i32"), "VS keeps emu.cz phi");
        Check(Contains(ll, "[ 1, %emu.djoin ]"),
              "original phi incoming %0 redirected to %emu.djoin");
        Check(!Contains(ll, "[ 1, %0 ]"), "original phi no longer references %0");
        // Renombrado de etiquetas numericas para LLVM 3.7.
        Check(Contains(ll, "emu.l10:"), "numeric label 10 renamed to emu.l10");
        Check(Contains(ll, "emu.l12:"), "numeric label 12 renamed to emu.l12");
        Check(!Contains(ll, "; <label>:10"), "no unnamed numeric labels remain");
        Check(res.nan_sanitized, "sanitize=true marks nan_sanitized");

#ifdef MESH_HYBRID_TEST_WITH_DXIL
        // Ensamblado/validacion DXC del VS generado.
        {
            std::vector<uint8_t> blob;
            std::string err;
            const std::int32_t hr = mh::dxil::dxc::Assemble(ll, &blob, &err);
            if (hr != 0) {
                std::fprintf(stderr, "Assemble VS failed: 0x%08x %s\n",
                             static_cast<unsigned int>(hr), err.c_str());
            }
            Check(hr == 0 && !blob.empty(), "generated VS assembles/validates with DXC");
        }
#endif
    }

    // 2. max_verts no potencia de 2 (48): udiv/mul/sub.
    {
        const std::string ms48 = ReplaceOnce(
            kMsMagicLith, "!8 = !{!9, i32 64, i32 126, i32 2, i32 0}",
            "!8 = !{!9, i32 48, i32 126, i32 2, i32 0}");
        const VsConvertResult res = ConvertMsToVs(ms48, false);
        const std::string& ll = res.ll;
        Check(Contains(ll, "%emu.g = udiv i32 %emu.vid, 48"),
              "max_verts=48 uses udiv 48");
        Check(Contains(ll, "%emu.gm = mul i32 %emu.g, 48"),
              "max_verts=48 uses mul 48");
        Check(Contains(ll, "%emu.t = sub i32 %emu.vid, %emu.gm"),
              "max_verts=48 uses sub vid-gm");
        Check(!res.nan_sanitized, "sanitize=false does not mark nan_sanitized");
    }
}

}  // namespace

int test_hito9_dxil_main() {
    g_failures = 0;
    TestStaticTopo();
    TestConvertMsToVs();
    if (g_failures == 0) {
        std::printf("test_hito9_dxil: OK\n");
    }
    return g_failures;
}
