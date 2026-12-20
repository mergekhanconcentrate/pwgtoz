// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
#include "sha256.h"

#include <cstring>

namespace mh {
namespace {

constexpr uint32_t kK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t Rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void Compress(uint32_t st[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)blk[i * 4] << 24 | (uint32_t)blk[i * 4 + 1] << 16 | (uint32_t)blk[i * 4 + 2] << 8 |
               (uint32_t)blk[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + kK[i] + w[i];
        uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    st[0] += a, st[1] += b, st[2] += c, st[3] += d, st[4] += e, st[5] += f, st[6] += g, st[7] += h;
}

}  // namespace

Sha256 Sha256Sum(const void* data, size_t len) {
    // B7: no aceptar puntero nulo con longitud > 0 (devolver hash cero).
    if (!data && len) return Sha256{};
    uint32_t st[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    const uint8_t* p = (const uint8_t*)data;
    size_t off = 0;
    while (len - off >= 64) {
        Compress(st, p + off);
        off += 64;
    }
    uint8_t tail[128];
    size_t rem = len - off;
    if (rem) std::memcpy(tail, p + off, rem);
    tail[rem] = 0x80;
    size_t total = (rem + 1 <= 56) ? 64 : 128;
    std::memset(tail + rem + 1, 0, total - rem - 1);
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; ++i) tail[total - 1 - i] = (uint8_t)(bits >> (8 * i));
    Compress(st, tail);
    if (total == 128) Compress(st, tail + 64);
    Sha256 out{};
    for (int i = 0; i < 8; ++i) {
        out.bytes[i * 4] = (uint8_t)(st[i] >> 24);
        out.bytes[i * 4 + 1] = (uint8_t)(st[i] >> 16);
        out.bytes[i * 4 + 2] = (uint8_t)(st[i] >> 8);
        out.bytes[i * 4 + 3] = (uint8_t)(st[i]);
    }
    return out;
}

std::string HexLower(const uint8_t* data, size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        s[i * 2] = kHex[data[i] >> 4];
        s[i * 2 + 1] = kHex[data[i] & 15];
    }
    return s;
}

std::string Sha256Hex(const void* data, size_t len) {
    Sha256 d = Sha256Sum(data, len);
    return HexLower(d.bytes, sizeof(d.bytes));
}

uint64_t Sha256First8Le(const void* data, size_t len) {
    const Sha256 d = Sha256Sum(data, len);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(d.bytes[i]) << (8 * i);
    return v;
}

uint64_t Fnv1a64(const void* data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ull;
    if (!data || !len) return h;
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

}  // namespace mh
