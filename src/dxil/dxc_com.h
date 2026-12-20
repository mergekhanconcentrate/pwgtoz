// src/dxil/dxc_com.h — DXC por COM (dxcompiler.dll + dxil.dll, sin procesos).
// Interno de mesh_dxil.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mh::dxil::dxc {

// Todas devuelven HRESULT (0 = S_OK) y no lanzan; hierven a E_FAIL si no hay DXC.
std::int32_t Disassemble(const std::vector<uint8_t>& container, std::string* out_ll, std::string* err);
std::int32_t Assemble(const std::string& ll, std::vector<uint8_t>* out_blob, std::string* err);
std::int32_t CompileHlsl(const std::string& hlsl, const std::wstring& target,
                         std::vector<uint8_t>* out_blob, std::string* err);

}  // namespace mh::dxil::dxc
