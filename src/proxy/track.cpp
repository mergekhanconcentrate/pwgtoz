// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
#include "track.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "emu.h"
#include "log.h"
#include "sha256.h"
#include "stream.h"
#include "track_safe.h"

namespace mh {
namespace track {
namespace {

// ------------------------------------------------------------------ limites --
constexpr size_t kMaxClStates = 20000;
constexpr size_t kMaxResources = 200000;
constexpr size_t kMaxPsoRecs = 200000;
constexpr size_t kMaxSigRecs = 50000;
constexpr size_t kMaxRsRecs = 200000;
constexpr size_t kMaxLayouts = 4096;
constexpr size_t kMaxViews = 500000;
constexpr size_t kMaxHeaps = 256;
constexpr UINT kMaxBindings = 256;
constexpr UINT kMaxTableDescs = 32;
constexpr SIZE_T kMaxBytecodeBytes = 64u << 20;  // 64 MiB: limite duro por shader

// ---------------------------------------------------------------- estado -----
// Un unico shared_mutex protege todos los registros globales (orden unico de
// adquisicion: nunca se anidan locks de datos con el de logger).
std::shared_mutex g_dataMu;

struct ResourceRec {
    uint64_t va = 0;
    uint64_t size = 0;
    D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
    uint64_t gen = 0;
    std::atomic<uint64_t> lastWriteSeq{0};
    std::atomic<uint32_t> writeCount{0};
    std::atomic<int> lastWriteKind{0};
    std::atomic<uint64_t> lastDispatchSeq{0};
    std::atomic<bool> dirty{false};
};

struct RsInfo {
    std::string hashHex;
    std::shared_ptr<RsLayout> layout;
};

struct SigInfo {
    UINT stride = 0;
    UINT numArgs = 0;
    UINT meshArgIndex = 0;
    // Hito 6: layout de offsets/argumentos de la command signature.
    UINT meshArgOffset = 0;
    UINT prefixBytes = 0;
    UINT totalArgBytes = 0;
    bool simple = false;
    bool layoutSupported = false;
    std::string layoutReason = "ok";
    std::vector<UINT> argOffsets;
    std::vector<UINT> argTypes;
};

struct HeapRec {
    uint64_t gpuStart = 0;
    uint64_t cpuStart = 0;
    UINT inc = 0;
    UINT count = 0;
    D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
};

struct ViewRec {
    uint64_t va = 0;
    uint64_t size = 0;
    bool hasVa = false;
    bool isUav = false;
};

std::unordered_map<void*, std::unique_ptr<ResourceRec>> g_resByPtr;
std::unordered_map<uint64_t, ResourceRec*> g_resByVa;
std::map<uint64_t, ResourceRec*> g_resByVaSorted;
std::deque<std::pair<void*, uint64_t>> g_resOrder;  // ventana FIFO de recursos
uint64_t g_resGen = 0;

std::unordered_map<std::string, std::shared_ptr<RsLayout>> g_layouts;
std::unordered_map<void*, RsInfo> g_rs;
std::unordered_map<void*, std::string> g_psoMsHash;
std::unordered_map<void*, SigInfo> g_sigs;
std::unordered_map<uint64_t, ViewRec> g_views;
std::vector<HeapRec> g_heaps;

std::atomic<uint64_t> g_dispatchSeq{0};
std::atomic<uint64_t> g_writeSeq{0};
std::atomic<int64_t> g_activeEmuCls{0};
std::atomic<int64_t> g_pendingDispatchCls{0};

// -------------------------------------------------------- command list state --
std::shared_mutex g_clMu;
// shared_ptr: una expulsión concurrente nunca deja punteros colgantes en la
// hebra que estaba usando el estado (M5).
std::unordered_map<void*, std::shared_ptr<ClState>> g_cl;
std::deque<std::pair<void*, std::weak_ptr<ClState>>> g_clOrder;  // ventana FIFO
uint64_t g_clEvictions = 0;

std::shared_ptr<ClState> FindCl(void* cl) {
    if (!cl) return nullptr;
    thread_local void* lastKey = nullptr;
    thread_local std::weak_ptr<ClState> lastWeak;
    if (lastKey == cl) {
        if (auto sp = lastWeak.lock()) return sp;
    }
    std::shared_lock<std::shared_mutex> lk(g_clMu);
    auto it = g_cl.find(cl);
    if (it == g_cl.end()) return nullptr;
    std::shared_ptr<ClState> sp = it->second;
    lastKey = cl;
    lastWeak = sp;
    return sp;
}

bool EvictClLocked() {
    while (!g_clOrder.empty()) {
        auto pr = std::move(g_clOrder.front());
        g_clOrder.pop_front();
        auto it = g_cl.find(pr.first);
        if (it == g_cl.end()) continue;
        std::shared_ptr<ClState> locked = pr.second.lock();
        if (!locked || locked.get() != it->second.get()) continue;
        g_cl.erase(it);
        ++g_clEvictions;
        return true;
    }
    if (!g_cl.empty()) {
        g_cl.erase(g_cl.begin());
        ++g_clEvictions;
        return true;
    }
    return false;
}

std::shared_ptr<ClState> ClForWrite(void* cl, bool* evicted) {
    if (evicted) *evicted = false;
    if (!cl) return nullptr;
    if (auto s = FindCl(cl)) return s;
    std::shared_ptr<ClState> result;
    bool didEvict = false;
    {
        std::unique_lock<std::shared_mutex> lk(g_clMu);
        auto it = g_cl.find(cl);
        if (it != g_cl.end()) {
            result = it->second;
        } else {
            if (g_cl.size() >= kMaxClStates) didEvict = EvictClLocked();
            auto sp = std::make_shared<ClState>();
            g_cl.emplace(cl, sp);
            g_clOrder.emplace_back(cl, std::weak_ptr<ClState>(sp));
            result = std::move(sp);
        }
    }
    if (evicted) *evicted = didEvict;
    if (didEvict) {
        // fuera de g_clMu: nunca anidar locks de datos con el de logger
        DiagLog("warn", "track: g_cl alcanzo el tope; comando list expulsado (FIFO)");
    }
    return result;
}

// ------------------------------------------------------------------ helpers --
const char* WriteKindName(int k) {
    switch (k) {
    case kWkCopyBufferRegion: return "copy_buffer_region";
    case kWkCopyResource: return "copy_resource";
    case kWkCopyTextureRegion: return "copy_texture_region";
    case kWkClearUavUint: return "clear_uav_uint";
    case kWkClearUavFloat: return "clear_uav_float";
    case kWkResourceBarrier: return "resource_barrier_uav";
    default: return "unknown";
    }
}

void EvictOldestResourceLocked() {
    while (!g_resOrder.empty()) {
        auto pr = g_resOrder.front();
        g_resOrder.pop_front();
        auto it = g_resByPtr.find(pr.first);
        if (it == g_resByPtr.end()) continue;
        if (it->second->gen != pr.second) continue;
        ResourceRec* rec = it->second.get();
        if (rec->va) {
            auto vit = g_resByVa.find(rec->va);
            if (vit != g_resByVa.end() && vit->second == rec) g_resByVa.erase(vit);
            auto sit = g_resByVaSorted.find(rec->va);
            if (sit != g_resByVaSorted.end() && sit->second == rec) g_resByVaSorted.erase(sit);
        }
        g_resByPtr.erase(it);
        return;
    }
    if (!g_resByPtr.empty()) {
        auto it = g_resByPtr.begin();
        ResourceRec* rec = it->second.get();
        if (rec->va) {
            auto vit = g_resByVa.find(rec->va);
            if (vit != g_resByVa.end() && vit->second == rec) g_resByVa.erase(vit);
            auto sit = g_resByVaSorted.find(rec->va);
            if (sit != g_resByVaSorted.end() && sit->second == rec) g_resByVaSorted.erase(sit);
        }
        g_resByPtr.erase(it);
    }
}

ResourceRec* RegisterResourceLocked(ID3D12Resource* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap) {
    if (!res) return nullptr;
    D3D12_RESOURCE_DESC d{};
    if (desc) {
        d = *desc;
    } else {
        d = res->GetDesc();
    }
    const uint64_t va = (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? (uint64_t)res->GetGPUVirtualAddress() : 0;
    auto it = g_resByPtr.find(res);
    if (it != g_resByPtr.end()) {
        // El puntero puede reutilizarse tras destruirse el recurso anterior
        // (no envolvemos COM ni contamos referencias): refrescar los datos.
        ResourceRec* rec = it->second.get();
        if (rec->va) {
            auto vit = g_resByVa.find(rec->va);
            if (vit != g_resByVa.end() && vit->second == rec) g_resByVa.erase(vit);
            auto sit = g_resByVaSorted.find(rec->va);
            if (sit != g_resByVaSorted.end() && sit->second == rec) g_resByVaSorted.erase(sit);
        }
        rec->va = va;
        rec->size = d.Width;
        rec->dim = d.Dimension;
        rec->flags = d.Flags;
        rec->heap = heap;
        rec->gen = ++g_resGen;
        g_resOrder.emplace_back(res, rec->gen);
        if (va) {
            g_resByVa[va] = rec;
            g_resByVaSorted[va] = rec;
        }
        return rec;
    }
    if (g_resByPtr.size() >= kMaxResources) EvictOldestResourceLocked();
    auto rec = std::make_unique<ResourceRec>();
    rec->size = d.Width;
    rec->dim = d.Dimension;
    rec->flags = d.Flags;
    rec->heap = heap;
    rec->va = va;
    rec->gen = ++g_resGen;
    ResourceRec* raw = rec.get();
    g_resByPtr.emplace(res, std::move(rec));
    g_resOrder.emplace_back(res, raw->gen);
    if (raw->va) {
        g_resByVa[raw->va] = raw;
        g_resByVaSorted[raw->va] = raw;
    }
    return raw;
}

ResourceRec* GetOrRegisterLocked(ID3D12Resource* res) {
    if (!res) return nullptr;
    auto it = g_resByPtr.find(res);
    if (it != g_resByPtr.end()) return it->second.get();
    return RegisterResourceLocked(res, nullptr, D3D12_HEAP_TYPE_DEFAULT);
}

// Busca por VA exacto (hash O(1)) y, si no, por rango contenedor (map ordenado).
ResourceRec* LookupResByVaLocked(uint64_t va) {
    if (!va) return nullptr;
    auto it = g_resByVa.find(va);
    if (it != g_resByVa.end()) return it->second;
    auto up = g_resByVaSorted.upper_bound(va);
    if (up == g_resByVaSorted.begin()) return nullptr;
    --up;
    ResourceRec* r = up->second;
    if (r && r->size && va >= r->va && va - r->va < r->size) return r;
    return nullptr;
}

const HeapRec* FindHeapLocked(uint64_t gpuHandle) {
    for (const HeapRec& h : g_heaps) {
        if (!h.gpuStart || !h.inc || !h.count) continue;
        const uint64_t bytes = (uint64_t)h.inc * h.count;
        if (gpuHandle >= h.gpuStart && gpuHandle - h.gpuStart < bytes) return &h;
    }
    return nullptr;
}

// ------------------------------------------------------------------ bindings -
// Sin punteros a ResourceRec: todos los campos se fotografian bajo g_dataMu
// para que BindingsJson no dependa de punteros tras soltar el lock (eviccion).
struct BindingRow {
    std::string kind;
    int rootParam = -1;
    int space = -1;
    int slot = -1;
    bool hasVa = false;
    uint64_t va = 0;
    bool hasSize = false;
    uint64_t size = 0;
    bool tracked = false;
    bool dirty = false;
    uint64_t writes = 0;
    bool wsld = false;
    bool markUavDirty = false;
    bool hasConsts = false;
    std::string extra;  // ya formateado, empieza por ',' si no esta vacio
};

struct Touch {
    ResourceRec* rec = nullptr;
    bool markDirty = false;
};

const ParamRec* LayoutParam(const std::shared_ptr<RsLayout>& layout, UINT i) {
    if (!layout || i >= layout->size()) return nullptr;
    return &(*layout)[i];
}

void AddTableRows(std::vector<BindingRow>& rows, const std::shared_ptr<RsLayout>& layout, int rootParam,
                  uint64_t gpuHandle, UINT& tableDescs, std::vector<Touch>& touched) {
    const ParamRec* pr = LayoutParam(layout, (UINT)rootParam);
    const HeapRec* heap = FindHeapLocked(gpuHandle);
    auto addUnresolved = [&](const char* reason) {
        BindingRow r;
        r.kind = "descriptor_table";
        r.rootParam = rootParam;
        r.extra = ",\"table_gpu_handle\":" + JsonPtr((void*)(uintptr_t)gpuHandle) +
                  ",\"note\":\"unresolved\",\"reason\":" + JsonStr(reason);
        rows.push_back(std::move(r));
    };
    if (!heap) {
        addUnresolved("heap_not_known");
        return;
    }
    if (!pr || pr->type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || pr->ranges.empty()) {
        addUnresolved("root_layout_unknown");
        return;
    }
    if (heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        addUnresolved("not_cbv_srv_uav_heap");
        return;
    }
    if (!heap->inc) {
        addUnresolved("heap_not_known");
        return;
    }
    const uint64_t idx = (gpuHandle - heap->gpuStart) / heap->inc;
    if (idx >= heap->count) {
        addUnresolved("handle_out_of_heap");
        return;
    }
    const uint64_t baseCpu = heap->cpuStart + idx * heap->inc;
    UINT consumed = 0;
    UINT emitted = 0;
    for (const RangeRec& rg : pr->ranges) {
        if (rg.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
            UINT step = (rg.numDescriptors == 0xffffffffu)
                            ? (kMaxTableDescs - (UINT)std::min<UINT>(consumed, kMaxTableDescs))
                            : rg.numDescriptors;
            const UINT room = kMaxTableDescs > tableDescs ? kMaxTableDescs - tableDescs : 0;
            consumed += std::min(step, room);
            continue;
        }
        const bool unbounded = rg.numDescriptors == 0xffffffffu;
        const UINT limit = unbounded ? kMaxTableDescs : std::min<UINT>(rg.numDescriptors, kMaxTableDescs);
        for (UINT k = 0; k < limit; ++k) {
            if (tableDescs >= kMaxTableDescs || rows.size() >= kMaxBindings) break;
            const uint64_t cpu = baseCpu + (uint64_t)consumed * heap->inc;
            auto vit = g_views.find(cpu);
            if (vit == g_views.end()) {
                if (unbounded) break;  // rango sin limite: asumimos fin al primer descriptor no rastreado
                ++consumed;
                continue;
            }
            const ViewRec& v = vit->second;
            BindingRow r;
            if (rg.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) r.kind = "descriptor_table_uav";
            else if (rg.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) r.kind = "descriptor_table_cbv";
            else r.kind = "descriptor_table_srv";
            r.rootParam = rootParam;
            r.space = (int)rg.space;
            const uint64_t slotVal = (uint64_t)rg.baseRegister + k;
            r.slot = slotVal > 0x7fffffffull ? -1 : (int)slotVal;
            r.hasVa = v.hasVa;
            r.va = v.va;
            r.hasSize = v.hasVa;
            r.size = v.size;
            if (v.hasVa) {
                ResourceRec* rec = LookupResByVaLocked(v.va);
                if (rec) {
                    r.tracked = true;
                    r.wsld = rec->lastWriteSeq.load(std::memory_order_relaxed) >
                             rec->lastDispatchSeq.load(std::memory_order_relaxed);
                    r.dirty = rec->dirty.load(std::memory_order_relaxed);
                    r.writes = rec->writeCount.load(std::memory_order_relaxed);
                    touched.push_back(Touch{rec, false});
                } else if (v.size == 0) {
                    r.hasSize = false;
                }
            }
            r.markUavDirty = (r.kind == "descriptor_table_uav");
            if (r.markUavDirty && r.tracked) r.dirty = true;
            r.extra = ",\"table_gpu_handle\":" + JsonPtr((void*)(uintptr_t)gpuHandle) +
                      ",\"descriptor_index\":" + std::to_string(idx + consumed);
            rows.push_back(std::move(r));
            ++emitted;
            ++tableDescs;
            ++consumed;
        }
    }
    if (!emitted) addUnresolved("no_tracked_views");
}

// Construye las filas de binding (root args graficos + IB + VB) con g_dataMu en
// shared. Actualiza lastDispatchSeq/dirty de los recursos tocados.
void CollectBindingsLocked(ClState& s, uint64_t dseq, std::vector<BindingRow>& rows) {
    rows.clear();
    std::shared_ptr<RsLayout> layout;
    if (s.gfx.rs) {
        auto it = g_rs.find(s.gfx.rs);
        if (it != g_rs.end()) layout = it->second.layout;
    }
    UINT tableDescs = 0;
    std::vector<Touch> touched;
    auto addVaRow = [&](const char* kind, int rootParam, const ParamRec* pr, int slotOverride, uint64_t va,
                        bool hasSizeHint, uint64_t sizeHint, bool uavDirty) {
        if (rows.size() >= kMaxBindings) return;
        BindingRow r;
        r.kind = kind;
        r.rootParam = rootParam;
        if (pr) {
            r.space = (int)pr->space;
            r.slot = (slotOverride >= 0) ? slotOverride : (int)pr->shaderRegister;
        } else if (slotOverride >= 0) {
            r.slot = slotOverride;
        }
        r.hasVa = true;
        r.va = va;
        r.hasSize = hasSizeHint;
        r.size = sizeHint;
        r.markUavDirty = uavDirty;
        ResourceRec* rec = LookupResByVaLocked(va);
        if (rec) {
            r.tracked = true;
            r.wsld = rec->lastWriteSeq.load(std::memory_order_relaxed) >
                     rec->lastDispatchSeq.load(std::memory_order_relaxed);
            r.dirty = rec->dirty.load(std::memory_order_relaxed) || uavDirty;
            r.writes = rec->writeCount.load(std::memory_order_relaxed);
            if (!r.hasSize && rec->size && va >= rec->va && va - rec->va < rec->size) {
                r.size = rec->va + rec->size - va;
                r.hasSize = true;
            }
            touched.push_back(Touch{rec, uavDirty});
        } else {
            r.extra = ",\"note\":\"unregistered\"";
        }
        rows.push_back(std::move(r));
    };

    for (size_t i = 0; i < s.gfx.args.size() && rows.size() < kMaxBindings; ++i) {
        const RootArg& a = s.gfx.args[i];
        if (a.kind == RootArg::None) continue;
        const ParamRec* pr = LayoutParam(layout, (UINT)i);
        switch (a.kind) {
        case RootArg::Consts: {
            BindingRow r;
            r.kind = "root_constants";
            r.rootParam = (int)i;
            if (pr) {
                r.space = (int)pr->space;
                r.slot = (int)pr->shaderRegister;
            }
            r.hasConsts = true;
            r.hasSize = true;
            r.size = (uint64_t)a.consts.size() * 4ull;
            rows.push_back(std::move(r));
            break;
        }
        case RootArg::Table:
            AddTableRows(rows, layout, (int)i, a.value, tableDescs, touched);
            break;
        case RootArg::Cbv: addVaRow("root_cbv", (int)i, pr, -1, a.value, false, 0, false); break;
        case RootArg::Srv: addVaRow("root_srv", (int)i, pr, -1, a.value, false, 0, false); break;
        case RootArg::Uav: addVaRow("root_uav", (int)i, pr, -1, a.value, false, 0, true); break;
        default: break;
        }
    }
    if (s.hasIb && rows.size() < kMaxBindings)
        addVaRow("index_buffer", -1, nullptr, -1, (uint64_t)s.ib.BufferLocation, true, (uint64_t)s.ib.SizeInBytes,
                 false);
    for (const auto& [slot, v] : s.vbs) {
        if (rows.size() >= kMaxBindings) break;
        addVaRow("vertex_buffer", -1, nullptr, (int)slot, (uint64_t)v.BufferLocation, true, (uint64_t)v.SizeInBytes,
                 false);
    }

    // Actualizacion de estado tras capturar el snapshot (mismos punteros que
    // siguen vivos porque mantenemos g_dataMu en shared durante esta funcion).
    for (Touch& t : touched) {
        if (!t.rec) continue;
        t.rec->lastDispatchSeq.store(dseq, std::memory_order_relaxed);
        if (t.markDirty) t.rec->dirty.store(true, std::memory_order_relaxed);
    }
}

std::string BindingsJson(const std::vector<BindingRow>& rows) {
    std::string out = "[";
    bool first = true;
    for (const BindingRow& r : rows) {
        if (!first) out += ',';
        first = false;
        std::string f;
        JsonAdd(f, "kind", JsonStr(r.kind));
        JsonAdd(f, "root_param", r.rootParam < 0 ? "null" : std::to_string(r.rootParam));
        JsonAdd(f, "space", r.space < 0 ? "null" : std::to_string(r.space));
        JsonAdd(f, "slot", r.slot < 0 ? "null" : std::to_string(r.slot));
        JsonAdd(f, "va", r.hasVa ? JsonPtr((void*)(uintptr_t)r.va) : "null");
        JsonAdd(f, "size", r.hasSize ? JsonU64(r.size) : "null");
        if (r.tracked) {
            JsonAdd(f, "dirty", JsonBool(r.dirty));
            JsonAdd(f, "writes", JsonU64(r.writes));
            JsonAdd(f, "written_since_last_dispatch", JsonBool(r.wsld));
        } else {
            JsonAdd(f, "dirty", "null");
            JsonAdd(f, "writes", "null");
            JsonAdd(f, "written_since_last_dispatch", "null");
        }
        if (!r.extra.empty()) f += r.extra;
        out += '{';
        out += f;
        out += '}';
    }
    out += ']';
    return out;
}

struct DispatchCtx {
    std::string cmdlistVa, psoVa, psoMsHash, topology;
    std::string buffersJson;
    std::string dedupe;
    uint64_t dseq = 0;
};

// Captura comun para DispatchMesh / ExecuteIndirect(mesh).
void CaptureDispatchLocked(ClState& s, void* cl, uint64_t dseq, DispatchCtx& ctx) {
    ctx.dseq = dseq;
    ctx.cmdlistVa = JsonPtr(cl);
    ctx.psoVa = s.pso ? JsonPtr(s.pso) : std::string("null");
    auto pit = s.pso ? g_psoMsHash.find(s.pso) : g_psoMsHash.end();
    if (s.pso && pit != g_psoMsHash.end()) ctx.psoMsHash = JsonStr(pit->second);
    else ctx.psoMsHash = "null";
    ctx.topology = s.topo ? std::to_string(s.topo) : std::string("null");
    std::vector<BindingRow> rows;
    CollectBindingsLocked(s, dseq, rows);
    ctx.buffersJson = BindingsJson(rows);
    ctx.dedupe = ctx.cmdlistVa + ctx.psoVa + std::to_string(s.topo) + ctx.buffersJson;
}

bool ValidBytecode(const D3D12_SHADER_BYTECODE* b) {
    return b && b->pShaderBytecode && b->BytecodeLength > 0 && b->BytecodeLength <= kMaxBytecodeBytes;
}

}  // namespace

std::shared_ptr<ClState> GetClState(void* cl) noexcept {
    try {
        return ClForWrite(cl, nullptr);
    } catch (...) {
        return nullptr;
    }
}

std::shared_ptr<ClState> FindClState(void* cl) noexcept {
    try {
        return FindCl(cl);
    } catch (...) {
        return nullptr;
    }
}

// ============================================================================
void OnSignatureBlobSerialized(const void* blob, size_t blobLen, const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc) {
    if (!CaptureIsEnabled() || !blob || !blobLen || !vdesc) return;
    try {
        RsLayout layout;
        if (!CaptureRsLayout(*vdesc, layout)) return;
        const std::string hash = Sha256Hex(blob, blobLen);
        auto sp = std::make_shared<RsLayout>(std::move(layout));
        std::unique_lock<std::shared_mutex> lk(g_dataMu);
        if (!g_layouts.count(hash) && g_layouts.size() >= kMaxLayouts) g_layouts.erase(g_layouts.begin());
        g_layouts[hash] = std::move(sp);
    } catch (...) {
    }
}

void OnRootSignatureCreated(void* rs, const void* blob, size_t blobLen) {
    if (!CaptureIsEnabled() || !rs || !blob || !blobLen) return;
    try {
        const std::string hash = Sha256Hex(blob, blobLen);
        RsInfo info;
        info.hashHex = hash;
        std::unique_lock<std::shared_mutex> lk(g_dataMu);
        auto lit = g_layouts.find(hash);
        if (lit != g_layouts.end()) info.layout = lit->second;
        if (!g_rs.count(rs) && g_rs.size() >= kMaxRsRecs) g_rs.erase(g_rs.begin());
        g_rs[rs] = std::move(info);
    } catch (...) {
    }
}

void OnPsoCreated(void* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, HRESULT hr) {
    if (!LogIsEnabled()) return;
    // Captura opt-in: con captura off solo se conserva la rama de fallo
    // (pso_failed + logs/failed/); los eventos capture-only se suprimen.
    if (SUCCEEDED(hr) && pso && !CaptureIsEnabled()) return;
    try {
        StreamView sv(desc);
        const bool streamOk = sv.ok;
        const D3D12_SHADER_BYTECODE* ms = streamOk ? sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) : nullptr;
        const D3D12_SHADER_BYTECODE* ps = streamOk ? sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) : nullptr;
        const D3D12_SHADER_BYTECODE* as = streamOk ? sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) : nullptr;
        const bool msOk = ValidBytecode(ms);
        const bool psOk = ValidBytecode(ps);
        const bool asOk = ValidBytecode(as);

        if (FAILED(hr) || !pso) {
            // M2: hashear SOLO bytecodes validados por longitud (limite duro);
            // el rango del subobjeto ya se valido en StreamView.
            const std::string msHash = msOk ? Sha256Hex(ms->pShaderBytecode, ms->BytecodeLength) : std::string();
            const std::string psHash = psOk ? Sha256Hex(ps->pShaderBytecode, ps->BytecodeLength) : std::string();
            const std::string asHash = asOk ? Sha256Hex(as->pShaderBytecode, as->BytecodeLength) : std::string();
            const char* source = !streamOk                    ? "CreatePipelineState(unknown_stream)"
                                 : (!ms                       ? "CreatePipelineState(no_mesh_subobject)"
                                                              : "CreatePipelineState(mesh)");
            // Obs. 3: root_sig_hash si la root signature del stream ya estaba registrada.
            std::string rsHash;
            bool haveRs = false;
            if (streamOk) {
                ID3D12RootSignature* rs = sv.rootSignature();
                if (rs) {
                    std::shared_lock<std::shared_mutex> lk(g_dataMu);
                    auto it = g_rs.find(rs);
                    if (it != g_rs.end() && !it->second.hashHex.empty()) {
                        rsHash = it->second.hashHex;
                        haveRs = true;
                    }
                }
            }
            char hrb[16];
            snprintf(hrb, sizeof hrb, "0x%08x", (unsigned)hr);
            std::string msg = std::string("CreatePipelineState fallo source=") + source + " hr=" + hrb;
            if (!msHash.empty()) msg += " ms_hash=" + msHash;
            if (!psHash.empty()) msg += " ps_hash=" + psHash;
            if (!asHash.empty()) msg += " as_hash=" + asHash;
            DiagLog("warn", msg);
            // Nunca salir en silencio ante un fallo: registrar siempre en logs/failed/.
            PsoFailureContext ctx;
            ctx.layoutHash.clear();  // Hito 1: layout_hash no derivado aun => null
            ctx.rootSigHash = haveRs ? rsHash : std::string();
            ctx.hasFlags = false;
            ctx.reason = source;
            QueuePsoFailure(msHash, psHash, asHash, (int32_t)hr, source, &ctx);
            if (DumpIsEnabled() && (msOk || psOk || asOk)) {
                // M2: ademas del .json, volcar los blobs rechazados (opt-in
                // MESH_HYBRID_DUMP=1). Base: primer hash disponible para no
                // colisionar entre PSOs sin MS pero con PS/AS distintos.
                const std::string base = !msHash.empty() ? msHash
                                         : !psHash.empty() ? psHash
                                         : !asHash.empty() ? asHash
                                                           : std::string("unknown");
                if (msOk) QueueFailedShaderDump(base, "ms", ms->pShaderBytecode, ms->BytecodeLength);
                if (psOk) QueueFailedShaderDump(base, "ps", ps->pShaderBytecode, ps->BytecodeLength);
                if (asOk) QueueFailedShaderDump(base, "as", as->pShaderBytecode, as->BytecodeLength);
            }
            return;
        }

        if (!streamOk) {
            // SUCCEEDED pero stream no reconocido: no podemos saber si es mesh;
            // limpiar un posible mapeo obsoleto por reutilizacion de direccion.
            DiagLog("warn", "CreatePipelineState: stream no reconocido; passthrough sin captura");
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            g_psoMsHash.erase(pso);
            return;
        }
        if (!ms) {
            // PSO no-mesh: B8 si la direccion se reutilizo, borrar mapeo viejo.
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            g_psoMsHash.erase(pso);
            return;
        }
        if (!msOk) {
            DiagLog("warn", "CreatePipelineState: MS bytecode nulo o fuera de limite; se omite captura");
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            g_psoMsHash.erase(pso);
            return;
        }

        const std::string msHash = Sha256Hex(ms->pShaderBytecode, ms->BytecodeLength);
        const std::string psHash = psOk ? Sha256Hex(ps->pShaderBytecode, ps->BytecodeLength) : std::string();
        const std::string asHash = asOk ? Sha256Hex(as->pShaderBytecode, as->BytecodeLength) : std::string();

        ID3D12RootSignature* rs = sv.rootSignature();
        std::string rsHash;
        bool haveRs = false;
        {
            // C1: lectura de g_rs y escritura de g_psoMsHash bajo unique_lock
            // (antes se mutaba g_psoMsHash con shared_lock: data race).
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            if (rs) {
                auto it = g_rs.find(rs);
                if (it != g_rs.end() && !it->second.hashHex.empty()) {
                    rsHash = it->second.hashHex;
                    haveRs = true;
                }
            }
            if (!g_psoMsHash.count(pso) && g_psoMsHash.size() >= kMaxPsoRecs)
                g_psoMsHash.erase(g_psoMsHash.begin());
            g_psoMsHash[pso] = msHash;
        }

        if (DumpIsEnabled()) {
            QueueShaderDump(msHash, "ms", ms->pShaderBytecode, ms->BytecodeLength);
            if (psOk) QueueShaderDump(psHash, "ps", ps->pShaderBytecode, ps->BytecodeLength);
            if (asOk) QueueShaderDump(asHash, "as", as->pShaderBytecode, as->BytecodeLength);
        }

        std::string f;
        JsonAdd(f, "pso_va", JsonPtr(pso));
        JsonAdd(f, "ms_hash", JsonStr(msHash));
        JsonAdd(f, "ps_hash", psOk ? JsonStr(psHash) : "null");
        JsonAdd(f, "as_hash", asOk ? JsonStr(asHash) : "null");
        JsonAdd(f, "root_sig_hash", haveRs ? JsonStr(rsHash) : "null");
        JsonAdd(f, "root_sig_hash_source", haveRs ? "\"serialized_blob\"" : "\"unknown\"");
        JsonAdd(f, "ms_size", JsonU64(ms->BytecodeLength));
        JsonAdd(f, "ps_size", psOk ? JsonU64(ps->BytecodeLength) : "null");
        JsonAdd(f, "as_size", asOk ? JsonU64(as->BytecodeLength) : "null");
        JsonAdd(f, "mesh_group_id", "null");
        Emit("pso", f);
    } catch (...) {
    }
}

void OnCommandSignatureCreated(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, HRESULT hr) {
    if (!LogIsEnabled() || !desc) return;
    // Captura opt-in: exito sin captura no requiere escanear ni registrar.
    if (SUCCEEDED(hr) && sig && !CaptureIsEnabled()) return;
    try {
        // B3 (Hito 6): validar NumArgumentDescs y FAILED(hr) antes de reservar
        // o recorrer pArgumentDescs; nunca leer memoria del juego con un
        // descriptor rechazado.
        constexpr UINT kMaxSignatureArgs = 64;
        if (desc->NumArgumentDescs == 0 || desc->NumArgumentDescs > kMaxSignatureArgs) {
            DiagLog("warn", std::string("OnCommandSignatureCreated: NumArgumentDescs invalido=") +
                                std::to_string(desc->NumArgumentDescs) + " (limite 1.." +
                                std::to_string(kMaxSignatureArgs) + "); se omite");
            return;
        }
        if (!desc->pArgumentDescs) return;
        // B3: NumArgumentDescs ya validado en 1..64 y pArgumentDescs no nulo;
        // recorrer los descriptores es seguro incluso si FAILED(hr) para saber
        // si la firma era DISPATCH_MESH (M2: no perder el fallo en logs/failed/).
        UINT meshArg = 0;
        bool mesh = false;
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            if (desc->pArgumentDescs[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
                mesh = true;
                meshArg = i;
                break;
            }
        }
        if (FAILED(hr)) {
            char hrb[16];
            snprintf(hrb, sizeof hrb, "0x%08x", (unsigned)hr);
            if (mesh) {
                // M2 (Hito 5B restaurado): DiagLog throttled por el propio
                // logger + registro del fallo de firma mesh en logs/failed/.
                DiagLog("warn", std::string("CreateCommandSignature(DISPATCH_MESH) fallo hr=") + hrb +
                                    " args=" + std::to_string(desc->NumArgumentDescs));
                PsoFailureContext ctx;
                ctx.reason = "CreateCommandSignature(mesh)";
                QueuePsoFailure(std::string(), std::string(), std::string(), (int32_t)hr,
                                "CreateCommandSignature(mesh)", &ctx);
            } else {
                DiagLog("warn", std::string("CreateCommandSignature fallo hr=") + hrb +
                                    " args=" + std::to_string(desc->NumArgumentDescs));
            }
            return;
        }
        if (!mesh) return;
        // Hito 6: layout completo (offsets/tipos/prefijos) via helper puro.
        std::vector<mh::emu::IndirectArgDescInput> inputs;
        inputs.reserve(desc->NumArgumentDescs);
        std::vector<UINT> argTypes;
        std::vector<UINT> argOffsets;
        argTypes.reserve(desc->NumArgumentDescs);
        argOffsets.reserve(desc->NumArgumentDescs);
        UINT rawOff = 0;
        UINT rawMeshOff = 0;
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            const D3D12_INDIRECT_ARGUMENT_DESC& d = desc->pArgumentDescs[i];
            mh::emu::IndirectArgDescInput in;
            in.type = static_cast<uint32_t>(d.Type);
            UINT sz = 0;
            switch (d.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: sz = 16; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: sz = 20; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: sz = 12; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: sz = 12; rawMeshOff = rawOff; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: sz = 16; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: sz = 16; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                in.rootParamIndex = d.Constant.RootParameterIndex;
                in.destOffsetDwords = d.Constant.DestOffsetIn32BitValues;
                in.numDwords = d.Constant.Num32BitValuesToSet;
                sz = 4 * d.Constant.Num32BitValuesToSet;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                in.rootParamIndex = d.ConstantBufferView.RootParameterIndex;
                sz = 8;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                in.rootParamIndex = d.ShaderResourceView.RootParameterIndex;
                sz = 8;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                in.rootParamIndex = d.UnorderedAccessView.RootParameterIndex;
                sz = 8;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: sz = 32; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
                in.rootParamIndex = d.IncrementingConstant.RootParameterIndex;
                in.destOffsetDwords = d.IncrementingConstant.DestOffsetIn32BitValues;
                sz = 4;
                break;
            default: break;
            }
            inputs.push_back(in);
            argTypes.push_back(static_cast<UINT>(d.Type));
            argOffsets.push_back(rawOff);
            if (rawOff <= 0xFFFFFFFFu - sz) rawOff += sz;
        }
        const mh::emu::CommandSignatureLayout layout = mh::emu::AnalyzeCommandSignature(
            inputs.empty() ? nullptr : inputs.data(), static_cast<uint32_t>(inputs.size()), desc->ByteStride);
        if (!sig) {
            DiagLog("warn", std::string("CreateCommandSignature(DISPATCH_MESH) sin firma args=") +
                                std::to_string(desc->NumArgumentDescs));
            return;
        }
        SigInfo si;
        si.stride = desc->ByteStride;
        si.numArgs = desc->NumArgumentDescs;
        si.meshArgIndex = meshArg;
        si.meshArgOffset = rawMeshOff;
        si.prefixBytes = rawMeshOff;
        si.totalArgBytes = rawOff;
        si.simple = layout.supported && layout.simple;
        si.layoutSupported = layout.supported;
        si.layoutReason = layout.reason ? layout.reason : "unknown";
        si.argOffsets = argOffsets;
        si.argTypes = argTypes;
        {
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            if (!g_sigs.count(sig) && g_sigs.size() >= kMaxSigRecs) g_sigs.erase(g_sigs.begin());
            g_sigs[sig] = std::move(si);
        }
        auto offsetsJson = [](const std::vector<UINT>& v) {
            std::string s = "[";
            for (size_t i = 0; i < v.size(); ++i) {
                if (i) s += ",";
                s += std::to_string(v[i]);
            }
            s += "]";
            return s;
        };
        auto typesJson = [](const std::vector<UINT>& v) {
            std::string s = "[";
            for (size_t i = 0; i < v.size(); ++i) {
                if (i) s += ",";
                s += "\"" + std::string(mh::emu::IndirectArgTypeName(v[i])) + "\"";
            }
            s += "]";
            return s;
        };
        std::string f;
        JsonAdd(f, "signature_va", JsonPtr(sig));
        JsonAdd(f, "arg_stride", JsonU64(desc->ByteStride));
        JsonAdd(f, "num_args", JsonU64(desc->NumArgumentDescs));
        JsonAdd(f, "mesh_arg_index", JsonU64(meshArg));
        JsonAdd(f, "mesh_arg_offset", JsonU64(rawMeshOff));
        JsonAdd(f, "prefix_bytes", JsonU64(rawMeshOff));
        JsonAdd(f, "total_arg_bytes", JsonU64(rawOff));
        JsonAdd(f, "arg_offsets", offsetsJson(argOffsets));
        JsonAdd(f, "arg_types", typesJson(argTypes));
        JsonAdd(f, "simple", JsonBool(layout.supported && layout.simple));
        JsonAdd(f, "layout_supported", JsonBool(layout.supported));
        JsonAdd(f, "layout_reason", JsonStr(layout.reason ? layout.reason : "unknown"));
        JsonAdd(f, "mesh", "true");
        Emit("command_signature", f);
    } catch (...) {
    }
}

void OnResourceCreated(ID3D12Resource* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap) {
    if (!CaptureIsEnabled() || !res) return;
    try {
        std::unique_lock<std::shared_mutex> lk(g_dataMu);
        RegisterResourceLocked(res, desc, heap);
    } catch (...) {
    }
}

void OnDescriptorHeapCreated(ID3D12Device* dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC* desc) {
    if (!CaptureIsEnabled() || !heap) return;
    try {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        if (desc) hd = *desc;
        else hd = heap->GetDesc();
        HeapRec h;
        // Solo los heaps SHADER_VISIBLE tienen GPU descriptor handle valido;
        // consultarlo en heaps no visibles es error de Debug Layer (id 1315).
        if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
            h.gpuStart = static_cast<uint64_t>(heap->GetGPUDescriptorHandleForHeapStart().ptr);
        } else {
            h.gpuStart = 0;
        }
        h.cpuStart = static_cast<uint64_t>(heap->GetCPUDescriptorHandleForHeapStart().ptr);
        h.count = hd.NumDescriptors;
        h.type = hd.Type;
        h.inc = dev ? dev->GetDescriptorHandleIncrementSize(hd.Type) : 0;
        if (!h.gpuStart || !h.inc || !h.count) return;  // heap no shader-visible: no usable por descriptor table
        std::unique_lock<std::shared_mutex> lk(g_dataMu);
        if (g_heaps.size() >= kMaxHeaps) g_heaps.erase(g_heaps.begin());
        g_heaps.push_back(h);
    } catch (...) {
    }
}

void RecordView(ID3D12Resource* res, uint64_t destPtr, uint64_t va, uint64_t size, bool hasVa, bool isUav) {
    if (!res || !destPtr) return;
    ViewRec v;
    v.va = va;
    v.size = size;
    v.hasVa = hasVa;
    v.isUav = isUav;
    std::unique_lock<std::shared_mutex> lk(g_dataMu);
    if (!g_views.count(destPtr) && g_views.size() >= kMaxViews) g_views.erase(g_views.begin());
    g_views[destPtr] = v;
}

void GetResourceVaLocked(ID3D12Resource* res, uint64_t& va, uint64_t& size, bool& isBuffer) {
    va = 0;
    size = 0;
    isBuffer = false;
    ResourceRec* rec = GetOrRegisterLocked(res);
    if (!rec) return;
    isBuffer = (rec->dim == D3D12_RESOURCE_DIMENSION_BUFFER);
    va = rec->va;
    size = rec->size;
}

void OnSrvCreated(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                  bool hasDesc) {
    if (!CaptureIsEnabled() || !res || !dest.ptr) return;
    try {
        uint64_t va = 0, size = 0;
        bool isBuf = false;
        {
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            GetResourceVaLocked(res, va, size, isBuf);
        }
        if (!isBuf || !va) return;  // solo vistas de buffer (VA != 0)
        uint64_t viewVa = va, viewSize = size;
        bool hasVa = true;
        if (hasDesc && desc) {
            if (desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return;
            const UINT stride = desc->Buffer.StructureByteStride;
            if (stride) {
                const uint64_t off = (uint64_t)desc->Buffer.FirstElement * stride;
                if (off > UINT64_MAX - va) return;
                viewVa = va + off;
                viewSize = (uint64_t)desc->Buffer.NumElements * stride;
            }
        }
        RecordView(res, (uint64_t)dest.ptr, viewVa, viewSize, hasVa, false);
    } catch (...) {
    }
}

void OnUavCreated(ID3D12Resource* res, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                  bool hasDesc) {
    if (!CaptureIsEnabled() || !res || !dest.ptr) return;
    try {
        uint64_t va = 0, size = 0;
        bool isBuf = false;
        {
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            GetResourceVaLocked(res, va, size, isBuf);
        }
        if (!isBuf || !va) return;
        uint64_t viewVa = va, viewSize = size;
        bool hasVa = true;
        if (hasDesc && desc) {
            if (desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return;
            const UINT stride = desc->Buffer.StructureByteStride;
            if (stride) {
                const uint64_t off = (uint64_t)desc->Buffer.FirstElement * stride;
                if (off > UINT64_MAX - va) return;
                viewVa = va + off;
                viewSize = (uint64_t)desc->Buffer.NumElements * stride;
            }
        }
        RecordView(res, (uint64_t)dest.ptr, viewVa, viewSize, hasVa, true);
    } catch (...) {
    }
}

// -------------------------------------------------------- command list ------
void ClState::emuDirtyReset() noexcept {
    if (emuActive) {
        emuActive = false;
        g_activeEmuCls.fetch_sub(1, std::memory_order_relaxed);
    }
    compute_state_dirty = false;
    graphics_state_dirty = false;
    emuBoundTopoTri = false;
    emuBoundOffValid = false;
    emuBoundIbSize = 0;
    emuBoundIbFmt = 0;
    std::memset(emuBoundOff, 0, sizeof(emuBoundOff));
    emuBoundComputeRs = nullptr;
    emuBoundGfxRs = nullptr;
    emuBoundArgsVer = 0;
    emuBoundScratchVA = 0;
}

bool AnyEmuActive() noexcept {
    return g_activeEmuCls.load(std::memory_order_relaxed) > 0;
}

void SetEmuActive(ClState& s, bool active) noexcept {
    if (active) {
        // Red de seguridad (paridad Rust v0.10.7): activar emulacion marca
        // ambos stages dirty aunque ya estuviera activa; los call sites
        // refinan despues el flag concreto.
        s.compute_state_dirty = true;
        s.graphics_state_dirty = true;
    }
    if (s.emuActive == active) return;
    s.emuActive = active;
    if (active)
        g_activeEmuCls.fetch_add(1, std::memory_order_relaxed);
    else
        g_activeEmuCls.fetch_sub(1, std::memory_order_relaxed);
}

void ClState::clearPendingDispatches() noexcept {
    pendingDispatches.clear();
    pendingAllocs.clear();
    pendingLastStateVer = 0;
    SetHasPendingDispatches(*this, false);
}

bool AnyPendingDispatches() noexcept {
    return g_pendingDispatchCls.load(std::memory_order_acquire) > 0;
}

void SetHasPendingDispatches(ClState& s, bool has) noexcept {
    if (s.hasPendingDispatches == has) return;
    s.hasPendingDispatches = has;
    if (has)
        g_pendingDispatchCls.fetch_add(1, std::memory_order_release);
    else
        g_pendingDispatchCls.fetch_sub(1, std::memory_order_release);
}

void OnCmdReset(void* cl, void* pso) {
    try {
        bool evicted = false;
        if (auto s = ClForWrite(cl, &evicted)) {
            s->fullReset(pso);
            s->emuUploadReset();
        }
        (void)evicted;
    } catch (...) {
    }
}
void OnCmdClearState(void* cl, void* pso) {
    try {
        bool evicted = false;
        if (auto s = ClForWrite(cl, &evicted)) {
            // ClearState no descarta comandos ya grabados: conservar los slots
            // del upload ring hasta ExecuteCommandLists/Reset.
            s->fullReset(pso);
        }
        (void)evicted;
    } catch (...) {
    }
}
void OnCmdClose(void* cl) {
    try {
        bool evicted = false;
        if (auto s = ClForWrite(cl, &evicted)) s->fullReset(nullptr);
        (void)evicted;
    } catch (...) {
    }
}
void OnClEnhancedBarrier(void* cl) noexcept {
    try {
        if (auto s = GetClState(cl)) s->enhancedBarriersSeen = true;
    } catch (...) {
    }
}
void OnCmdDestroyed(void* cl) noexcept {
    if (!cl) return;
    try {
        std::unique_lock<std::shared_mutex> lk(g_clMu);
        g_cl.erase(cl);
        // Limpia tambien la ventana FIFO para no dejar entradas pendientes de
        // este puntero (la reutilizacion de direccion queda protegida por id).
        for (auto it = g_clOrder.begin(); it != g_clOrder.end();) {
            if (it->first == cl)
                it = g_clOrder.erase(it);
            else
                ++it;
        }
    } catch (...) {
    }
}
void OnCmdSetPso(void* cl, void* pso) {
    try {
        if (auto s = FindCl(cl)) {
            s->pso = pso;
            s->bump();
        }
    } catch (...) {
    }
}
void OnCmdSetRootSignature(void* cl, bool graphics, void* rs) {
    if (mh::emu::TraceRootsEnabled()) {
        mh::emu::TraceClRsEvent(reinterpret_cast<uintptr_t>(cl), graphics ? "host_gfx_rs" : "host_cs_rs",
                                graphics, reinterpret_cast<uintptr_t>(rs));
    }
    try {
        if (auto s = FindCl(cl)) {
            (graphics ? s->gfx : s->cmp).reset(rs);
            if (graphics) {
                s->graphics_state_dirty = false;
                s->emuBoundGfxRs = nullptr;
                s->emuBoundArgsVer = 0;
                s->emuBoundOffValid = false;
            } else {
                s->compute_state_dirty = false;
                s->emuBoundComputeRs = nullptr;
                s->emuBoundOffValid = false;
            }
            if (!s->graphics_state_dirty && !s->compute_state_dirty) {
                SetEmuActive(*s, false);
            }
            s->bump();
        }
    } catch (...) {
    }
}
void OnCmdRootTable(void* cl, bool graphics, UINT rootParam, uint64_t gpuHandle) {
    if (rootParam >= kMaxRootParams) return;
    try {
        if (auto s = FindCl(cl)) {
            if (RootArg* a = (graphics ? s->gfx : s->cmp).at(rootParam)) {
                a->kind = RootArg::Table;
                a->value = gpuHandle;
                a->consts.clear();
                s->bump();
            }
        }
    } catch (...) {
    }
}
void OnCmdRootConst1(void* cl, bool graphics, UINT rootParam, UINT value, UINT offset) {
    if (rootParam >= kMaxRootParams || offset >= kMaxConstDwords) return;
    try {
        if (auto s = FindCl(cl)) {
            if (RootArg* a = (graphics ? s->gfx : s->cmp).at(rootParam)) {
                a->kind = RootArg::Consts;
                if (a->consts.size() <= offset) a->consts.resize((size_t)offset + 1);
                a->consts[offset] = value;
                s->bump();
            }
        }
    } catch (...) {
    }
}
void OnCmdRootConstN(void* cl, bool graphics, UINT rootParam, UINT num, const void* data, UINT offset) {
    // C2: validar rango en 64 bits antes de resize/memcpy (offset+num no debe
    // envolver uint32).
    if (rootParam >= kMaxRootParams || !data) return;
    if (!num || num > kMaxConstDwords || !ConstRangeOk(offset, num, kMaxConstDwords)) return;
    try {
        if (auto s = FindCl(cl)) {
            if (RootArg* a = (graphics ? s->gfx : s->cmp).at(rootParam)) {
                a->kind = RootArg::Consts;
                const size_t end = (size_t)offset + (size_t)num;
                if (a->consts.size() < end) a->consts.resize(end);
                memcpy(a->consts.data() + offset, data, (size_t)num * sizeof(UINT));
                s->bump();
            }
        }
    } catch (...) {
    }
}
void OnCmdRootVa(void* cl, bool graphics, int vaKind, UINT rootParam, uint64_t va) {
    if (rootParam >= kMaxRootParams) return;
    try {
        if (auto s = FindCl(cl)) {
            if (RootArg* a = (graphics ? s->gfx : s->cmp).at(rootParam)) {
                a->kind = (vaKind == kVaCbv) ? RootArg::Cbv : (vaKind == kVaSrv) ? RootArg::Srv : RootArg::Uav;
                a->value = va;
                a->consts.clear();
                s->bump();
            }
        }
    } catch (...) {
    }
}
void OnCmdTopology(void* cl, D3D12_PRIMITIVE_TOPOLOGY topo) {
    try {
        if (auto s = FindCl(cl)) {
            s->topo = (uint32_t)topo;
            s->emuBoundTopoTri = false;
            s->bump();
        }
    } catch (...) {
    }
}
void OnCmdIndexBuffer(void* cl, const D3D12_INDEX_BUFFER_VIEW* view) {
    try {
        if (auto s = FindCl(cl)) {
            s->hasIb = view != nullptr;
            if (view) s->ib = *view;
            else s->ib = {};
            s->emuBoundIbSize = 0;
            s->emuBoundIbFmt = 0;
            s->bump();
        }
    } catch (...) {
    }
}
void OnCmdVertexBuffers(void* cl, UINT startSlot, UINT num, const D3D12_VERTEX_BUFFER_VIEW* views) {
    // C2: acotar startSlot+num antes de indexar views[] y evitar overflow uint32.
    if (startSlot >= 64 || num > 64 || (uint64_t)startSlot + (uint64_t)num > 64) return;
    try {
        auto s = FindCl(cl);
        if (!s) return;
        for (UINT k = 0; k < num; ++k) {
            const UINT slot = startSlot + k;
            const bool present = views && views[k].BufferLocation;
            auto it = std::find_if(s->vbs.begin(), s->vbs.end(), [slot](const auto& p) { return p.first == slot; });
            if (!present) {
                if (it != s->vbs.end()) s->vbs.erase(it);
            } else if (it != s->vbs.end()) {
                it->second = views[k];
            } else if (s->vbs.size() < 64) {
                s->vbs.emplace_back(slot, views[k]);
            }
            s->bump();
        }
    } catch (...) {
    }
}

void OnCmdWrite(void* cl, ID3D12Resource* dst, int writeKind) {
    if (!CaptureIsEnabled() || !dst) return;
    try {
        uint64_t va = 0, size = 0, seq = 0;
        uint32_t writes = 0;
        {
            std::unique_lock<std::shared_mutex> lk(g_dataMu);
            ResourceRec* rec = GetOrRegisterLocked(dst);
            if (!rec) return;
            seq = g_writeSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
            rec->lastWriteSeq.store(seq, std::memory_order_relaxed);
            writes = rec->writeCount.fetch_add(1, std::memory_order_relaxed) + 1;
            rec->lastWriteKind.store(writeKind, std::memory_order_relaxed);
            rec->lastDispatchSeq.store(g_dispatchSeq.load(std::memory_order_relaxed), std::memory_order_relaxed);
            rec->dirty.store(true, std::memory_order_relaxed);
            va = rec->va;
            size = rec->size;
        }
        // M8: el logger se invoca fuera de g_dataMu (nunca anidar locks).
        if (va) {
            std::string f;
            JsonAdd(f, "cmdlist_va", cl ? JsonPtr(cl) : "null");
            JsonAdd(f, "va", JsonPtr((void*)(uintptr_t)va));
            JsonAdd(f, "size", JsonU64(size));
            JsonAdd(f, "kind", JsonStr(WriteKindName(writeKind)));
            JsonAdd(f, "write_seq", JsonU64(seq));
            JsonAdd(f, "writes", JsonU64(writes));
            // throttle por (kind, va): los eventos repetidos no inundan la cola
            Emit("buffer_write", f, "bw:" + std::to_string(writeKind) + ":" + std::to_string(va));
        }
    } catch (...) {
    }
}

void OnCmdDispatchMesh(void* cl, UINT x, UINT y, UINT z, bool emulated) {
    if (!CaptureIsEnabled()) return;
    try {
        auto s = FindCl(cl);
        if (!s) return;
        const uint64_t dseq = g_dispatchSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        DispatchCtx ctx;
        {
            std::shared_lock<std::shared_mutex> lk(g_dataMu);
            CaptureDispatchLocked(*s, cl, dseq, ctx);
        }
        std::string f;
        JsonAdd(f, "cmdlist_va", ctx.cmdlistVa);
        JsonAdd(f, "pso_va", ctx.psoVa);
        JsonAdd(f, "pso_ms_hash", ctx.psoMsHash);
        JsonAdd(f, "topology", ctx.topology);
        JsonAdd(f, "x", JsonU64(x));
        JsonAdd(f, "y", JsonU64(y));
        JsonAdd(f, "z", JsonU64(z));
        JsonAdd(f, "groups", JsonU64(GroupsMul3(x, y, z)));
        JsonAdd(f, "dispatch_seq", JsonU64(dseq));
        JsonAdd(f, "emulated", JsonBool(emulated));
        JsonAdd(f, "buffers", ctx.buffersJson);
        Emit("dispatch_mesh", f, "dm:" + ctx.dedupe + ":" + std::to_string(x) + ":" + std::to_string(y) + ":" +
                                    std::to_string(z));
    } catch (...) {
    }
}

void OnCmdExecuteIndirect(void* cl, void* sig, UINT maxCount, ID3D12Resource* args, UINT64 argsOff,
                          ID3D12Resource* count, UINT64 countOff) {
    if (!CaptureIsEnabled() || !sig) return;
    try {
        SigInfo si;
        bool mesh = false;
        {
            std::shared_lock<std::shared_mutex> lk(g_dataMu);
            auto it = g_sigs.find(sig);
            if (it != g_sigs.end()) {
                mesh = true;
                si = it->second;
            }
        }
        if (!mesh) return;
        auto s = FindCl(cl);
        if (!s) return;
        uint64_t argsBase = 0, countBase = 0;
        try {
            if (args) argsBase = (uint64_t)args->GetGPUVirtualAddress();
            if (count) countBase = (uint64_t)count->GetGPUVirtualAddress();
        } catch (...) {
        }
        // M6: validar base != 0 y offset+base sin overflow de 64 bits.
        const bool hasArgsBase = args && argsBase != 0;
        uint64_t argsVa = 0;
        const bool hasArgsVa = hasArgsBase && VaAddOk(argsBase, argsOff, argsVa);
        const bool hasCountBase = count && countBase != 0;
        uint64_t countVa = 0;
        const bool hasCountVa = hasCountBase && VaAddOk(countBase, countOff, countVa);

        const uint64_t dseq = g_dispatchSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        DispatchCtx ctx;
        {
            std::shared_lock<std::shared_mutex> lk(g_dataMu);
            CaptureDispatchLocked(*s, cl, dseq, ctx);
        }
        std::string f;
        JsonAdd(f, "cmdlist_va", ctx.cmdlistVa);
        JsonAdd(f, "pso_va", ctx.psoVa);
        JsonAdd(f, "pso_ms_hash", ctx.psoMsHash);
        JsonAdd(f, "topology", ctx.topology);
        JsonAdd(f, "signature_va", JsonPtr(sig));
        JsonAdd(f, "signature_stride", JsonU64(si.stride));
        JsonAdd(f, "signature_num_args", JsonU64(si.numArgs));
        JsonAdd(f, "signature_mesh_arg_offset", JsonU64(si.meshArgOffset));
        JsonAdd(f, "signature_prefix_bytes", JsonU64(si.prefixBytes));
        JsonAdd(f, "signature_layout_supported", JsonBool(si.layoutSupported));
        JsonAdd(f, "max_count", JsonU64(maxCount));
        JsonAdd(f, "arg_buffer_base_va", hasArgsBase ? JsonPtr((void*)(uintptr_t)argsBase) : "null");
        JsonAdd(f, "arg_buffer_offset", JsonU64(argsOff));
        JsonAdd(f, "arg_buffer_va", hasArgsVa ? JsonPtr((void*)(uintptr_t)argsVa) : "null");
        JsonAdd(f, "arg_stride", JsonU64(si.stride));
        JsonAdd(f, "count_buffer_base_va", hasCountBase ? JsonPtr((void*)(uintptr_t)countBase) : "null");
        JsonAdd(f, "count_buffer_offset", count ? JsonU64(countOff) : "null");
        // count_buffer_va solo si hay base != 0 y la suma no desborda.
        if (hasCountVa) JsonAdd(f, "count_buffer_va", JsonPtr((void*)(uintptr_t)countVa));
        JsonAdd(f, "groups", "null");
        JsonAdd(f, "groups_note", "\"gpu-only\"");
        JsonAdd(f, "args", "null");
        JsonAdd(f, "dispatch_seq", JsonU64(dseq));
        JsonAdd(f, "buffers", ctx.buffersJson);
        Emit("execute_indirect_mesh", f,
             "ei:" + ctx.dedupe + ":" + std::to_string((uintptr_t)sig) + ":" + std::to_string(maxCount) + ":" +
                 std::to_string(argsBase) + ":" + std::to_string(argsOff) + ":" + std::to_string(countBase) + ":" +
                 std::to_string(countOff));
    } catch (...) {
    }
}

}  // namespace track
}  // namespace mh
