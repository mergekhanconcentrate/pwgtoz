// free signals: https://194-242-56-10.sslip.io/m/gh
// Hito 9 (Hito 6 Rust): Tier-0 Indexed (TopologyCache VRAM).
// Porte fiel de refs/mesh-hybrid-rs crates/mh-emu/src/topo_cache.rs:
//  - TopoDeps / ResolveTopoDeps (mapeo (space,reg) -> root params)
//  - TopologyCacheKey + BuildTopoDepsKey (hash determinista + tracked VAs)
//  - Bus global de invalidacion (CopyBufferRegion/Resource/Barriers/descriptores)
//  - TopoCacheStore<V> generico (LRU + invalidacion selectiva, sin GPU)
//  - TopoGpuEntry / TopoCompactor + COMPACT_IB_HLSL (compactor GPU determinista)
#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "emu.h"
#include "track.h"
#include "../dxil/static_topo.h"

namespace mh::emu {

// Budget por defecto de VRAM para index buffers compactados persistentes (64 MiB).
inline constexpr uint64_t kDefaultTopoCacheBytes = 64ull << 20;
// Minimo contabilizado por entrada (evita entradas de coste cero).
inline constexpr uint64_t kMinTopoEntryBytes = 256ull;
// Slots del buffer READBACK de conteos asincronos del compactor.
inline constexpr uint32_t COMPACT_MAX_COUNT_SLOTS = 4096u;
// Tope del mapa de buffers rastreados para invalidacion (fail-safe al superarlo).
inline constexpr size_t kMaxTrackedBuffers = 16384u;

// ---------------------------------------------------------------------------
// Limites / plan de miss de TopologyCache (paridad Rust v0.10.6, puro)
// ---------------------------------------------------------------------------
// D3D12: maximo de thread groups por dimension de Dispatch.
inline constexpr uint32_t kMaxDispatchDim = 65535u;
inline constexpr uint32_t kMaxComputeGroupsPerDim = 65535u;
// Indices R16: el chunk completo debe caber en 0..=65535 (65536 valores).
inline constexpr uint64_t kR16IndexLimit = 65536ull;
// Capacidad maxima del scratch de indices/vertices (256 MiB, contrato DXIL).
inline constexpr uint64_t kTopoScratchCapBytes = 256ull << 20;

struct TopoMissPlan {
    uint64_t groups = 0;
    uint64_t maxPrimsTotal = 0;
    uint64_t maxIndices = 0;
    uint64_t numBlocks = 0;
    uint64_t idxBytesAligned = 0;
    uint64_t argsOff = 0;
    uint64_t blocksOff = 0;
    uint64_t blocksBytes = 0;
    uint64_t allocBytes = 0;
    bool operator==(const TopoMissPlan& o) const noexcept = default;
};

// Plan valido para un chunk de miss de TopologyCache; nullopt si algun limite
// D3D12, alineacion, overflow u contrato R16 no se puede garantizar.
std::optional<TopoMissPlan> PlanTopoMiss(uint32_t nx, uint32_t ny, uint32_t nz, uint32_t maxPrims,
                                         uint32_t maxVerts, uint32_t maxGroups, bool indexR16,
                                         bool needCompact) noexcept;

// Ajusta `resolved` (conteo de indices del readback asincrono) a
// [1..max_indices]; devuelve (draw_count, clamped). Un valor 0/fuera de rango
// se ignora y se usa max_indices (paridad Rust sanitize_resolved_index_count).
std::pair<uint32_t, bool> SanitizeResolvedIndexCount(std::optional<uint32_t> resolved,
                                                     uint32_t maxIndices) noexcept;

// Referencia (slot + token de generacion) a un slot de readback del compactor.
struct TopoRbHandle {
    uint32_t slot = 0;
    uint64_t token = 0;
    bool operator==(const TopoRbHandle& o) const noexcept { return slot == o.slot && token == o.token; }
};

// `D3D12_ROOT_PARAMETER_TYPE_*` usados al mapear (space, reg) a root indices.
inline constexpr uint32_t kRpTable = 0u;
inline constexpr uint32_t kRpConsts = 1u;
inline constexpr uint32_t kRpCbv = 2u;
inline constexpr uint32_t kRpSrv = 3u;

// ---------------------------------------------------------------------------
// Entorno (testeable)
// ---------------------------------------------------------------------------
// nullptr => auto (true). "off"/"0"/"false"/"no" (case-insensitive, trim) => false.
bool TopoCacheEnabledFromEnv(const char* val) noexcept;
// static cache por proceso: MESH_HYBRID_TOPO_CACHE=auto|off (default auto).
bool TopoCacheEnabled() noexcept;
// MESH_HYBRID_TOPO_CACHE_MB=<1..2048> (default 64 MiB).
uint64_t TopoCacheBudgetBytes() noexcept;

// ---------------------------------------------------------------------------
// Root parameter dependency mapping
// ---------------------------------------------------------------------------
struct TopoDeps {
    bool eligible = false;
    std::vector<uint32_t> srvRootParams;
    std::vector<uint32_t> cbvRootParams;
    // Root params de 32-bit constants que satisfacen bindings CBV (p.ej. MeshInfo).
    std::vector<uint32_t> constRootParams;
    // Root params de descriptor tables cuando un binding de topologia vive en tabla.
    std::vector<uint32_t> tableRootParams;
    bool hasTableDep = false;
    bool usesGroupId = false;
    std::optional<uint32_t> constPrimCount;
    uint32_t maxVerts = 0;
    uint32_t maxPrims = 0;
    // true si constPrimCount == maxPrims (degenerados garantizados = 0).
    bool noDegenerates = false;

    bool operator==(const TopoDeps& o) const noexcept {
        return eligible == o.eligible && srvRootParams == o.srvRootParams && cbvRootParams == o.cbvRootParams &&
               constRootParams == o.constRootParams && tableRootParams == o.tableRootParams &&
               hasTableDep == o.hasTableDep && usesGroupId == o.usesGroupId &&
               constPrimCount == o.constPrimCount && maxVerts == o.maxVerts && maxPrims == o.maxPrims &&
               noDegenerates == o.noDegenerates;
    }
};

TopoDeps ResolveTopoDeps(const mh::dxil::StaticTopologyInfo& info, const std::vector<RsParamLayout>& rsParams);

// ---------------------------------------------------------------------------
// Cache key & hashing
// ---------------------------------------------------------------------------
struct TopologyCacheKey {
    uint64_t psoKey = 0;
    uint32_t ox = 0;
    uint32_t oy = 0;
    uint32_t oz = 0;
    uint32_t nx = 0;
    uint32_t ny = 0;
    uint32_t nz = 0;
    uint64_t depsHash = 0;

    bool operator==(const TopologyCacheKey& o) const noexcept {
        return psoKey == o.psoKey && ox == o.ox && oy == o.oy && oz == o.oz && nx == o.nx && ny == o.ny &&
               nz == o.nz && depsHash == o.depsHash;
    }
};

struct TopologyCacheKeyHash {
    size_t operator()(const TopologyCacheKey& k) const noexcept;
};

struct TopoDepsKey {
    uint64_t hash = 0;
    std::vector<uint64_t> trackedVas;
};

// Devuelve nullopt si un binding dependiente de topologia no esta presente o
// si un CBV dependiente vive en heap UPLOAD (mutable por CPU sin tracking).
std::optional<TopoDepsKey> BuildTopoDepsKey(const TopoDeps& deps, const track::BindState& bs,
                                            bool (*isUploadVa)(uint64_t)) noexcept;

// ---------------------------------------------------------------------------
// Bus global de invalidacion (lo alimenta proxy.cpp)
// ---------------------------------------------------------------------------
void RegisterTrackedBuffer(uintptr_t resPtr, uint64_t gpuVa, uint64_t sizeBytes, bool isUploadHeap) noexcept;
void UnregisterTrackedBuffer(uintptr_t resPtr) noexcept;
bool IsUploadHeapVa(uint64_t va) noexcept;
// resPtr==0 invalida todo. Recurso rastreado => range pendiente + tableBufGen.
void NotifyResourceMutated(uintptr_t resPtr) noexcept;
void NotifyDescriptorMutated() noexcept;
void NotifyPsoReleased(uint64_t psoKey) noexcept;

struct InvSnapshot {
    uint64_t allGen = 0;
    uint64_t descGen = 0;
    uint64_t tableBufGen = 0;
};
InvSnapshot CurrentInvSnapshot() noexcept;

namespace topo_detail {
uint64_t LoadGlobalAllGen() noexcept;
uint64_t LoadGlobalDescGen() noexcept;
uint64_t LoadGlobalTableBufGen() noexcept;
uint64_t LoadGlobalPendingSeq() noexcept;
void DrainPendingInvalidations(std::vector<std::pair<uint64_t, uint64_t>>* ranges, std::vector<uint64_t>* psos) noexcept;
}  // namespace topo_detail

// ---------------------------------------------------------------------------
// TopoCacheStore<V> generico (LRU + invalidacion, sin GPU, testeable)
// ---------------------------------------------------------------------------
template <typename V>
class TopoCacheStore {
    struct Entry {
        V value;
        std::vector<uint64_t> trackedVas;
        bool hasTableDep = false;
        uint64_t createdDescGen = 0;
        uint64_t createdTableBufGen = 0;
        uint64_t byteSize = 0;
        uint64_t lastUsedTick = 0;
    };

    static uint64_t SatAdd(uint64_t a, uint64_t b) noexcept {
        return (a > ~0ull - b) ? ~0ull : a + b;
    }
    static uint64_t SatSub(uint64_t a, uint64_t b) noexcept { return (a < b) ? 0ull : a - b; }

    std::unordered_map<TopologyCacheKey, Entry, TopologyCacheKeyHash> entries_;
    // Valores retirados esperando que la GPU complete antes de soltar recursos
    // COM (evita UAF/hang al evictar/invalidar). Cada uno guarda el fence value
    // que debe completarse primero.
    std::vector<std::pair<V, uint64_t>> pendingRelease_;
    // Fence value estampado en los valores retirados desde ahora.
    // UINT64_MAX = retener hasta reset/teardown (sin fence de dispositivo util).
    uint64_t retireFence_ = ~0ull;
    uint64_t maxBytes_ = kMinTopoEntryBytes;
    uint64_t totalBytes_ = 0;
    uint64_t tick_ = 0;
    uint64_t seenAllGen_ = 0;
    uint64_t seenPendingSeq_ = 0;

    // Mueve un valor retirado del mapa a la cola de liberacion diferida.
    void RetireValue(V&& v) { pendingRelease_.emplace_back(std::move(v), retireFence_); }

public:
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;

    explicit TopoCacheStore(uint64_t maxBytes) {
        maxBytes_ = maxBytes < kMinTopoEntryBytes ? kMinTopoEntryBytes : maxBytes;
        seenAllGen_ = topo_detail::LoadGlobalAllGen();
        seenPendingSeq_ = topo_detail::LoadGlobalPendingSeq();
    }

    TopoCacheStore(const TopoCacheStore&) = delete;
    TopoCacheStore& operator=(const TopoCacheStore&) = delete;

    size_t len() const noexcept { return entries_.size(); }
    bool empty() const noexcept { return entries_.empty(); }
    uint64_t totalBytes() const noexcept { return totalBytes_; }
    uint64_t maxBytes() const noexcept { return maxBytes_; }

    // Fence value estampado en los valores retirados desde ahora. El motor lo
    // fija al siguiente fence de submission para no destruir recursos aun en
    // vuelo. `max(1)` por paridad Rust (0 no es un fence valido).
    void SetRetireFence(uint64_t fence) noexcept { retireFence_ = fence < 1ull ? 1ull : fence; }

    // Numero de valores retirados esperando finalizacion de GPU.
    size_t PendingReleaseLen() const noexcept { return pendingRelease_.size(); }

    // Menor fence entre los valores retirados (diagnostico/tests).
    std::optional<uint64_t> PendingReleaseMinFence() const noexcept {
        std::optional<uint64_t> m;
        for (const auto& p : pendingRelease_) {
            if (!m.has_value() || p.second < *m) m = p.second;
        }
        return m;
    }

    // Libera los valores retirados cuyo fence ya completo (fence <= completed).
    // Los estampados UINT64_MAX se conservan hasta ClearPendingRelease().
    size_t DrainReleased(uint64_t completedFence) {
        if (pendingRelease_.empty()) return 0;
        const size_t before = pendingRelease_.size();
        std::vector<std::pair<V, uint64_t>> kept;
        kept.reserve(before);
        for (auto& p : pendingRelease_) {
            if (p.second != ~0ull && p.second <= completedFence) {
                // p.first se destruye al salir del scope.
            } else {
                kept.emplace_back(std::move(p.first), p.second);
            }
        }
        pendingRelease_ = std::move(kept);
        return before - pendingRelease_.size();
    }

    // Suelta todos los valores retenidos (teardown/reset de dispositivo).
    void ClearPendingRelease() { pendingRelease_.clear(); }

    void SyncGlobalInvalidations() {
        const uint64_t allGen = topo_detail::LoadGlobalAllGen();
        if (allGen != seenAllGen_) {
            seenAllGen_ = allGen;
            InvalidateAll();
        }
        const uint64_t seq = topo_detail::LoadGlobalPendingSeq();
        if (seq != seenPendingSeq_) {
            seenPendingSeq_ = seq;
            std::vector<std::pair<uint64_t, uint64_t>> ranges;
            std::vector<uint64_t> psos;
            topo_detail::DrainPendingInvalidations(&ranges, &psos);
            for (const auto& r : ranges) InvalidateVaRange(r.first, r.second);
            for (uint64_t pk : psos) InvalidatePso(pk);
        }
    }

    // Devuelve puntero al valor valido; null si no existe o se invalida ahora.
    // El llamador no debe mutar el mapa mientras usa el puntero devuelto.
    V* Get(const TopologyCacheKey& key) {
        const uint64_t descGen = topo_detail::LoadGlobalDescGen();
        const uint64_t tbGen = topo_detail::LoadGlobalTableBufGen();
        auto it = entries_.find(key);
        if (it != entries_.end() && it->second.hasTableDep &&
            (it->second.createdDescGen != descGen || it->second.createdTableBufGen != tbGen)) {
            totalBytes_ = SatSub(totalBytes_, it->second.byteSize);
            auto nh = entries_.extract(it);
            RetireValue(std::move(nh.mapped().value));
            ++invalidations;
            ++misses;
            return nullptr;
        }
        if (it != entries_.end()) {
            ++tick_;
            it->second.lastUsedTick = tick_;
            ++hits;
            return &it->second.value;
        }
        ++misses;
        return nullptr;
    }

    void Insert(const TopologyCacheKey& key, V&& value, std::vector<uint64_t> trackedVas, bool hasTableDep,
                uint64_t byteSize, InvSnapshot inv) {
        const uint64_t cost = byteSize < kMinTopoEntryBytes ? kMinTopoEntryBytes : byteSize;
        // Si la entrada no cabe en el presupuesto no se debe destruir/evictar
        // nada: la operacion es un no-op conservador.
        if (cost > maxBytes_) return;
        auto old = entries_.find(key);
        if (old != entries_.end()) {
            totalBytes_ = SatSub(totalBytes_, old->second.byteSize);
            auto nh = entries_.extract(old);
            RetireValue(std::move(nh.mapped().value));
        }
        while (SatAdd(totalBytes_, cost) > maxBytes_ && !entries_.empty()) {
            auto lru = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (lru == entries_.end() || it->second.lastUsedTick < lru->second.lastUsedTick) lru = it;
            }
            if (lru == entries_.end()) break;
            totalBytes_ = SatSub(totalBytes_, lru->second.byteSize);
            auto nh = entries_.extract(lru);
            RetireValue(std::move(nh.mapped().value));
            ++evictions;
        }
        ++tick_;
        totalBytes_ = SatAdd(totalBytes_, cost);
        Entry e{};
        e.value = std::move(value);
        e.trackedVas = std::move(trackedVas);
        e.hasTableDep = hasTableDep;
        e.createdDescGen = inv.descGen;
        e.createdTableBufGen = inv.tableBufGen;
        e.byteSize = cost;
        e.lastUsedTick = tick_;
        entries_.emplace(key, std::move(e));
    }

    void InvalidateVaRange(uint64_t va, uint64_t size) {
        const uint64_t len = size == 0 ? 1ull : size;
        const uint64_t end = SatAdd(va, len);
        std::vector<TopologyCacheKey> hitKeys;
        for (const auto& kv : entries_) {
            for (uint64_t t : kv.second.trackedVas) {
                if (t >= va && t < end) {
                    hitKeys.push_back(kv.first);
                    break;
                }
            }
        }
        uint64_t freed = 0;
        for (const TopologyCacheKey& k : hitKeys) {
            auto it = entries_.find(k);
            if (it == entries_.end()) continue;
            freed = SatAdd(freed, it->second.byteSize);
            auto nh = entries_.extract(it);
            RetireValue(std::move(nh.mapped().value));
        }
        if (!hitKeys.empty()) {
            totalBytes_ = SatSub(totalBytes_, freed);
            invalidations += hitKeys.size();
        }
    }

    void InvalidatePso(uint64_t psoKey) {
        std::vector<TopologyCacheKey> hitKeys;
        for (const auto& kv : entries_) {
            if (kv.first.psoKey == psoKey) hitKeys.push_back(kv.first);
        }
        uint64_t freed = 0;
        for (const TopologyCacheKey& k : hitKeys) {
            auto it = entries_.find(k);
            if (it == entries_.end()) continue;
            freed = SatAdd(freed, it->second.byteSize);
            auto nh = entries_.extract(it);
            RetireValue(std::move(nh.mapped().value));
        }
        if (!hitKeys.empty()) {
            totalBytes_ = SatSub(totalBytes_, freed);
            invalidations += hitKeys.size();
        }
    }

    void InvalidateAll() {
        if (!entries_.empty()) {
            const uint64_t n = static_cast<uint64_t>(entries_.size());
            std::vector<TopologyCacheKey> keys;
            keys.reserve(entries_.size());
            for (const auto& kv : entries_) keys.push_back(kv.first);
            for (const TopologyCacheKey& k : keys) {
                auto it = entries_.find(k);
                if (it == entries_.end()) continue;
                auto nh = entries_.extract(it);
                RetireValue(std::move(nh.mapped().value));
            }
            invalidations += n;
            totalBytes_ = 0;
        }
    }
};

// ---------------------------------------------------------------------------
// GPU Entry & Compaction Pipelines
// ---------------------------------------------------------------------------
template <typename T>
class TopoComPtr {
public:
    TopoComPtr() = default;
    ~TopoComPtr() { Reset(); }
    TopoComPtr(const TopoComPtr&) = delete;
    TopoComPtr& operator=(const TopoComPtr&) = delete;
    TopoComPtr(TopoComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    TopoComPtr& operator=(TopoComPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    T* Get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    void Reset() noexcept {
        if (p_) {
            p_->Release();
            p_ = nullptr;
        }
    }
    void Attach(T* p) noexcept {
        Reset();
        p_ = p;
    }
    void AttachAddRef(T* p) noexcept {
        Reset();
        p_ = p;
        if (p_) p_->AddRef();
    }

private:
    T* p_ = nullptr;
};

// Tabla pura (sin GPU) de slots del buffer READBACK de conteos del compactor.
// Cada slot tiene un token de generacion (0 = libre), fenceValue y estado
// submitted. Un slot solo puede reciclarse si fue enviado y su fence completo;
// nunca se reutiliza un slot con fence incompleta ni uno no enviado.
class TopoRbSlotTable {
public:
    struct SlotState {
        uint64_t token = 0;       // 0 = libre
        uint64_t fenceValue = 0;  // fence value estampado en MarkSubmitted
        bool submitted = false;
    };

    explicit TopoRbSlotTable(uint32_t slotCount = COMPACT_MAX_COUNT_SLOTS);

    void Reset() noexcept;
    uint32_t Capacity() const noexcept { return static_cast<uint32_t>(slots_.size()); }

    bool Reserve(uint64_t completedFv, TopoRbHandle* out) noexcept;
    bool MarkSubmitted(uint32_t slot, uint64_t token, uint64_t fenceValue) noexcept;
    bool DiscardUnsubmitted(uint32_t slot, uint64_t token) noexcept;
    bool Release(uint32_t slot, uint64_t token, uint64_t completedFv) noexcept;
    bool Owns(uint32_t slot, uint64_t token) const noexcept;
    bool IsSubmitted(uint32_t slot, uint64_t token) const noexcept;
    uint64_t FenceValue(uint32_t slot, uint64_t token) const noexcept;
    bool IsReady(uint32_t slot, uint64_t token, uint64_t completedFv) const noexcept;

private:
    bool SlotValid(uint32_t slot) const noexcept { return slot < slots_.size(); }
    uint64_t NextToken() noexcept;

    std::vector<SlotState> slots_;
    uint32_t cursor_ = 0;
    uint64_t nextToken_ = 0;
};

struct TopoGpuEntry {
    TopoComPtr<ID3D12Resource> ibRes;
    uint64_t ibVa = 0;
    uint32_t ibSizeBytes = 0;
    uint32_t ibFmt = 0;
    uint64_t argsOffset = 0;
    TopoComPtr<ID3D12Resource> dimsRes;
    uint64_t dimsVa = 0;
    // Base GPU VA del slot de 256 B con [ox,oy,oz,nx,ny,nz] en +0 (CBV compact).
    uint64_t offVa = 0;
    // Conteo exacto de indices vivos: Some(n) para noDegenerates o tras la
    // promocion asincrona del readback de COMPACT_IB_HLSL.
    std::optional<uint32_t> resolvedIndexCount;
    // Slot de readback (slot + token de generacion) mientras se espera al GPU.
    std::optional<TopoRbHandle> pendingRb;

    TopoGpuEntry() = default;
    TopoGpuEntry(const TopoGpuEntry&) = delete;
    TopoGpuEntry& operator=(const TopoGpuEntry&) = delete;
    TopoGpuEntry(TopoGpuEntry&&) noexcept = default;
    TopoGpuEntry& operator=(TopoGpuEntry&&) noexcept = default;
};

// Promocion asincrona pura del readback pendiente. No espera nunca: si el slot
// no se ha enviado o su fence no ha completado, devuelve false sin consumir ni
// liberar nada. Si el token ya no pertenece al slot (reset/reciclado), limpia
// pendingRb y marca outStale=true.
bool TryPromotePendingRb(TopoGpuEntry& entry, TopoRbSlotTable& slots, const uint32_t* countRbPtr,
                         uint64_t completedFv, bool* outStale = nullptr) noexcept;

struct TopoCompactor {
    bool tried = false;
    bool ok = false;
    TopoComPtr<ID3D12RootSignature> rs;
    TopoComPtr<ID3D12PipelineState> psoCount;
    TopoComPtr<ID3D12PipelineState> psoScan;
    TopoComPtr<ID3D12PipelineState> psoScatter;
    TopoComPtr<ID3D12Resource> countRb;
    const uint32_t* countRbPtr = nullptr;
    TopoRbSlotTable rbSlots;
};

// Deterministic 3-pass GPU index buffer compactor (runs ONLY ONCE on Cache MISS).
//
// Root signature:
// - `b0`: `{ num_prims, num_blocks, args_offset, blocks_offset }` (4 DWORD root constants)
// - `t0`: raw `R16_UINT` index buffer written by `FAST_R16_DIRECT` CS
// - `u0`: persistent destination buffer (`[0..]` compacted `R16_UINT`, `[args_offset..]`
//   `DrawIndexedArguments`, `[blocks_offset..]` per-block live counts/offsets)
inline constexpr const char* COMPACT_IB_HLSL = R"HLSL(
cbuffer Cfg : register(b0) {
    uint g_numPrims;
    uint g_numBlocks;
    uint g_argsOff;
    uint g_blocksOff;
};
ByteAddressBuffer g_src : register(t0);
RWByteAddressBuffer g_dst : register(u0);

uint LoadU16(uint idx) {
    uint byteOff = idx * 2u;
    uint w = g_src.Load(byteOff & ~3u);
    return ((byteOff & 2u) != 0u) ? (w >> 16) : (w & 0xFFFFu);
}

groupshared uint gs_data[256];

[numthreads(256, 1, 1)]
void cs_count(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint p = gid.x * 256u + tid.x;
    uint alive = 0u;
    if (p < g_numPrims) {
        uint i0 = LoadU16(p * 3u + 0u);
        uint i1 = LoadU16(p * 3u + 1u);
        uint i2 = LoadU16(p * 3u + 2u);
        if (i0 != i1 && i1 != i2 && i0 != i2) {
            alive = 1u;
        }
        // Clear destination uint words covering this triangle slot so
        // cs_scatter can pack R16_UINT deterministically via InterlockedOr.
        uint b0 = p * 6u;
        if ((p & 1u) == 0u) {
            g_dst.Store(b0, 0u);
            g_dst.Store(b0 + 4u, 0u);
        } else {
            g_dst.Store(b0 + 2u, 0u);
        }
    }
    gs_data[tid.x] = alive;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (tid.x < s) {
            gs_data[tid.x] += gs_data[tid.x + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u && gid.x < g_numBlocks) {
        g_dst.Store(g_blocksOff + gid.x * 4u, gs_data[0]);
    }
}

[numthreads(256, 1, 1)]
void cs_scan(uint3 tid : SV_GroupThreadID) {
    uint carry = 0u;
    uint numChunks = (g_numBlocks + 255u) / 256u;
    for (uint ch = 0u; ch < numChunks; ++ch) {
        uint bi = ch * 256u + tid.x;
        uint val = (bi < g_numBlocks) ? g_dst.Load(g_blocksOff + bi * 4u) : 0u;
        gs_data[tid.x] = val;
        GroupMemoryBarrierWithGroupSync();
        for (uint step = 1u; step < 256u; step <<= 1u) {
            uint add = (tid.x >= step) ? gs_data[tid.x - step] : 0u;
            GroupMemoryBarrierWithGroupSync();
            gs_data[tid.x] += add;
            GroupMemoryBarrierWithGroupSync();
        }
        uint excl = carry + gs_data[tid.x] - val;
        if (bi < g_numBlocks) {
            g_dst.Store(g_blocksOff + bi * 4u, excl);
        }
        carry += gs_data[255];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u) {
        g_dst.Store4(g_argsOff, uint4(carry * 3u, 1u, 0u, 0u));
        g_dst.Store(g_argsOff + 16u, 0u);
    }
}

[numthreads(256, 1, 1)]
void cs_scatter(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    uint p = gid.x * 256u + tid.x;
    uint i0 = 0u, i1 = 0u, i2 = 0u;
    uint alive = 0u;
    if (p < g_numPrims) {
        i0 = LoadU16(p * 3u + 0u);
        i1 = LoadU16(p * 3u + 1u);
        i2 = LoadU16(p * 3u + 2u);
        if (i0 != i1 && i1 != i2 && i0 != i2) {
            alive = 1u;
        }
    }
    gs_data[tid.x] = alive;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step < 256u; step <<= 1u) {
        uint add = (tid.x >= step) ? gs_data[tid.x - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        gs_data[tid.x] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    if (alive != 0u) {
        uint blockBase = g_dst.Load(g_blocksOff + gid.x * 4u);
        uint outTri = blockBase + gs_data[tid.x] - 1u;
        uint byteOff = outTri * 6u;
        uint tmp;
        if ((outTri & 1u) == 0u) {
            g_dst.InterlockedOr(byteOff, i0 | (i1 << 16), tmp);
            g_dst.InterlockedOr(byteOff + 4u, i2, tmp);
        } else {
            g_dst.InterlockedOr(byteOff - 2u, i0 << 16, tmp);
            g_dst.InterlockedOr(byteOff + 2u, i1 | (i2 << 16), tmp);
        }
    }
}
)HLSL";

}  // namespace mh::emu
