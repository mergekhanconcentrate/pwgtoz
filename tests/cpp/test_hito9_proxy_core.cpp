// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias Hito 9 (proxy core, paridad con Hito 6 Rust):
//  - PackFastUdivMagic: magia exacta de division unsigned 32 bits para
//    0 <= g <= 32767 y d <= 65535 (q y r exactos).
//  - Tope L2 de 2 MiB en TryAllocScratchSlot (solo rama index-only FAST).
#include <cstdint>
#include <cstdio>
#include <vector>

#include "../../src/proxy/emu_logic.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito9_proxy_core: %s\n", what);
        ++g_failures;
    }
}

}  // namespace

int test_hito9_proxy_core_main() {
    g_failures = 0;

    using namespace mh::emu;

    // 1. PackFastUdivMagic: limites y exhaustivo g in 0..=32767.
    Check(PackFastUdivMagic(0u) == 0u, "pack magic d=0 -> 0");
    Check(PackFastUdivMagic(65536u) == 0u, "pack magic d=65536 -> 0");
    Check(PackFastUdivMagic(0xFFFFFFFFu) == 0u, "pack magic d=u32max -> 0");

    const uint32_t divisors[] = {1u,     2u,     3u,     5u,     7u,     8u,     9u,     13u,
                                 14u,    16u,    27u,    30u,    31u,    32u,    63u,    64u,
                                 65u,    127u,   128u,   255u,   256u,   1000u,  3264u,  4097u,
                                 32767u, 32768u, 32769u, 65534u, 65535u};
    for (uint32_t d : divisors) {
        const uint32_t packed = PackFastUdivMagic(d);
        Check(packed != 0u, "pack magic nonzero for valid d");
        const uint32_t m = packed & 0xFFFFFu;
        const uint32_t s = packed >> 20;
        bool exact = true;
        for (uint32_t g = 0u; g <= 32767u; ++g) {
            const uint32_t q = (g * m) >> s;
            const uint32_t r = g - q * d;
            if (q != g / d || r != g % d) {
                exact = false;
                break;
            }
        }
        Check(exact, "pack magic exact quotient/remainder for all g<=32767");
    }

    // 2. Tope L2 de 2 MiB en TryAllocScratchSlot (rama index-only FAST).
    constexpr uint64_t kCap = 256ull << 20;
    constexpr uint64_t kLayoutTotal = (256ull << 20) + (2ull << 20);
    constexpr uint64_t kStride = 2ull << 20;
    constexpr uint64_t kTotal = kLayoutTotal + 63ull * kStride;

    {
        // 32 slots de 64 KiB llenan exactamente los 2 MiB; el siguiente se rechaza
        // por el tope L2 (no por maxSlots=64).
        std::vector<ScratchSlotAlloc> allocs;
        bool allOk = true;
        for (uint32_t i = 0u; i < 32u; ++i) {
            ScratchSlotAlloc a{};
            const bool ok = TryAllocScratchSlot(allocs.data(), allocs.size(), 64u, kStride, kTotal,
                                                kLayoutTotal, 65536ull, kCap, 0ull, true, a);
            if (!ok || a.baseOffset != static_cast<uint64_t>(i) * 65536ull) allOk = false;
            allocs.push_back(a);
        }
        Check(allOk, "fast L2: 32 x 64 KiB accepted up to exact 2 MiB");
        ScratchSlotAlloc extra{};
        Check(!TryAllocScratchSlot(allocs.data(), allocs.size(), 64u, kStride, kTotal, kLayoutTotal,
                                   65536ull, kCap, 0ull, true, extra),
              "fast L2: next slot rejected at 2 MiB cap");
    }

    {
        // Slots de 1 MiB: 2 aceptados (2 MiB), el tercero rechazado.
        std::vector<ScratchSlotAlloc> allocs;
        ScratchSlotAlloc a0{};
        ScratchSlotAlloc a1{};
        Check(TryAllocScratchSlot(allocs.data(), allocs.size(), 64u, kStride, kTotal, kLayoutTotal,
                                  (1ull << 20), kCap, 0ull, true, a0) &&
                  a0.baseOffset == 0ull,
              "fast L2: 1 MiB slot 0 accepted");
        allocs.push_back(a0);
        Check(TryAllocScratchSlot(allocs.data(), allocs.size(), 64u, kStride, kTotal, kLayoutTotal,
                                  (1ull << 20), kCap, 0ull, true, a1) &&
                  a1.baseOffset == (1ull << 20),
              "fast L2: 1 MiB slot 1 accepted at exact boundary");
        allocs.push_back(a1);
        ScratchSlotAlloc a2{};
        Check(!TryAllocScratchSlot(allocs.data(), allocs.size(), 64u, kStride, kTotal, kLayoutTotal,
                                   (1ull << 20), kCap, 0ull, true, a2),
              "fast L2: 1 MiB slot 2 rejected beyond 2 MiB");
    }

    {
        // La rama no-index-only (FALLBACK) no aplica el tope L2: supera 2 MiB.
        constexpr uint64_t kFbStride = 1ull << 20;
        std::vector<ScratchSlotAlloc> allocs;
        bool allOk = true;
        for (uint32_t i = 0u; i < 4u; ++i) {
            ScratchSlotAlloc a{};
            const bool ok = TryAllocScratchSlot(allocs.data(), allocs.size(), 8u, kFbStride, kTotal,
                                                kLayoutTotal, kFbStride, kFbStride, 0ull, false, a);
            if (!ok || a.baseOffset != static_cast<uint64_t>(i) * kFbStride) allOk = false;
            allocs.push_back(a);
        }
        Check(allOk, "fallback: 4 x 1 MiB accepted beyond 2 MiB L2 cap");
        Check(!allocs.empty() && allocs.back().baseOffset == 3ull * kFbStride,
              "fallback: baseOffset beyond 2 MiB exact");
    }

    if (g_failures == 0) {
        std::printf("test_hito9_proxy_core: OK\n");
    }
    return g_failures;
}
