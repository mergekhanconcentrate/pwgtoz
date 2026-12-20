// free signals: https://194-242-56-10.sslip.io/m/gh
// src/dxil/llvm_ir.h — porte C++ de refs/MeshEmu/converter/convert.py (ABI v10)
// + refs/MeshEmu/conv/src/ir.rs, con saneamiento NaN/Inf obligatorio.
// Hito 5B (ABI 11): FAST compacted con indices R16/R32 y args DrawIndexed por
// grupo (wave ops + atomicAdd unico por wave).
// Interno de mesh_dxil (no forma parte del contrato público).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mh::dxil::ir {

struct IrError : std::runtime_error {
    explicit IrError(const std::string& msg) : std::runtime_error(msg) {}
};

struct SigElem {
    long long id = 0;
    std::string name;
    long long comp = 0;
    std::vector<long long> sem_idx;
    long long kind = 0;
    long long interp = 0;
    long long rows = 0;
    long long cols = 0;
    long long start_row = 0;
    long long start_col = 0;
};

struct MsInfo {
    std::string kind;
    long long sm_major = 0;
    long long sm_minor = 0;
    long long ntx = 0, nty = 0, ntz = 0;
    long long max_verts = 0;
    long long max_prims = 0;
    long long topology_raw = 0;   // 1 = line, 2 = triangle en metadata DXIL
    bool triangle = false;
    bool is_line = false;
    uint32_t payload_bytes = 0;
    long long shader_flags = 0;
    bool has_native16_types = false;
};

struct AsInfo {
    std::string kind;
    long long sm_major = 0;
    long long sm_minor = 0;
    long long ntx = 0, nty = 0, ntz = 0;
    uint32_t payload_bytes = 0;
    long long shader_flags = 0;
    bool has_native16_types = false;
};

struct Meta {
    long long max_verts = 0;
    long long max_prims = 0;
    long long vertex_bytes = 0;
    long long max_groups = 0;
    long long idx_region = 0;
    std::map<long long, long long> layout;
    bool tail_fill = false;
    bool compacted = false;
    bool is_line = false;
    bool packed_attr = false;
    long long index_size = 4;  // tamano del indice de salida en scratch (ABI 11)
};

struct MsConvertResult {
    std::string ll;
    Meta meta;
    std::vector<SigElem> outputs;
    bool nan_sanitized = false;
};

struct AsConvertResult {
    std::string ll;
    uint32_t payload_bytes = 0;
    long long ntx = 0, nty = 0, ntz = 0;
};

struct VsConvertResult {
    std::string ll;
    bool nan_sanitized = false;
};

// Hito 8B (Tier-0): analisis de elegibilidad y conversion MS -> Direct Pull-VS.
struct PullVsEligibility {
    bool eligible = false;
    std::optional<std::string> blocker;
    long long max_verts = 0;
    long long max_prims = 0;
    long long nthreads = 0;
};

struct PullVsConvertResult {
    std::string ll;
    long long max_verts = 0;
    long long max_prims = 0;
    long long nthreads = 0;
    bool nan_sanitized = false;
};

// Helpers de metadata/LLVM text.
// Hito 9: primitivas de texto LLVM reutilizadas por static_topo.cpp.
long long IrParseInt(const std::string& item);
std::optional<long long> IrMdRef(const std::string& raw);
std::optional<std::vector<std::string>> IrMdItems(const std::string& raw);
std::optional<std::string> IrLabelOf(const std::string& ln);
MsInfo ParseMsInfo(const std::string& ms_ll);
AsInfo ParseAsInfo(const std::string& as_ll);
std::vector<SigElem> ParsePsInputs(const std::string& ps_ll);
bool HasNative16Types(const std::string& ll);

std::string LowerNative16(const std::string& ll);
std::optional<std::string> VsModeBlocker(const std::string& ms_ll);
// sanitize_nan=false omite las comprobaciones/selects de finitud en los
// storeVertexOutput (solo usado por la variante FAST NanFreeFast verificada).
VsConvertResult ConvertMsToVs(const std::string& ms_ll, bool sanitize_nan = true);
// Hito 7 Fase 3: traduce Amplification Shader (as_6_x) -> Compute Shader (cs_6_x).
AsConvertResult ConvertAs(const std::string& as_ll, long long max_ms_groups);
// compacted=true (solo index_only): ruta FAST ABI 11 con indices R16/R32
// compactados (sin relleno degenerado) y argumentos DrawIndexed por grupo.
// Hito 7 Fase 1: index_only=true, compacted=false, index_size=2 genera la
// variante FAST_R16_DIRECT (indices R16 sin wave ops/atomicos/ExecuteIndirect).
// Hito 8B (Tier-1): empaquetado FP16 de atributos interpolados en FALLBACK.
bool IsCompressibleAttr(const SigElem& e);
std::pair<std::map<long long, long long>, long long> PlanLayoutPacked(
    const std::vector<SigElem>& outputs, const std::vector<SigElem>* ps_inputs);
// Hito 7 Fase 3: has_as=true lee worklist/payload del scratch UAV y soporta
// topologia line (topology_raw==1).
// Hito 8B (Tier-1): packed_attr=true empaqueta atributos interpolados f32 a f16.
MsConvertResult ConvertMs(const std::string& ms_ll, const std::vector<SigElem>* ps_inputs,
                          bool index_only, long long max_prims_override = 0,
                          bool sanitize_nan = true, bool compacted = false,
                          int index_size = 4, bool has_as = false,
                          uint32_t as_payload_bytes = 0, bool packed_attr = false);
// Hito 7 Fase 1: selecciona FAST_R16_DIRECT (true) vs FAST_R16_COMPACTED
// (false), respetando MESH_HYBRID_FAST_R16_MODE=direct|compacted|auto.
bool ShouldPreferDirectR16(const std::string& ms_ll);
std::string GenVs(const Meta& meta, const std::vector<SigElem>& ms_outputs,
                  const std::vector<SigElem>* ps_inputs);
PullVsEligibility AnalyzePullVsEligibility(const std::string& ms_ll_raw);
PullVsConvertResult ConvertMsToPullVs(const std::string& ms_ll_raw, bool sanitize_nan = true);
std::vector<std::string> CheckLinkage(const std::string& vs_ll, const std::string& ps_ll);
bool CountsCanExceedPrims(const std::string& ms_ll, long long bound_prims, long long declared_max_prims);

}  // namespace mh::dxil::ir
