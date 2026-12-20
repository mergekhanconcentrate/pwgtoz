// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Helpers de aritmetica segura (sin desbordamiento de 32/64 bits) usados por
// track.cpp y cubiertos por tests/cpp.
#pragma once

#include <cstdint>

namespace mh {
namespace track {

// true si [offset, offset+num) cabe en [0, cap]. Aritmetica en 64 bits para
// que offset+num no envuelva aunque ambos sean UINT32_MAX.
inline bool ConstRangeOk(uint32_t offset, uint32_t num, uint32_t cap) {
    const uint64_t end = (uint64_t)offset + (uint64_t)num;
    return end <= (uint64_t)cap;
}

// x*y*z con saturacion a UINT64_MAX (groups de DispatchMesh: x,y,z son UINT).
inline uint64_t GroupsMul3(uint32_t x, uint32_t y, uint32_t z) {
    const uint64_t a = (uint64_t)x * (uint64_t)y;  // (2^32-1)^2 < 2^64: no desborda
    if (a == 0 || z == 0) return 0;
    if (a > UINT64_MAX / (uint64_t)z) return UINT64_MAX;
    return a * (uint64_t)z;
}

// true si base+offset no envuelve en 64 bits (y base != 0).
inline bool VaAddOk(uint64_t base, uint64_t offset, uint64_t& out) {
    if (!base) return false;
    if (offset > UINT64_MAX - base) return false;
    out = base + offset;
    return true;
}

}  // namespace track
}  // namespace mh
