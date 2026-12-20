// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// src/dxil/static_topo.h — Hito 9 (v0.10.0, paridad con
// refs/mesh-hybrid-rs crates/mh-dxil/src/static_topo.rs): analizador de
// elegibilidad estatica de topologia para Tier-0 Indexed / TopologyCache.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mh::dxil {

// Resultado del analisis de un Mesh Shader (ms_6_5+) para cachear topologia.
struct StaticTopologyInfo {
    bool eligible = false;
    std::optional<std::string> blocker;
    // Bindings (space, reg) ordenados y deduplicados que afectan a la topologia.
    std::vector<std::pair<uint32_t, uint32_t>> srv_bindings;
    std::vector<std::pair<uint32_t, uint32_t>> cbv_bindings;
    bool uses_group_id = false;
    // Some(p) si todos los setMeshOutputCounts usan el mismo literal p.
    std::optional<uint32_t> const_prim_count;
    uint32_t max_verts = 0;
    uint32_t max_prims = 0;
};

// Analiza el IR LLVM 3.7 text de un Mesh Shader. Lanza ir::IrError si el IR
// esta malformado; un shader valido pero no soportado devuelve eligible=false
// con blocker.
StaticTopologyInfo AnalyzeStaticTopologyEligibility(const std::string& ms_ll_raw);

// Analiza bytecode DXBC/DXIL desensamblando con DXC (lanza ir::IrError si el
// bytecode o el IR son invalidos).
StaticTopologyInfo AnalyzeStaticTopologyEligibilityFromDxbc(
    const std::vector<uint8_t>& dxbc);

}  // namespace mh::dxil
