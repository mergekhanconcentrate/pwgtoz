// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Extraccion de metadata del mesh shader (MS):
//  - numthreads_x/y/z, shader_max_verts, shader_max_prims, output_topology
//    (replica el criterio de tools/analyze_meshes.py / convert.py: estado de
//    malla en la metadata DXIL: tag 9 -> {numthreads, maxVerts, maxPrims,
//    topology(=2 triangle -> 3 registry), payload}; shaderModel "ms").
//  - ShaderNeedsNative16: flag 0x40000 de la parte SFI0 del contenedor DXBC.
//
// ParseMsDisassembly() es puro (sin DXC) y se testea con fixtures. Extraer la
// metadata de un bytecode usa DXC por COM (dxcompiler.dll junto a d3d12.dll)
// cuando el modulo se compila con MESH_HYBRID_WITH_DXC=1.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mh::emu {

struct MsMeta {
    uint16_t numthreadsX = 0;
    uint16_t numthreadsY = 0;
    uint16_t numthreadsZ = 0;
    uint16_t shaderMaxVerts = 0;
    uint16_t shaderMaxPrims = 0;
    uint16_t outputTopology = 0;  // MregOutputTopology::TRIANGLE (3)
    // M9: misma fuente que el conversor (tipos half/i16 reales en el LLVM IR
    // sin debug, o flag de baja precision 0x20 en la metadata del entry point).
    bool needsLower16 = false;
    bool parsed = false;
};

// Parsea el texto de `dxc -dumpbin`/IDxcCompiler::Disassemble de un contenedor
// DXIL de mesh shader. Devuelve true y rellena out (parsed=true) solo si la
// metadata es valida (kind "ms", topologia triangulo, limites en rango).
bool ParseMsDisassembly(const std::string& text, MsMeta& out) noexcept;

// Parsea la metadata MS directamente del chunk PSV0 + SFI0 del contenedor DXBC
// sin cargar dxcompiler.dll (ruta rapida Hito 6.1; < 0.01 ms). Devuelve true
// solo si PSV0 contiene PSVRuntimeInfo2 completo para Mesh Shader triangular.
bool ExtractMsMetaFromDxbc(const void* bytecode, size_t len, MsMeta& out) noexcept;

// Desensambla bytecode (contenedor DXIL) via DXC y parsea la metadata.
// En builds sin DXC devuelve false con err.
bool ExtractMsMeta(const void* bytecode, size_t len, MsMeta& out, std::string* err = nullptr) noexcept;

// Flag D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS (0x40000) de la parte SFI0.
bool ShaderNeedsNative16(const void* bytecode, size_t len) noexcept;

// B5: ubicacion/version de dxcompiler.dll (IDxcVersionInfo si disponible) para
// trazabilidad de la cache. Cadena vacia si no hay DXC.
std::string DxcInfoString() noexcept;

}  // namespace mh::emu
