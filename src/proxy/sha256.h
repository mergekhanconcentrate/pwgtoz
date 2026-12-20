// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// SHA-256 puro C++20 (sin dependencias de Windows): reutilizable por el proxy
// y por los tests unitarios de tests/cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mh {

struct Sha256 {
    uint8_t bytes[32];
};

// SHA-256 (FIPS 180-4) de data[0..len).
Sha256 Sha256Sum(const void* data, size_t len);

// Minusculas, 64 caracteres hex.
std::string Sha256Hex(const void* data, size_t len);

// Primeros 8 bytes del digest SHA-256 interpretados como uint64 LE
// (mismo criterio que dxil::Sha256Hash64 / analyze_meshes.py sha256_first8_le).
uint64_t Sha256First8Le(const void* data, size_t len);

// Hex minusculas de un buffer arbitrario (prefijo "0x" opcional aparte).
std::string HexLower(const uint8_t* data, size_t len);

// Hash FNV-1a de 64 bits (solo para claves internas de throttle, no cripto).
uint64_t Fnv1a64(const void* data, size_t len);

}  // namespace mh
