// Pruebas unitarias Hito 8A: Barrier Fusion + asignador de anillo scratch multi-slot.
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "../../src/proxy/emu_logic.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito8_barrier_fusion: %s\n", what);
        ++g_failures;
    }
}

}  // namespace

int test_hito8_barrier_fusion_main() {
    g_failures = 0;

    using namespace mh::emu;

    // 1. Parsing MESH_HYBRID_BARRIER_FUSION.
    Check(BarrierFusionEnabledFromEnv(nullptr, false), "default absent == enabled");
    Check(BarrierFusionEnabledFromEnv("", true), "empty == enabled");
    Check(BarrierFusionEnabledFromEnv("auto", true), "auto == enabled");
    Check(BarrierFusionEnabledFromEnv("AUTO", true), "AUTO == enabled");
    Check(BarrierFusionEnabledFromEnv("on", true), "on == enabled");
    Check(BarrierFusionEnabledFromEnv("1", true), "1 == enabled");
    Check(!BarrierFusionEnabledFromEnv("off", true), "off == disabled");
    Check(!BarrierFusionEnabledFromEnv("OFF", true), "OFF == disabled");
    Check(!BarrierFusionEnabledFromEnv("0", true), "0 == disabled");
    Check(!BarrierFusionEnabledFromEnv("false", true), "false == disabled");

    // 2. FAST tight-packing inside scratch ring.
    constexpr uint64_t kCap = 256ull << 20;
    constexpr uint64_t kLayoutTotal = (256ull << 20) + (2ull << 20);
    constexpr uint64_t kStride = 2ull << 20;
    constexpr uint64_t kTotal = kLayoutTotal + 31ull * kStride;

    std::vector<ScratchSlotAlloc> fastAllocs;
    for (uint32_t i = 0; i < 32u; ++i) {
        ScratchSlotAlloc a{};
        const bool ok = TryAllocScratchSlot(fastAllocs.data(), fastAllocs.size(), 32u, kStride, kTotal,
                                            kLayoutTotal, 65536ull, kCap, 0ull, true, a);
        Check(ok, "fast slot alloc ok");
        Check(a.slot == i, "fast slot index sequential");
        Check(a.baseOffset == static_cast<uint64_t>(i) * 65536ull, "fast tight packing baseOffset");
        Check(a.vtxLo == 0ull && a.vtxHi == 0ull, "fast index-only has no vertex range");
        fastAllocs.push_back(a);
    }
    // Slot 32 must be rejected (maxSlots=32).
    {
        ScratchSlotAlloc extra{};
        Check(!TryAllocScratchSlot(fastAllocs.data(), fastAllocs.size(), 32u, kStride, kTotal,
                                   kLayoutTotal, 65536ull, kCap, 0ull, true, extra),
              "fast rejects beyond maxSlots");
    }
    // Zero usedIdxBytes must be rejected.
    {
        ScratchSlotAlloc zero{};
        Check(!TryAllocScratchSlot(nullptr, 0u, 32u, kStride, kTotal, kLayoutTotal, 0ull, kCap, 0ull, true, zero),
              "rejects zero usedIdxBytes");
    }

    // 3. FALLBACK stride & overlap check.
    std::vector<ScratchSlotAlloc> fbAllocs;
    {
        ScratchSlotAlloc fb0{};
        Check(TryAllocScratchSlot(fbAllocs.data(), fbAllocs.size(), 32u, 4096ull, kTotal,
                                  kLayoutTotal, 2048ull, 2048ull, 2048ull, false, fb0),
              "fb0 alloc ok");
        Check(fb0.baseOffset == 0ull && fb0.idxLo == 0ull && fb0.idxHi == 2048ull &&
                  fb0.vtxLo == 2048ull && fb0.vtxHi == 4096ull,
              "fb0 ranges exact");
        fbAllocs.push_back(fb0);

        ScratchSlotAlloc fb1{};
        Check(TryAllocScratchSlot(fbAllocs.data(), fbAllocs.size(), 32u, 4096ull, kTotal,
                                  kLayoutTotal, 2048ull, 2048ull, 2048ull, false, fb1),
              "fb1 alloc ok");
        Check(fb1.baseOffset == 4096ull, "fb1 stride exact");

        // Reject if usedIdxBytes > slotStride.
        ScratchSlotAlloc tooBig{};
        Check(!TryAllocScratchSlot(fbAllocs.data(), fbAllocs.size(), 32u, 4096ull, kTotal,
                                   kLayoutTotal, 8192ull, 8192ull, 0ull, false, tooBig),
              "fb rejects usedIdxBytes > slotStride");

        // Reject if idx range overlaps previous vtx range.
        ScratchSlotAlloc overlap{};
        Check(!TryAllocScratchSlot(fbAllocs.data(), fbAllocs.size(), 32u, 2048ull, kTotal,
                                   kLayoutTotal, 2048ull, 2048ull, 1024ull, false, overlap),
              "fb rejects overlapping range");
    }

    // 3b. Hito 8B: 32 disjoint FALLBACK slots with dynamic stride align256(max(usedIdx, usedVtx)).
    {
        constexpr uint64_t kGroups = 4ull;
        constexpr uint64_t kMaxPrims = 126ull;
        constexpr uint64_t kMaxVerts = 64ull;
        constexpr uint64_t kVertexBytes = 36ull;  // Tier-1 packed MeshletRender
        constexpr uint64_t kIdxRegion = 64ull << 20;  // realistic FALLBACK idx_region
        const uint64_t usedIdx = ((kGroups * kMaxPrims * 12ull) + 255ull) & ~255ull;
        const uint64_t usedVtx = kGroups * kMaxVerts * kVertexBytes;
        const uint64_t dynStride = (((usedIdx > usedVtx) ? usedIdx : usedVtx) + 255ull) & ~255ull;
        const uint64_t dynTotal = kLayoutTotal + 31ull * dynStride;
        std::vector<ScratchSlotAlloc> dynAllocs;
        for (uint32_t i = 0; i < 32u; ++i) {
            ScratchSlotAlloc a{};
            Check(TryAllocScratchSlot(dynAllocs.data(), dynAllocs.size(), 32u, dynStride, dynTotal,
                                      kLayoutTotal, usedIdx, kIdxRegion, usedVtx, false, a),
                  "fb 32-slot dynamic stride alloc ok");
            Check(a.baseOffset == static_cast<uint64_t>(i) * dynStride, "fb dynamic baseOffset exact");
            Check(a.idxHi <= a.vtxLo && a.vtxHi - a.vtxLo == usedVtx, "fb dynamic vtx range exact");
            dynAllocs.push_back(a);
        }
        ScratchSlotAlloc extra{};
        Check(!TryAllocScratchSlot(dynAllocs.data(), dynAllocs.size(), 32u, dynStride, dynTotal,
                                   kLayoutTotal, usedIdx, usedIdx, usedVtx, false, extra),
              "fb dynamic rejects slot 32");
    }

    // 4. PlanCsEmissionOrder: stable grouping vs strict order with game UAV.
    {
        std::vector<std::pair<uint64_t, uintptr_t>> keys = {
            {20ull, 0x200u},
            {10ull, 0x100u},
            {20ull, 0x200u},
            {10ull, 0x100u},
        };
        const std::vector<size_t> grouped = PlanCsEmissionOrder(keys, false);
        Check(grouped.size() == 4u && grouped[0] == 1u && grouped[1] == 3u &&
                  grouped[2] == 0u && grouped[3] == 2u,
              "PlanCsEmissionOrder groups stably");

        const std::vector<size_t> strict = PlanCsEmissionOrder(keys, true);
        Check(strict.size() == 4u && strict[0] == 0u && strict[1] == 1u &&
                  strict[2] == 2u && strict[3] == 3u,
              "PlanCsEmissionOrder preserves strict order with game UAV");
    }

    if (g_failures == 0) {
        std::printf("test_hito8_barrier_fusion: OK\n");
    }
    return g_failures;
}
