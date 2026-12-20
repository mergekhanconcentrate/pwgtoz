// Hito 9 (Hito 6 Rust): Tier-0 Indexed (TopologyCache VRAM).
// Implementacion pura (sin GPU salvo tipos COM) + bus global de invalidacion.
// Paridad con refs/mesh-hybrid-rs/crates/mh-emu/src/topo_cache.rs.
#include "topo_cache.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>
#include <vector>

#include "../../shared/meta_index.h"

namespace mh::emu {
namespace {

inline uint64_t Mix64(uint64_t x) noexcept { return mh::meta_index::detail::Mix64(x); }

inline uint64_t Fold(uint64_t h, uint64_t v) noexcept {
    return Mix64(h ^ Mix64(v + 0x9E3779B97F4A7C15ull));
}

struct TrackedBuffer {
    uint64_t gpuVa = 0;
    uint64_t sizeBytes = 0;
    bool isUpload = false;
};

struct GlobalInvQueue {
    std::unordered_map<uintptr_t, TrackedBuffer> buffers;
    std::vector<std::pair<uint64_t, uint64_t>> pendingRanges;
    std::vector<uint64_t> pendingPsos;
    // Si el mapa de buffers supera kMaxTrackedBuffers se marca overflow y
    // IsUploadHeapVa pasa a devolver true (fail-safe conservador).
    std::atomic<bool> overflow{false};
};

std::mutex& QueueMutex() noexcept {
    static std::mutex* m = new std::mutex();
    return *m;
}

GlobalInvQueue& Queue() noexcept {
    static GlobalInvQueue* q = new GlobalInvQueue();
    return *q;
}

std::atomic<uint64_t>& AllGen() noexcept {
    static std::atomic<uint64_t> a{0};
    return a;
}

std::atomic<uint64_t>& DescGen() noexcept {
    static std::atomic<uint64_t> a{0};
    return a;
}

std::atomic<uint64_t>& TableBufGen() noexcept {
    static std::atomic<uint64_t> a{0};
    return a;
}

std::atomic<uint64_t>& PendingSeq() noexcept {
    static std::atomic<uint64_t> a{0};
    return a;
}

bool IsSpaceChar(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool EqualsIgnoreCase(const char* a, size_t len, const char* lit) noexcept {
    const size_t n = std::strlen(lit);
    if (n != len) return false;
    for (size_t i = 0; i < n; ++i) {
        char ca = a[i];
        char cb = lit[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

}  // namespace

bool TopoCacheEnabledFromEnv(const char* val) noexcept {
    if (!val) return true;
    const char* a = val;
    while (*a && IsSpaceChar(*a)) ++a;
    size_t len = std::strlen(a);
    while (len > 0 && IsSpaceChar(a[len - 1])) --len;
    if (EqualsIgnoreCase(a, len, "off") || (len == 1 && a[0] == '0') || EqualsIgnoreCase(a, len, "false") ||
        EqualsIgnoreCase(a, len, "no")) {
        return false;
    }
    return true;
}

bool TopoCacheEnabled() noexcept {
    static const bool enabled = []() noexcept -> bool {
        char buf[64]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TOPO_CACHE", buf, static_cast<DWORD>(sizeof(buf)));
        const char* p = (n > 0 && n < sizeof(buf)) ? buf : nullptr;
        return TopoCacheEnabledFromEnv(p);
    }();
    return enabled;
}

uint64_t TopoCacheBudgetBytes() noexcept {
    static const uint64_t budget = []() noexcept -> uint64_t {
        char buf[32]{};
        const DWORD n = GetEnvironmentVariableA("MESH_HYBRID_TOPO_CACHE_MB", buf, static_cast<DWORD>(sizeof(buf)));
        if (n == 0 || n >= sizeof(buf)) return kDefaultTopoCacheBytes;
        const char* s = buf;
        while (*s && IsSpaceChar(*s)) ++s;
        bool any = false;
        bool ok = true;
        uint64_t v = 0;
        while (*s) {
            if (*s >= '0' && *s <= '9') {
                any = true;
                v = v * 10ull + static_cast<uint64_t>(*s - '0');
                if (v > 2048ull) {
                    ok = false;
                    break;
                }
            } else if (IsSpaceChar(*s)) {
                break;
            } else {
                ok = false;
                break;
            }
            ++s;
        }
        if (ok) {
            while (*s) {
                if (!IsSpaceChar(*s)) {
                    ok = false;
                    break;
                }
                ++s;
            }
        }
        if (!ok || !any || v == 0 || v > 2048ull) return kDefaultTopoCacheBytes;
        return v << 20;
    }();
    return budget;
}

// ---------------------------------------------------------------------------
// Root parameter dependency mapping
// ---------------------------------------------------------------------------
TopoDeps ResolveTopoDeps(const mh::dxil::StaticTopologyInfo& info, const std::vector<RsParamLayout>& rsParams) {
    TopoDeps deps{};
    if (!info.eligible || info.max_verts == 0 || info.max_prims == 0) return deps;
    deps.eligible = true;
    deps.usesGroupId = info.uses_group_id;
    deps.constPrimCount = info.const_prim_count;
    deps.maxVerts = info.max_verts;
    deps.maxPrims = info.max_prims;
    deps.noDegenerates = info.const_prim_count.has_value() && *info.const_prim_count == info.max_prims;

    auto findDirect = [&](uint32_t typ, uint32_t space, uint32_t reg) -> std::optional<uint32_t> {
        for (size_t i = 0; i < rsParams.size(); ++i) {
            const RsParamLayout& p = rsParams[i];
            if (p.type == typ && p.space == space && p.shaderRegister == reg) return static_cast<uint32_t>(i);
        }
        return std::nullopt;
    };
    std::vector<uint32_t> tableParams;
    for (size_t i = 0; i < rsParams.size(); ++i) {
        if (rsParams[i].type == kRpTable) tableParams.push_back(static_cast<uint32_t>(i));
    }
    auto appendUnique = [](std::vector<uint32_t>& v, uint32_t x) {
        if (std::find(v.begin(), v.end(), x) == v.end()) v.push_back(x);
    };
    auto appendAllTables = [&]() {
        deps.hasTableDep = true;
        for (uint32_t tp : tableParams) appendUnique(deps.tableRootParams, tp);
    };

    for (const auto& b : info.srv_bindings) {
        const uint32_t space = b.first;
        const uint32_t reg = b.second;
        if (const auto rp = findDirect(kRpSrv, space, reg); rp.has_value()) {
            appendUnique(deps.srvRootParams, *rp);
        } else if (!tableParams.empty()) {
            appendAllTables();
        } else {
            return TopoDeps{};
        }
    }
    for (const auto& b : info.cbv_bindings) {
        const uint32_t space = b.first;
        const uint32_t reg = b.second;
        if (const auto rp = findDirect(kRpCbv, space, reg); rp.has_value()) {
            appendUnique(deps.cbvRootParams, *rp);
        } else if (const auto rpConst = findDirect(kRpConsts, space, reg); rpConst.has_value()) {
            appendUnique(deps.constRootParams, *rpConst);
        } else if (!tableParams.empty()) {
            appendAllTables();
        } else {
            return TopoDeps{};
        }
    }
    std::sort(deps.srvRootParams.begin(), deps.srvRootParams.end());
    std::sort(deps.cbvRootParams.begin(), deps.cbvRootParams.end());
    std::sort(deps.constRootParams.begin(), deps.constRootParams.end());
    std::sort(deps.tableRootParams.begin(), deps.tableRootParams.end());
    return deps;
}

// ---------------------------------------------------------------------------
// Cache key & hashing
// ---------------------------------------------------------------------------
size_t TopologyCacheKeyHash::operator()(const TopologyCacheKey& k) const noexcept {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    h = Fold(h, k.psoKey);
    h = Fold(h, (static_cast<uint64_t>(k.ox) << 32) | static_cast<uint64_t>(k.oy));
    h = Fold(h, (static_cast<uint64_t>(k.oz) << 32) | static_cast<uint64_t>(k.nx));
    h = Fold(h, (static_cast<uint64_t>(k.ny) << 32) | static_cast<uint64_t>(k.nz));
    h = Fold(h, k.depsHash);
    return static_cast<size_t>(h);
}

std::optional<TopoDepsKey> BuildTopoDepsKey(const TopoDeps& deps, const track::BindState& bs,
                                            bool (*isUploadVa)(uint64_t)) noexcept {
    try {
        uint64_t h = 0x517CC1B727220A95ull;
        TopoDepsKey out{};
        out.trackedVas.reserve(deps.srvRootParams.size() + deps.cbvRootParams.size());
        auto argAt = [&](uint32_t rp) -> const track::RootArg* {
            if (static_cast<size_t>(rp) >= bs.args.size()) return nullptr;
            return &bs.args[static_cast<size_t>(rp)];
        };
        for (uint32_t rp : deps.srvRootParams) {
            const track::RootArg* a = argAt(rp);
            if (!a || a->kind != track::RootArg::Srv || a->value == 0) return std::nullopt;
            h = Fold(h, (static_cast<uint64_t>(rp) << 3) | 1ull);
            h = Fold(h, a->value);
            out.trackedVas.push_back(a->value);
        }
        for (uint32_t rp : deps.cbvRootParams) {
            const track::RootArg* a = argAt(rp);
            if (!a || a->kind != track::RootArg::Cbv || a->value == 0) return std::nullopt;
            if (isUploadVa && isUploadVa(a->value)) return std::nullopt;
            h = Fold(h, (static_cast<uint64_t>(rp) << 3) | 2ull);
            h = Fold(h, a->value);
            out.trackedVas.push_back(a->value);
        }
        for (uint32_t rp : deps.constRootParams) {
            const track::RootArg* a = argAt(rp);
            if (!a || a->kind != track::RootArg::Consts) return std::nullopt;
            h = Fold(h, (static_cast<uint64_t>(rp) << 3) | 4ull);
            h = Fold(h, static_cast<uint64_t>(a->consts.size()));
            for (UINT v : a->consts) h = Fold(h, static_cast<uint64_t>(v));
        }
        for (uint32_t rp : deps.tableRootParams) {
            const track::RootArg* a = argAt(rp);
            if (!a || a->kind != track::RootArg::Table || a->value == 0) return std::nullopt;
            h = Fold(h, (static_cast<uint64_t>(rp) << 3) | 3ull);
            h = Fold(h, a->value);
        }
        out.hash = h;
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// Limites / plan de miss de TopologyCache (puro, paridad Rust v0.10.6)
// ---------------------------------------------------------------------------
namespace {
inline bool AddU64(uint64_t a, uint64_t b, uint64_t* out) noexcept {
    if (a > ~0ull - b) return false;
    *out = a + b;
    return true;
}
inline bool MulU64(uint64_t a, uint64_t b, uint64_t* out) noexcept {
    if (a != 0ull && b > ~0ull / a) return false;
    *out = a * b;
    return true;
}
}  // namespace

std::optional<TopoMissPlan> PlanTopoMiss(uint32_t nx, uint32_t ny, uint32_t nz, uint32_t maxPrims,
                                         uint32_t maxVerts, uint32_t maxGroups, bool indexR16,
                                         bool needCompact) noexcept {
    if (nx == 0u || ny == 0u || nz == 0u) return std::nullopt;
    if (nx > kMaxDispatchDim || ny > kMaxDispatchDim || nz > kMaxDispatchDim) return std::nullopt;
    uint64_t groups = 0;
    if (!MulU64(nx, ny, &groups) || !MulU64(groups, nz, &groups)) return std::nullopt;
    if (groups == 0ull || maxGroups == 0u || groups > static_cast<uint64_t>(maxGroups)) return std::nullopt;
    // Indices R16: el chunk completo debe caber en 0..=65535 vertices.
    if (indexR16) {
        if (maxVerts == 0u) return std::nullopt;
        uint64_t verts = 0;
        if (!MulU64(maxVerts, groups, &verts)) return std::nullopt;
        if (verts > kR16IndexLimit) return std::nullopt;
    }
    uint64_t maxPrimsTotal = 0;
    if (!MulU64(groups, maxPrims, &maxPrimsTotal)) return std::nullopt;
    if (maxPrimsTotal == 0ull || maxPrimsTotal > 0xFFFFFFFFull) return std::nullopt;
    uint64_t maxIndices = 0;
    if (!MulU64(maxPrimsTotal, 3ull, &maxIndices)) return std::nullopt;
    if (maxIndices == 0ull || maxIndices > 0xFFFFFFFFull) return std::nullopt;
    uint64_t idxBytes = 0;
    if (!MulU64(maxIndices, 2ull, &idxBytes)) return std::nullopt;
    if (idxBytes > kTopoScratchCapBytes) return std::nullopt;
    uint64_t idxBytesAligned = 0;
    if (!AddU64(idxBytes, 255ull, &idxBytesAligned)) return std::nullopt;
    idxBytesAligned &= ~255ull;
    const uint64_t numBlocks = (maxPrimsTotal + 255ull) / 256ull;
    if (numBlocks == 0ull || numBlocks > static_cast<uint64_t>(kMaxComputeGroupsPerDim)) return std::nullopt;
    const uint64_t argsOff = idxBytesAligned;
    if (argsOff > 0xFFFFFFFFull) return std::nullopt;
    uint64_t blocksOff = 0;
    if (!AddU64(argsOff, 256ull, &blocksOff)) return std::nullopt;
    if (blocksOff > 0xFFFFFFFFull) return std::nullopt;
    uint64_t blocksBytes = 0;
    if (!MulU64(numBlocks, 4ull, &blocksBytes)) return std::nullopt;
    if (!AddU64(blocksBytes, 255ull, &blocksBytes)) return std::nullopt;
    blocksBytes &= ~255ull;
    uint64_t allocBytes = 0;
    if (needCompact) {
        if (!AddU64(blocksOff, blocksBytes, &allocBytes)) return std::nullopt;
    } else {
        allocBytes = argsOff > 256ull ? argsOff : 256ull;
    }
    if (allocBytes == 0ull) return std::nullopt;
    TopoMissPlan p{};
    p.groups = groups;
    p.maxPrimsTotal = maxPrimsTotal;
    p.maxIndices = maxIndices;
    p.numBlocks = numBlocks;
    p.idxBytesAligned = idxBytesAligned;
    p.argsOff = argsOff;
    p.blocksOff = blocksOff;
    p.blocksBytes = blocksBytes;
    p.allocBytes = allocBytes;
    return p;
}

std::pair<uint32_t, bool> SanitizeResolvedIndexCount(std::optional<uint32_t> resolved,
                                                     uint32_t maxIndices) noexcept {
    if (resolved.has_value()) {
        const uint32_t n = *resolved;
        if (n > 0u && n <= maxIndices) return {n, false};
        return {maxIndices, true};
    }
    return {maxIndices, false};
}

// ---------------------------------------------------------------------------
// Bus global de invalidacion
// ---------------------------------------------------------------------------
void RegisterTrackedBuffer(uintptr_t resPtr, uint64_t gpuVa, uint64_t sizeBytes, bool isUploadHeap) noexcept {
    if (!TopoCacheEnabled()) return;
    if (resPtr == 0 || gpuVa == 0 || sizeBytes == 0) return;
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        GlobalInvQueue& q = Queue();
        auto existing = q.buffers.find(resPtr);
        if (existing == q.buffers.end() && q.buffers.size() >= kMaxTrackedBuffers) {
            // Tope de tracking: vaciar mapa, invalidar todo y marcar overflow
            // para que IsUploadHeapVa devuelva true (fail-safe conservador).
            q.buffers.clear();
            q.overflow.store(true, std::memory_order_release);
            AllGen().fetch_add(1, std::memory_order_release);
            TableBufGen().fetch_add(1, std::memory_order_release);
            PendingSeq().fetch_add(1, std::memory_order_release);
        }
        q.buffers[resPtr] = TrackedBuffer{gpuVa, sizeBytes, isUploadHeap};
    } catch (...) {
    }
}

void UnregisterTrackedBuffer(uintptr_t resPtr) noexcept {
    if (resPtr == 0) return;
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        GlobalInvQueue& q = Queue();
        auto it = q.buffers.find(resPtr);
        if (it == q.buffers.end()) return;
        // Con la cache deshabilitada se borra la entrada pero no se acumulan
        // rangos pendientes ni se hacen bumps innecesarios.
        if (TopoCacheEnabled()) {
            if (it->second.gpuVa != 0 && it->second.sizeBytes != 0) {
                q.pendingRanges.emplace_back(it->second.gpuVa, it->second.sizeBytes);
            }
            TableBufGen().fetch_add(1, std::memory_order_release);
            PendingSeq().fetch_add(1, std::memory_order_release);
        }
        q.buffers.erase(it);
    } catch (...) {
    }
}

bool IsUploadHeapVa(uint64_t va) noexcept {
    if (va == 0) return false;
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        const GlobalInvQueue& q = Queue();
        if (q.overflow.load(std::memory_order_acquire)) return true;
        for (const auto& kv : q.buffers) {
            const TrackedBuffer& b = kv.second;
            if (b.isUpload && va >= b.gpuVa && (va - b.gpuVa) < b.sizeBytes) return true;
        }
        return false;
    } catch (...) {
        return true;  // fail-safe: tratar como UPLOAD si no se puede bloquear
    }
}

void NotifyResourceMutated(uintptr_t resPtr) noexcept {
    if (!TopoCacheEnabled()) return;
    if (resPtr == 0) {
        AllGen().fetch_add(1, std::memory_order_release);
        TableBufGen().fetch_add(1, std::memory_order_release);
        PendingSeq().fetch_add(1, std::memory_order_release);
        return;
    }
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        GlobalInvQueue& q = Queue();
        auto it = q.buffers.find(resPtr);
        if (it != q.buffers.end()) {
            q.pendingRanges.emplace_back(it->second.gpuVa, it->second.sizeBytes);
            TableBufGen().fetch_add(1, std::memory_order_release);
            PendingSeq().fetch_add(1, std::memory_order_release);
        } else {
            TableBufGen().fetch_add(1, std::memory_order_release);
        }
    } catch (...) {
    }
}

void NotifyDescriptorMutated() noexcept {
    if (!TopoCacheEnabled()) return;
    DescGen().fetch_add(1, std::memory_order_release);
}

void NotifyPsoReleased(uint64_t psoKey) noexcept {
    if (psoKey == 0 || !TopoCacheEnabled()) return;
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        Queue().pendingPsos.push_back(psoKey);
        PendingSeq().fetch_add(1, std::memory_order_release);
    } catch (...) {
    }
}

InvSnapshot CurrentInvSnapshot() noexcept {
    InvSnapshot s{};
    s.allGen = AllGen().load(std::memory_order_acquire);
    s.descGen = DescGen().load(std::memory_order_acquire);
    s.tableBufGen = TableBufGen().load(std::memory_order_acquire);
    return s;
}

// ---------------------------------------------------------------------------
// Tabla de slots de readback del compactor + promocion pura
// ---------------------------------------------------------------------------
TopoRbSlotTable::TopoRbSlotTable(uint32_t slotCount) : slots_(slotCount) {}

uint64_t TopoRbSlotTable::NextToken() noexcept {
    ++nextToken_;
    if (nextToken_ == 0) ++nextToken_;  // 0 reservado para "libre"
    return nextToken_;
}

void TopoRbSlotTable::Reset() noexcept {
    for (SlotState& st : slots_) st = SlotState{};
    cursor_ = 0;
    // nextToken_ se conserva monotono para que tokens antiguos no colisionen.
}

bool TopoRbSlotTable::Reserve(uint64_t completedFv, TopoRbHandle* out) noexcept {
    if (out) *out = TopoRbHandle{};
    const uint32_t n = static_cast<uint32_t>(slots_.size());
    if (n == 0) return false;
    // 1) primer slot libre desde el cursor.
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t idx = (cursor_ + k) % n;
        SlotState& st = slots_[idx];
        if (st.token == 0) {
            const uint64_t tok = NextToken();
            st.token = tok;
            st.fenceValue = 0;
            st.submitted = false;
            cursor_ = (idx + 1u) % n;
            if (out) *out = TopoRbHandle{idx, tok};
            return true;
        }
    }
    // 2) sin libres: reclamar SOLO un slot enviado con fence completada.
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t idx = (cursor_ + k) % n;
        SlotState& st = slots_[idx];
        if (st.token != 0 && st.submitted && completedFv >= st.fenceValue) {
            const uint64_t tok = NextToken();
            st.token = tok;
            st.fenceValue = 0;
            st.submitted = false;
            cursor_ = (idx + 1u) % n;
            if (out) *out = TopoRbHandle{idx, tok};
            return true;
        }
    }
    return false;
}

bool TopoRbSlotTable::MarkSubmitted(uint32_t slot, uint64_t token, uint64_t fenceValue) noexcept {
    if (!SlotValid(slot) || token == 0) return false;
    SlotState& st = slots_[slot];
    if (st.token != token || st.submitted) return false;
    st.fenceValue = fenceValue;
    st.submitted = true;
    return true;
}

bool TopoRbSlotTable::DiscardUnsubmitted(uint32_t slot, uint64_t token) noexcept {
    if (!SlotValid(slot) || token == 0) return false;
    SlotState& st = slots_[slot];
    if (st.token != token || st.submitted) return false;
    st = SlotState{};
    return true;
}

bool TopoRbSlotTable::Owns(uint32_t slot, uint64_t token) const noexcept {
    return SlotValid(slot) && token != 0 && slots_[slot].token == token;
}

bool TopoRbSlotTable::IsSubmitted(uint32_t slot, uint64_t token) const noexcept {
    return Owns(slot, token) && slots_[slot].submitted;
}

uint64_t TopoRbSlotTable::FenceValue(uint32_t slot, uint64_t token) const noexcept {
    return Owns(slot, token) ? slots_[slot].fenceValue : 0ull;
}

bool TopoRbSlotTable::IsReady(uint32_t slot, uint64_t token, uint64_t completedFv) const noexcept {
    return Owns(slot, token) && slots_[slot].submitted && completedFv >= slots_[slot].fenceValue;
}

bool TopoRbSlotTable::Release(uint32_t slot, uint64_t token, uint64_t completedFv) noexcept {
    if (!IsReady(slot, token, completedFv)) return false;
    slots_[slot] = SlotState{};
    return true;
}

bool TryPromotePendingRb(TopoGpuEntry& entry, TopoRbSlotTable& slots, const uint32_t* countRbPtr,
                         uint64_t completedFv, bool* outStale) noexcept {
    if (outStale) *outStale = false;
    if (!entry.pendingRb.has_value()) return false;
    const TopoRbHandle h = *entry.pendingRb;
    if (!slots.Owns(h.slot, h.token)) {
        // Slot liberado por reset/reciclado: la entrada no puede consumir un
        // conteo ajeno; se limpia pendingRb y se sigue con conteo no compactado.
        entry.pendingRb.reset();
        if (outStale) *outStale = true;
        return false;
    }
    if (!slots.IsSubmitted(h.slot, h.token)) return false;
    const uint64_t fv = slots.FenceValue(h.slot, h.token);
    if (completedFv < fv) return false;
    if (!countRbPtr) return false;
    const uint32_t cnt = countRbPtr[h.slot];
    entry.resolvedIndexCount = cnt;
    (void)slots.Release(h.slot, h.token, completedFv);
    entry.pendingRb.reset();
    return true;
}

namespace topo_detail {
uint64_t LoadGlobalAllGen() noexcept { return AllGen().load(std::memory_order_acquire); }
uint64_t LoadGlobalDescGen() noexcept { return DescGen().load(std::memory_order_acquire); }
uint64_t LoadGlobalTableBufGen() noexcept { return TableBufGen().load(std::memory_order_acquire); }
uint64_t LoadGlobalPendingSeq() noexcept { return PendingSeq().load(std::memory_order_acquire); }

void DrainPendingInvalidations(std::vector<std::pair<uint64_t, uint64_t>>* ranges,
                               std::vector<uint64_t>* psos) noexcept {
    if (!ranges || !psos) return;
    try {
        std::lock_guard<std::mutex> lk(QueueMutex());
        GlobalInvQueue& q = Queue();
        ranges->clear();
        psos->clear();
        ranges->swap(q.pendingRanges);
        psos->swap(q.pendingPsos);
    } catch (...) {
    }
}
}  // namespace topo_detail

}  // namespace mh::emu
