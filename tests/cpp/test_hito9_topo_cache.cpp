// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Pruebas unitarias Hito 9 (Bloque 2): TopologyCache VRAM (Tier-0 Indexed).
// Paridad con refs/mesh-hybrid-rs/crates/mh-emu/src/topo_cache.rs:
//  - parseo de entorno (MESH_HYBRID_TOPO_CACHE)
//  - TopoCacheStore: hit/miss, invalidacion selectiva/bus, LRU por budget
//  - BuildTopoDepsKey: rechazo CBV en heap UPLOAD, determinismo y tracked VAs
//  - ResolveTopoDeps: mapeo (space,reg) -> root params directos/tablas
//  - COMPACT_IB_HLSL: las 3 funciones de entrada del compactor
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../src/proxy/topo_cache.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito9_topo_cache: %s\n", what);
        ++g_failures;
    }
}

using namespace mh::emu;
namespace track = mh::track;

TopologyCacheKey MkKey(uint64_t pso, uint32_t nx, uint32_t ny, uint64_t deps) {
    TopologyCacheKey k{};
    k.psoKey = pso;
    k.ox = 0;
    k.oy = 0;
    k.oz = 0;
    k.nx = nx;
    k.ny = ny;
    k.nz = 1;
    k.depsHash = deps;
    return k;
}

RsParamLayout MkParam(uint32_t type, uint32_t reg, uint32_t space, uint32_t dwords = 0) {
    RsParamLayout p{};
    p.type = type;
    p.shaderRegister = reg;
    p.space = space;
    p.numDwords = dwords;
    return p;
}

track::RootArg ArgSrv(uint64_t va) {
    track::RootArg a{};
    a.kind = track::RootArg::Srv;
    a.value = va;
    return a;
}
track::RootArg ArgCbv(uint64_t va) {
    track::RootArg a{};
    a.kind = track::RootArg::Cbv;
    a.value = va;
    return a;
}
track::RootArg ArgTable(uint64_t hdl) {
    track::RootArg a{};
    a.kind = track::RootArg::Table;
    a.value = hdl;
    return a;
}
track::RootArg ArgConsts(std::vector<UINT> vals) {
    track::RootArg a{};
    a.kind = track::RootArg::Consts;
    a.consts = std::move(vals);
    return a;
}

void TestEnv() {
    Check(TopoCacheEnabledFromEnv(nullptr), "env nullptr (ausente) => auto/true");
    Check(TopoCacheEnabledFromEnv("auto"), "env auto => true");
    Check(TopoCacheEnabledFromEnv("on"), "env on => true");
    Check(!TopoCacheEnabledFromEnv("off"), "env off => false");
    Check(!TopoCacheEnabledFromEnv("OFF"), "env OFF => false");
    Check(!TopoCacheEnabledFromEnv(" Off "), "env ' Off ' (trim) => false");
    Check(!TopoCacheEnabledFromEnv("0"), "env 0 => false");
    Check(!TopoCacheEnabledFromEnv("false"), "env false => false");
    Check(!TopoCacheEnabledFromEnv("FaLsE"), "env FaLsE => false");
    Check(!TopoCacheEnabledFromEnv("no"), "env no => false");
    Check(TopoCacheEnabledFromEnv("1"), "env 1 => true");
}

void TestHitMiss() {
    TopoCacheStore<uint32_t> store(4096);
    const InvSnapshot inv = CurrentInvSnapshot();
    const TopologyCacheKey k1 = MkKey(10, 9, 9, 100);
    Check(store.Get(k1) == nullptr, "k1 miss inicial");
    Check(store.misses == 1, "k1 miss contado");
    store.Insert(k1, 42u, {0x1000}, false, 1024, inv);
    uint32_t* v = store.Get(k1);
    Check(v != nullptr && *v == 42u, "k1 hit tras insert");
    Check(store.hits == 1, "k1 hit contado");
    Check(store.len() == 1 && store.totalBytes() == 1024, "estado tras insert");

    const TopologyCacheKey kDims = MkKey(10, 27, 30, 100);
    Check(store.Get(kDims) == nullptr, "dims distintas => miss");
    const TopologyCacheKey kSrv = MkKey(10, 9, 9, 200);
    Check(store.Get(kSrv) == nullptr, "deps_hash distinto (SRV distinta) => miss");
    Check(store.misses == 3, "total misses = 3");

    // Reemplazo de clave existente no cuenta como eviction.
    store.Insert(k1, 43u, {0x1000}, false, 1024, inv);
    uint32_t* v2 = store.Get(k1);
    Check(v2 != nullptr && *v2 == 43u, "reemplazo actualiza valor");
    Check(store.evictions == 0, "reemplazo no evicta");
    Check(store.totalBytes() == 1024, "reemplazo conserva budget");
}

void TestInvalidations() {
    TopoCacheStore<uint32_t> store(8192);
    const InvSnapshot inv = CurrentInvSnapshot();
    const TopologyCacheKey kA = MkKey(1, 9, 9, 10);
    const TopologyCacheKey kB = MkKey(2, 9, 9, 20);
    const TopologyCacheKey kTbl = MkKey(3, 9, 9, 30);
    store.Insert(kA, 1u, {0x2000}, false, 1024, inv);
    store.Insert(kB, 2u, {0x5000}, false, 1024, inv);
    store.Insert(kTbl, 3u, {}, true, 1024, inv);

    // CopyBufferRegion solapando 0x2000 invalida solo kA.
    store.InvalidateVaRange(0x1800, 0x1000);
    Check(store.Get(kA) == nullptr, "InvalidateVaRange invalida kA");
    Check(store.totalBytes() == 2048, "InvalidateVaRange libera solo kA");
    uint32_t* vb = store.Get(kB);
    Check(vb != nullptr && *vb == 2u, "InvalidateVaRange conserva kB");

    // PSO liberado invalida solo su psoKey.
    store.InvalidatePso(2);
    Check(store.Get(kB) == nullptr, "InvalidatePso invalida kB");

    // Descriptor mutado invalida entradas table-backed en el siguiente Get.
    NotifyDescriptorMutated();
    Check(store.Get(kTbl) == nullptr, "NotifyDescriptorMutated invalida kTbl en Get");

    // Bus NotifyPsoReleased.
    const TopologyCacheKey kC = MkKey(5, 4, 4, 50);
    store.Insert(kC, 5u, {}, false, 1024, CurrentInvSnapshot());
    Check(store.Get(kC) != nullptr, "kC hit antes de PSO release");
    NotifyPsoReleased(5);
    store.SyncGlobalInvalidations();
    Check(store.Get(kC) == nullptr, "NotifyPsoReleased + Sync invalida kC");

    // NotifyResourceMutated(0) invalida todo via allGen.
    const TopologyCacheKey kD = MkKey(6, 4, 4, 60);
    store.Insert(kD, 6u, {}, false, 1024, CurrentInvSnapshot());
    Check(store.Get(kD) != nullptr, "kD hit antes de AllGen");
    NotifyResourceMutated(0);
    store.SyncGlobalInvalidations();
    Check(store.Get(kD) == nullptr, "NotifyResourceMutated(0) invalida todo");

    // InvalidateAll directo.
    const TopologyCacheKey kE = MkKey(7, 4, 4, 70);
    store.Insert(kE, 7u, {}, false, 1024, CurrentInvSnapshot());
    store.InvalidateAll();
    Check(store.empty() && store.totalBytes() == 0, "InvalidateAll vacia el store");
    Check(store.Get(kE) == nullptr, "InvalidateAll => miss");
}

void TestLru() {
    TopoCacheStore<uint32_t> store(2048);
    const InvSnapshot inv = CurrentInvSnapshot();
    const TopologyCacheKey k1 = MkKey(1, 1, 1, 1);
    const TopologyCacheKey k2 = MkKey(1, 2, 1, 1);
    const TopologyCacheKey k3 = MkKey(1, 3, 1, 1);
    store.Insert(k1, 11u, {}, false, 1024, inv);
    store.Insert(k2, 22u, {}, false, 1024, inv);
    uint32_t* v1 = store.Get(k1);
    Check(v1 != nullptr && *v1 == 11u, "LRU: k1 tocado");
    store.Insert(k3, 33u, {}, false, 1024, inv);
    Check(store.evictions == 1, "LRU: 1 expulsion");
    Check(store.totalBytes() == 2048, "LRU: budget exacto 2048");
    Check(store.Get(k2) == nullptr, "LRU: k2 expulsado");
    uint32_t* a1 = store.Get(k1);
    uint32_t* a3 = store.Get(k3);
    Check(a1 != nullptr && *a1 == 11u, "LRU: k1 conservado");
    Check(a3 != nullptr && *a3 == 33u, "LRU: k3 conservado");

    // coste > maxBytes no inserta (y no deja bytes huerfanos).
    TopoCacheStore<uint32_t> tinyStore(256);
    tinyStore.Insert(k1, 1u, {}, false, 512, inv);
    Check(tinyStore.empty() && tinyStore.totalBytes() == 0, "coste > budget no inserta");
}

void TestBuildTopoDepsKey() {
    TopoDeps deps{};
    deps.eligible = true;
    deps.cbvRootParams = {0};
    deps.maxVerts = 64;
    deps.maxPrims = 98;
    track::BindState bs{};
    bs.args.push_back(ArgCbv(0x9000));
    auto uploadFn = [](uint64_t va) -> bool { return va == 0x9000; };
    auto notUploadFn = [](uint64_t) -> bool { return false; };
    Check(!BuildTopoDepsKey(deps, bs, uploadFn).has_value(), "CBV en UPLOAD => rechazado");
    Check(BuildTopoDepsKey(deps, bs, notUploadFn).has_value(), "CBV no-UPLOAD => aceptado");

    // Determinismo y sensibilidad a VA/handle/consts; tracked VAs exactas.
    TopoDeps d2{};
    d2.eligible = true;
    d2.srvRootParams = {0};
    d2.cbvRootParams = {1};
    d2.constRootParams = {2};
    d2.tableRootParams = {3};
    d2.maxVerts = 64;
    d2.maxPrims = 98;
    track::BindState b2{};
    b2.args.push_back(ArgSrv(0x1000));
    b2.args.push_back(ArgCbv(0x2000));
    b2.args.push_back(ArgConsts({1u, 2u, 3u}));
    b2.args.push_back(ArgTable(0x3000));
    auto r1 = BuildTopoDepsKey(d2, b2, notUploadFn);
    auto r2 = BuildTopoDepsKey(d2, b2, notUploadFn);
    Check(r1.has_value() && r2.has_value(), "key completa valida");
    if (r1 && r2) {
        Check(r1->hash == r2->hash, "hash determinista");
        Check(r1->trackedVas.size() == 2 && r1->trackedVas[0] == 0x1000 && r1->trackedVas[1] == 0x2000,
              "trackedVas contiene SRV y CBV");
    }
    if (r1) {
        track::BindState bVa = b2;
        bVa.args[0] = ArgSrv(0x1004);
        auto rVa = BuildTopoDepsKey(d2, bVa, notUploadFn);
        Check(rVa.has_value() && rVa->hash != r1->hash, "hash cambia al cambiar VA SRV");

        track::BindState bHdl = b2;
        bHdl.args[3] = ArgTable(0x3008);
        auto rHdl = BuildTopoDepsKey(d2, bHdl, notUploadFn);
        Check(rHdl.has_value() && rHdl->hash != r1->hash, "hash cambia al cambiar handle de tabla");

        track::BindState bConst = b2;
        bConst.args[2] = ArgConsts({1u, 2u, 4u});
        auto rConst = BuildTopoDepsKey(d2, bConst, notUploadFn);
        Check(rConst.has_value() && rConst->hash != r1->hash, "hash cambia al cambiar root constants");
    }

    // Bindings ausentes o invalidos => nullopt.
    TopoDeps dMissing = d2;
    dMissing.srvRootParams = {5};
    Check(!BuildTopoDepsKey(dMissing, b2, notUploadFn).has_value(), "root param SRV ausente => nullopt");
    track::BindState bZeroSrv = b2;
    bZeroSrv.args[0] = ArgSrv(0);
    Check(!BuildTopoDepsKey(d2, bZeroSrv, notUploadFn).has_value(), "SRV VA=0 => nullopt");
    TopoDeps dWrongKind = d2;
    dWrongKind.srvRootParams = {1};
    Check(!BuildTopoDepsKey(dWrongKind, b2, notUploadFn).has_value(), "kind incorrecto => nullopt");
}

void TestResolveTopoDeps() {
    mh::dxil::StaticTopologyInfo info{};
    info.eligible = true;
    info.srv_bindings = {{0, 0}};
    info.cbv_bindings = {{0, 1}, {0, 2}};
    info.uses_group_id = true;
    info.const_prim_count = 98u;
    info.max_verts = 64;
    info.max_prims = 98;
    std::vector<RsParamLayout> params;
    params.push_back(MkParam(3, 0, 0));  // root 0: SRV t0 space0
    params.push_back(MkParam(2, 1, 0));  // root 1: CBV b1 space0
    params.push_back(MkParam(1, 2, 0, 4));  // root 2: 32-bit consts b2 space0
    params.push_back(MkParam(0, 0, 0));  // root 3: descriptor table

    TopoDeps deps = ResolveTopoDeps(info, params);
    Check(deps.eligible, "ResolveTopoDeps directo eligible");
    Check(deps.srvRootParams == std::vector<uint32_t>{0}, "ResolveTopoDeps srv root 0");
    Check(deps.cbvRootParams == std::vector<uint32_t>{1}, "ResolveTopoDeps cbv root 1");
    Check(deps.constRootParams == std::vector<uint32_t>{2}, "ResolveTopoDeps const root 2");
    Check(!deps.hasTableDep && deps.tableRootParams.empty(), "ResolveTopoDeps sin dependencia de tabla");
    Check(deps.usesGroupId, "ResolveTopoDeps uses_group_id");
    Check(deps.constPrimCount.has_value() && *deps.constPrimCount == 98u, "ResolveTopoDeps const_prim_count");
    Check(deps.maxVerts == 64u && deps.maxPrims == 98u, "ResolveTopoDeps max verts/prims");
    Check(deps.noDegenerates, "ResolveTopoDeps no_degenerates (const==max_prims)");

    // const_prim_count distinto de max_prims => hay degenerados.
    mh::dxil::StaticTopologyInfo infoDeg = info;
    infoDeg.const_prim_count = 50u;
    TopoDeps dDeg = ResolveTopoDeps(infoDeg, params);
    Check(dDeg.eligible && !dDeg.noDegenerates, "ResolveTopoDeps degenerados si const != max_prims");

    // Binding en descriptor table => has_table_dep y todos los table root params.
    mh::dxil::StaticTopologyInfo infoTbl = info;
    infoTbl.srv_bindings = {{2, 7}};
    infoTbl.cbv_bindings.clear();
    TopoDeps dTbl = ResolveTopoDeps(infoTbl, params);
    Check(dTbl.eligible && dTbl.hasTableDep, "ResolveTopoDeps tabla => has_table_dep");
    Check(dTbl.tableRootParams == std::vector<uint32_t>{3}, "ResolveTopoDeps tabla root 3");
    Check(dTbl.srvRootParams.empty() && dTbl.cbvRootParams.empty(), "ResolveTopoDeps tabla sin directos");

    // Sin mapeo posible => ineligible conservador.
    mh::dxil::StaticTopologyInfo infoUnmapped = info;
    infoUnmapped.srv_bindings = {{3, 9}};
    infoUnmapped.cbv_bindings.clear();
    std::vector<RsParamLayout> noTables;
    noTables.push_back(MkParam(3, 0, 0));
    TopoDeps dUnmapped = ResolveTopoDeps(infoUnmapped, noTables);
    Check(!dUnmapped.eligible, "ResolveTopoDeps sin mapeo => ineligible");

    // Info ineligible o max_prims=0 => default.
    mh::dxil::StaticTopologyInfo infoBad = info;
    infoBad.eligible = false;
    Check(!ResolveTopoDeps(infoBad, params).eligible, "ResolveTopoDeps info ineligible");
    mh::dxil::StaticTopologyInfo infoZero = info;
    infoZero.max_prims = 0;
    Check(!ResolveTopoDeps(infoZero, params).eligible, "ResolveTopoDeps max_prims=0 => ineligible");
}

void TestInsertOversizePreserves() {
    TopoCacheStore<uint32_t> store(2048);
    const InvSnapshot inv = CurrentInvSnapshot();
    const TopologyCacheKey k1 = MkKey(21, 1, 1, 1);
    const TopologyCacheKey k2 = MkKey(21, 2, 1, 1);
    const TopologyCacheKey kBig = MkKey(21, 3, 1, 1);
    store.Insert(k1, 11u, {}, false, 1024, inv);
    store.Insert(k2, 22u, {}, false, 1024, inv);
    Check(store.len() == 2 && store.totalBytes() == 2048 && store.evictions == 0,
          "oversize: estado inicial lleno");
    store.Insert(kBig, 33u, {}, false, 4096, inv);
    Check(store.len() == 2 && store.totalBytes() == 2048 && store.evictions == 0,
          "oversize: coste > maxBytes no evicta ni vacia");
    uint32_t* v1 = store.Get(k1);
    Check(v1 != nullptr && *v1 == 11u, "oversize: conserva entrada antigua");
    Check(store.Get(kBig) == nullptr, "oversize: entrada nueva no insertada");
    store.Insert(k1, 99u, {}, false, 4096, inv);
    uint32_t* v1b = store.Get(k1);
    Check(v1b != nullptr && *v1b == 11u && store.len() == 2 && store.totalBytes() == 2048,
          "oversize: no borra clave existente");
}

void TestTrackedBufferUnregister() {
    const uintptr_t ptr = static_cast<uintptr_t>(0x5A5A1000ull);
    const uint64_t va = 0x7A0000100000ull;
    const uint64_t sz = 0x2000ull;
    RegisterTrackedBuffer(ptr, va, sz, true);
    Check(IsUploadHeapVa(va), "tracked: UPLOAD VA detectada");
    Check(IsUploadHeapVa(va + 0x1000ull), "tracked: offset interior UPLOAD");
    Check(!IsUploadHeapVa(va + sz), "tracked: fuera de rango no UPLOAD");
    TopoCacheStore<uint32_t> store(4096);
    const TopologyCacheKey k = MkKey(31, 7, 7, 310);
    store.Insert(k, 7u, {va}, false, 1024, CurrentInvSnapshot());
    Check(store.Get(k) != nullptr, "tracked: entrada insertada");
    UnregisterTrackedBuffer(ptr);
    Check(!IsUploadHeapVa(va), "tracked: Unregister quita UPLOAD");
    store.SyncGlobalInvalidations();
    Check(store.Get(k) == nullptr, "tracked: Unregister invalida entrada dependiente");
}

void TestPendingRbSlots() {
    // 1) Slot no enviado (submitted=false): no se consume ni libera.
    {
        TopoRbSlotTable tbl(4);
        TopoRbHandle h{};
        Check(tbl.Reserve(0, &h) && tbl.Owns(h.slot, h.token), "rb: reserva slot libre");
        TopoGpuEntry e;
        e.pendingRb = h;
        uint32_t counts[4] = {77u, 0, 0, 0};
        bool stale = false;
        Check(!TryPromotePendingRb(e, tbl, counts, 1000, &stale), "rb: no enviado no promociona");
        Check(!stale && !e.resolvedIndexCount.has_value(), "rb: no enviado no resuelve");
        Check(e.pendingRb.has_value() && e.pendingRb->slot == h.slot && e.pendingRb->token == h.token,
              "rb: no enviado conserva pendingRb");
        Check(tbl.Owns(h.slot, h.token) && !tbl.IsSubmitted(h.slot, h.token),
              "rb: no enviado no libera slot");
    }
    // 2) Enviado con fence F y completed < F: no consume ni recicla; varios frames.
    {
        TopoRbSlotTable tbl(4);
        TopoRbHandle h1{};
        Check(tbl.Reserve(0, &h1), "rb: reserva h1");
        Check(tbl.MarkSubmitted(h1.slot, h1.token, 10), "rb: mark h1 fence 10");
        TopoGpuEntry e;
        e.pendingRb = h1;
        uint32_t counts[4] = {77u, 0, 0, 0};
        Check(!TryPromotePendingRb(e, tbl, counts, 9), "rb: completed < F no promociona");
        Check(!e.resolvedIndexCount.has_value() && e.pendingRb.has_value(),
              "rb: completed < F no consume");
        Check(tbl.Owns(h1.slot, h1.token) && tbl.IsSubmitted(h1.slot, h1.token) &&
                  tbl.FenceValue(h1.slot, h1.token) == 10,
              "rb: completed < F conserva token/estado");
        // Varios frames en vuelo: reservar otro slot con completed < F.
        TopoRbHandle h2{};
        Check(tbl.Reserve(9, &h2) && !(h2.slot == h1.slot && h2.token == h1.token),
              "rb: reserva otro slot con completed < F");
        Check(tbl.MarkSubmitted(h2.slot, h2.token, 12), "rb: mark h2 fence 12");
        Check(tbl.Owns(h1.slot, h1.token) && tbl.FenceValue(h1.slot, h1.token) == 10,
              "rb: h1 conserva token/estado con otro slot en vuelo");
        Check(!TryPromotePendingRb(e, tbl, counts, 9), "rb: h1 sigue sin promocionar");
        // Todos los slots ocupados con fences incompletas no se roban.
        TopoRbHandle h3{}, h4{}, h5{};
        Check(tbl.Reserve(9, &h3) && tbl.MarkSubmitted(h3.slot, h3.token, 15), "rb: reserva h3");
        Check(tbl.Reserve(9, &h4) && tbl.MarkSubmitted(h4.slot, h4.token, 20), "rb: reserva h4");
        Check(!tbl.Reserve(9, &h5), "rb: sin libres ni fences completas no recicla");
        Check(tbl.Owns(h1.slot, h1.token) && tbl.Owns(h2.slot, h2.token) &&
                  tbl.Owns(h3.slot, h3.token) && tbl.Owns(h4.slot, h4.token),
              "rb: todos los tokens intactos");
    }
    // 3) completed >= fenceValue: aplica conteo, libera slot y limpia pendingRb.
    {
        TopoRbSlotTable tbl(2);
        TopoRbHandle h{};
        Check(tbl.Reserve(0, &h) && tbl.MarkSubmitted(h.slot, h.token, 10), "rb: reserva+submit h");
        TopoGpuEntry e;
        e.pendingRb = h;
        uint32_t counts[2] = {0, 0};
        counts[h.slot] = 33u;
        Check(TryPromotePendingRb(e, tbl, counts, 10), "rb: completed == F promociona");
        Check(e.resolvedIndexCount.has_value() && *e.resolvedIndexCount == 33u,
              "rb: aplica countRbPtr[slot]");
        Check(!e.pendingRb.has_value(), "rb: limpia pendingRb tras promover");
        Check(!tbl.Owns(h.slot, h.token) && !tbl.IsSubmitted(h.slot, h.token), "rb: libera slot");
        TopoRbHandle h2{};
        Check(tbl.Reserve(10, &h2) && tbl.Owns(h2.slot, h2.token), "rb: slot liberado se puede reservar");
        Check(h2.token != h.token, "rb: nueva reserva cambia token");
    }
    // 4) CL reset sin enviar: DiscardUnsubmitted libera; promocion posterior stale.
    {
        TopoRbSlotTable tbl(2);
        TopoRbHandle h{};
        Check(tbl.Reserve(0, &h), "rb: reserva para discard");
        TopoGpuEntry e;
        e.pendingRb = h;
        uint32_t counts[2] = {99u, 0};
        Check(tbl.DiscardUnsubmitted(h.slot, h.token), "rb: DiscardUnsubmitted libera slot");
        Check(!tbl.Owns(h.slot, h.token), "rb: slot libre tras discard");
        bool stale = false;
        Check(!TryPromotePendingRb(e, tbl, counts, 1000, &stale), "rb: stale no promociona");
        Check(stale, "rb: stale marca outStale");
        Check(!e.pendingRb.has_value(), "rb: stale limpia pendingRb");
        Check(!e.resolvedIndexCount.has_value(), "rb: stale no consume conteo");
        // Con resolvedIndexCount previo no se rompe.
        TopoGpuEntry e2;
        e2.resolvedIndexCount = 5u;
        TopoRbHandle h2{};
        Check(tbl.Reserve(0, &h2), "rb: reserva h2");
        e2.pendingRb = h2;
        Check(tbl.DiscardUnsubmitted(h2.slot, h2.token), "rb: discard h2");
        stale = false;
        Check(!TryPromotePendingRb(e2, tbl, counts, 1000, &stale) && stale, "rb: stale e2");
        Check(e2.resolvedIndexCount.has_value() && *e2.resolvedIndexCount == 5u,
              "rb: stale conserva resolvedIndexCount");
        Check(!e2.pendingRb.has_value(), "rb: stale e2 limpia pendingRb");
    }
    // MarkSubmitted con token incorrecto rechazado.
    {
        TopoRbSlotTable tbl(1);
        TopoRbHandle h{};
        Check(tbl.Reserve(0, &h), "rb: reserva token test");
        Check(!tbl.MarkSubmitted(h.slot, h.token + 77u, 10),
              "rb: MarkSubmitted token incorrecto rechazado");
        Check(!tbl.IsSubmitted(h.slot, h.token), "rb: sigue no submitted");
        Check(tbl.MarkSubmitted(h.slot, h.token, 10), "rb: MarkSubmitted token correcto acepta");
        Check(!tbl.MarkSubmitted(h.slot, h.token, 11), "rb: MarkSubmitted duplicado rechazado");
        Check(tbl.FenceValue(h.slot, h.token) == 10, "rb: fenceValue no se sobreescribe");
        Check(!tbl.DiscardUnsubmitted(h.slot, h.token), "rb: DiscardUnsubmitted rechaza submitted");
        Check(tbl.Owns(h.slot, h.token), "rb: slot submitted intacto");
    }
}

void TestPlanTopoMiss() {
    // Caso forense v0.10.5: x=130, max_prims=128, R16, compact => bytes=100608.
    const std::optional<TopoMissPlan> p = PlanTopoMiss(130, 1, 1, 128, 64, 1024, true, true);
    Check(p.has_value(), "plan: 130 chunk valido");
    if (p.has_value()) {
        Check(p->groups == 130, "plan: groups=130");
        Check(p->maxPrimsTotal == 130ull * 128ull, "plan: max_prims_total=130*128");
        Check(p->maxIndices == 130ull * 128ull * 3ull, "plan: max_indices=130*128*3");
        Check(p->numBlocks == 65, "plan: num_blocks=65");
        Check(p->idxBytesAligned == ((130ull * 128ull * 3ull * 2ull + 255ull) & ~255ull),
              "plan: idx_bytes_aligned");
        Check(p->argsOff == p->idxBytesAligned, "plan: args_off=idx_bytes_aligned");
        Check(p->blocksOff == p->idxBytesAligned + 256ull, "plan: blocks_off=args_off+256");
        Check(p->allocBytes == 100608ull, "plan: alloc_bytes=100608 (caso forense)");
    }
    const std::optional<TopoMissPlan> p52 = PlanTopoMiss(52, 1, 1, 128, 64, 1024, true, true);
    Check(p52.has_value(), "plan: 52 chunk valido");
    if (p52.has_value()) Check(p52->allocBytes == 40448ull, "plan: 52 chunk alloc_bytes=40448");

    Check(!PlanTopoMiss(0, 1, 1, 128, 64, 1024, true, true).has_value(), "plan: nx=0 rechazado");
    Check(!PlanTopoMiss(65536, 1, 1, 128, 64, 1024, true, true).has_value(), "plan: nx=65536 rechazado");
    Check(!PlanTopoMiss(1, 70000, 1, 128, 64, 1024, true, true).has_value(), "plan: ny=70000 rechazado");
    Check(!PlanTopoMiss(130, 1, 1, 128, 64, 129, true, true).has_value(),
          "plan: groups > max_groups rechazado");
    Check(!PlanTopoMiss(130, 1, 1, 128, 505, 1024, true, true).has_value(),
          "plan: R16 verts > 65536 rechazado");
    Check(PlanTopoMiss(130, 1, 1, 128, 504, 1024, true, true).has_value(),
          "plan: R16 verts == 65536 permitido");
    Check(!PlanTopoMiss(130, 1, 1, 128, 0, 1024, true, true).has_value(),
          "plan: R16 max_verts=0 rechazado");
    Check(PlanTopoMiss(130, 1, 1, 128, 0, 1024, false, true).has_value(),
          "plan: non-R16 no aplica limite de vertices");
    const uint32_t maxPrimsHuge = 20000000u;
    Check(((static_cast<uint64_t>(maxPrimsHuge) + 255ull) / 256ull) > 65535ull,
          "plan: fixture max_prims_huge excede dispatch");
    Check(!PlanTopoMiss(1, 1, 1, maxPrimsHuge, 64, 1024, false, true).has_value(),
          "plan: num_blocks > 65535 rechazado");
    const uint32_t maxPrimsEdge = 65535u * 256u;
    const std::optional<TopoMissPlan> pe = PlanTopoMiss(1, 1, 1, maxPrimsEdge, 64, 1024, false, true);
    Check(pe.has_value(), "plan: 65535 bloques permitido");
    if (pe.has_value()) Check(pe->numBlocks == 65535, "plan: num_blocks borde=65535");
    Check(!PlanTopoMiss(1290, 1, 1, 1000000, 64, 65535, false, true).has_value(),
          "plan: overflow max_indices/scratch rechazado");
    Check(!PlanTopoMiss(1, 1, 1, 1500000000u, 64, 1, false, true).has_value(),
          "plan: max_indices > u32 rechazado");
    const std::optional<TopoMissPlan> pn = PlanTopoMiss(130, 1, 1, 128, 64, 1024, true, false);
    Check(pn.has_value(), "plan: non-compact valido");
    if (pn.has_value()) {
        Check(pn->allocBytes == (pn->idxBytesAligned > 256ull ? pn->idxBytesAligned : 256ull),
              "plan: non-compact alloc_bytes sin region de bloques");
    }
}

void TestSanitizeResolvedIndexCount() {
    Check(SanitizeResolvedIndexCount(std::optional<uint32_t>{120u}, 200u) == std::make_pair(120u, false),
          "sanitize: 120/200 sin clamp");
    Check(SanitizeResolvedIndexCount(std::optional<uint32_t>{200u}, 200u) == std::make_pair(200u, false),
          "sanitize: 200/200 sin clamp");
    Check(SanitizeResolvedIndexCount(std::optional<uint32_t>{201u}, 200u) == std::make_pair(200u, true),
          "sanitize: 201/200 clamp");
    Check(SanitizeResolvedIndexCount(std::optional<uint32_t>{0xFFFFFFFFu}, 200u) == std::make_pair(200u, true),
          "sanitize: u32::MAX/200 clamp");
    Check(SanitizeResolvedIndexCount(std::optional<uint32_t>{0u}, 200u) == std::make_pair(200u, true),
          "sanitize: 0/200 clamp");
    Check(SanitizeResolvedIndexCount(std::nullopt, 200u) == std::make_pair(200u, false),
          "sanitize: None => max sin clamp");
}

void TestDeferredPendingRelease() {
    const InvSnapshot inv = CurrentInvSnapshot();
    TopoCacheStore<uint32_t> store(2048);
    store.SetRetireFence(11);
    const TopologyCacheKey k1 = MkKey(301, 1, 1, 1);
    const TopologyCacheKey k2 = MkKey(301, 2, 1, 1);
    const TopologyCacheKey k3 = MkKey(301, 3, 1, 1);
    const TopologyCacheKey k4 = MkKey(301, 4, 1, 1);
    store.Insert(k1, 1u, {0x1000}, false, 1024, inv);
    store.Insert(k2, 2u, {0x2000}, false, 1024, inv);
    Check(store.PendingReleaseLen() == 0 && store.len() == 2, "deferred: estado inicial");

    // Insertar k3 evicta k1 -> moving a pending (no se destruye aun).
    store.Insert(k3, 3u, {}, false, 1024, inv);
    Check(store.evictions == 1 && store.len() == 2 && store.totalBytes() == 2048,
          "deferred: eviction conserva contadores");
    Check(store.PendingReleaseLen() == 1, "deferred: eviction a pending");
    Check(store.PendingReleaseMinFence() == std::optional<uint64_t>{11u}, "deferred: min fence=11");

    // Fence incompleto no libera.
    Check(store.DrainReleased(10) == 0 && store.PendingReleaseLen() == 1,
          "deferred: fence incompleto no libera");

    // Invalidaciones tambien retiran en lugar de destruir.
    store.InvalidateVaRange(0x2000, 0x100);
    Check(store.PendingReleaseLen() == 2, "deferred: invalidate_va_range retira");
    store.InvalidatePso(301);
    Check(store.PendingReleaseLen() == 3, "deferred: invalidate_pso retira (k2+k3)");
    Check(store.len() == 0, "deferred: sin entradas activas");

    // Fence completado libera todo lo estampado <= 11.
    Check(store.DrainReleased(11) == 3 && store.PendingReleaseLen() == 0,
          "deferred: fence completo libera");

    // Default retire_fence=UINT64_MAX retiene hasta ClearPendingRelease.
    TopoCacheStore<uint32_t> hold(1024);
    hold.Insert(k4, 4u, {}, false, 512, inv);
    hold.InvalidateAll();
    Check(hold.PendingReleaseLen() == 1, "deferred: invalidate_all retira");
    Check(hold.DrainReleased(~0ull - 1ull) == 0, "deferred: UINT64_MAX retiene");
    hold.ClearPendingRelease();
    Check(hold.PendingReleaseLen() == 0, "deferred: ClearPendingRelease libera");
}

void TestTrackClStateCloseAndEnhancedBarriers() {
    using track::ClState;
    // OnCmdClose conserva slots de upload y resetea estado/dirty-tracking.
    {
        void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xC105E001ull));
        track::OnCmdReset(cl, nullptr);
        auto s = track::GetClState(cl);
        Check(s != nullptr, "track: ClState creado");
        if (s) {
            s->emuUploadSlots.push_back(mh::emu::UploadSlotRef{7u, 99ull});
            s->pso = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1111ull));
            s->topo = 5u;
            track::SetEmuActive(*s, true);
            s->emuBoundGfxRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x3333ull));
            s->enhancedBarriersSeen = true;
            track::OnCmdClose(cl);
            Check(s->pso == nullptr && s->topo == 0u, "track close: pso/topo reset");
            Check(!s->emuActive && !s->emuBoundOffValid, "track close: emu state reset");
            Check(s->emuBoundGfxRs == nullptr, "track close: bound rs reset");
            Check(!s->enhancedBarriersSeen, "track close: enhanced flag reset");
            Check(s->emuUploadSlots.size() == 1u, "track close: conserva upload slots");
        }
        track::OnCmdDestroyed(cl);
    }
    // OnCmdSetRootSignature limpia bindings cacheados (graphics/compute).
    {
        void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xC105E002ull));
        track::OnCmdReset(cl, nullptr);
        auto s = track::GetClState(cl);
        if (s) {
            s->emuBoundGfxRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x10ull));
            s->emuBoundComputeRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x20ull));
            s->emuBoundArgsVer = 7u;
            s->emuBoundOffValid = true;
            void* rsA = reinterpret_cast<void*>(static_cast<uintptr_t>(0xAAull));
            track::OnCmdSetRootSignature(cl, true, rsA);
            Check(s->gfx.rs == rsA, "track rs: gfx rs actualizado");
            Check(s->emuBoundGfxRs == nullptr && s->emuBoundArgsVer == 0u && !s->emuBoundOffValid,
                  "track rs: graphics limpia bindings gfx/args/off");
            Check(s->emuBoundComputeRs == reinterpret_cast<void*>(static_cast<uintptr_t>(0x20ull)),
                  "track rs: graphics conserva cache compute");
            s->emuBoundComputeRs = reinterpret_cast<void*>(static_cast<uintptr_t>(0x30ull));
            s->emuBoundArgsVer = 9u;
            s->emuBoundOffValid = true;
            void* rsB = reinterpret_cast<void*>(static_cast<uintptr_t>(0xBBull));
            track::OnCmdSetRootSignature(cl, false, rsB);
            Check(s->cmp.rs == rsB, "track rs: compute rs actualizado");
            Check(s->emuBoundComputeRs == nullptr && !s->emuBoundOffValid,
                  "track rs: compute limpia bindings compute/off");
            Check(s->emuBoundGfxRs == nullptr, "track rs: compute conserva gfx (ya limpio)");
        }
        track::OnCmdDestroyed(cl);
    }
    // OnClEnhancedBarrier marca y reset/emuUploadReset limpian.
    {
        void* cl = reinterpret_cast<void*>(static_cast<uintptr_t>(0xC105E003ull));
        track::OnCmdReset(cl, nullptr);
        auto s = track::GetClState(cl);
        Check(s && !s->enhancedBarriersSeen, "track eb: flag inicial false");
        track::OnClEnhancedBarrier(cl);
        Check(s && s->enhancedBarriersSeen, "track eb: flag true tras barrier");
        track::OnCmdReset(cl, nullptr);
        Check(s && !s->enhancedBarriersSeen, "track eb: reset limpia flag");
        track::OnClEnhancedBarrier(cl);
        if (s) s->emuUploadReset();
        Check(s && !s->enhancedBarriersSeen, "track eb: emuUploadReset limpia flag");
        track::OnCmdDestroyed(cl);
    }
}

void TestCompactHlslString() {
    const std::string src = COMPACT_IB_HLSL ? COMPACT_IB_HLSL : "";
    Check(src.find("void cs_count(") != std::string::npos, "COMPACT_IB_HLSL contiene cs_count");
    Check(src.find("void cs_scan(") != std::string::npos, "COMPACT_IB_HLSL contiene cs_scan");
    Check(src.find("void cs_scatter(") != std::string::npos, "COMPACT_IB_HLSL contiene cs_scatter");
    Check(src.find("register(b0)") != std::string::npos && src.find("register(t0)") != std::string::npos &&
              src.find("register(u0)") != std::string::npos,
          "COMPACT_IB_HLSL usa b0/t0/u0");
    Check(COMPACT_MAX_COUNT_SLOTS == 4096u, "COMPACT_MAX_COUNT_SLOTS == 4096");
}

}  // namespace

int test_hito9_topo_cache_main() {
    g_failures = 0;
    // Asegura que el bus global de invalidacion este activo (default auto),
    // independientemente del entorno del runner.
    SetEnvironmentVariableA("MESH_HYBRID_TOPO_CACHE", "auto");
    TestEnv();
    TestHitMiss();
    TestInvalidations();
    TestLru();
    TestInsertOversizePreserves();
    TestTrackedBufferUnregister();
    TestPendingRbSlots();
    TestBuildTopoDepsKey();
    TestResolveTopoDeps();
    TestPlanTopoMiss();
    TestSanitizeResolvedIndexCount();
    TestDeferredPendingRelease();
    TestTrackClStateCloseAndEnhancedBarriers();
    TestCompactHlslString();
    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s) en test_hito9_topo_cache\n", g_failures);
        return 1;
    }
    std::printf("test_hito9_topo_cache: OK\n");
    return 0;
}
