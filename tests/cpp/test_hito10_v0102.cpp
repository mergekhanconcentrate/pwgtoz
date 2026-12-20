// Pruebas unitarias Hito 10 (parche v0.10.2, paridad Rust v0.10.2):
//  - Slot 51 de ID3D12Device4::CreateCommandList1 contra el SDK (offsetof).
//  - Politica de tipos de command list: todos se ofrecen a HookCommandList.
//  - Parser estricto de MESH_HYBRID_SYNTHETIC_STANDIN (opt-in).
//  - Seleccion de PSO visible del juego (orden de preferencia, colision,
//    fallback dummy/stream, RIID no soportado).
//  - Guardas de hooks ExecuteBundle/Reset/ClearState/SetPipelineState.
#include <windows.h>
#define CINTERFACE
#include <d3d12.h>
#undef CINTERFACE

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../src/proxy/emu.h"
#include "../../src/proxy/emu_logic.h"
#include "../../src/proxy/ms_meta.h"
#include "../../shared/mesh_registry.h"

// Verificacion estatica del layout de la vtable C del SDK (d3d12.h 10.0.26100).
static_assert(offsetof(ID3D12Device4Vtbl, CreateCommandList1) / sizeof(void*) == 51,
              "ID3D12Device4Vtbl::CreateCommandList1 debe ser el slot 51");
static_assert(sizeof(ID3D12Device3Vtbl) == 51 * sizeof(void*),
              "ID3D12Device3Vtbl debe heredar 51 slots (0..50)");

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL hito10_v0102: %s\n", what);
        ++g_failures;
    }
}

struct CollisionSet {
    std::vector<uintptr_t> addrs;
    bool contains(uintptr_t a) const {
        for (uintptr_t x : addrs) {
            if (x == a) return true;
        }
        return false;
    }
};

bool CollideFn(uintptr_t addr, void* ctx) {
    const auto* set = static_cast<const CollisionSet*>(ctx);
    return set && set->contains(addr);
}

using namespace mh::emu;

StandinCandidateEntry Cand(StandInCandidate k, uintptr_t addr) {
    StandinCandidateEntry e;
    e.kind = k;
    e.addr = addr;
    return e;
}

void TestSlotAndTypePolicy() {
    // Static asserts ya comprobados en compilacion; verificacion en runtime
    // con una constante de slot local equivalente a proxy.cpp.
    constexpr uintptr_t kDevCreateCommandList1 = 51;
    Check(offsetof(ID3D12Device4Vtbl, CreateCommandList1) / sizeof(void*) == kDevCreateCommandList1,
          "CreateCommandList1 offset == 51");
    Check(sizeof(ID3D12Device3Vtbl) / sizeof(void*) == 51, "ID3D12Device3Vtbl == 51 slots");

    // Todos los D3D12_COMMAND_LIST_TYPE (DIRECT/BUNDLE/COMPUTE/COPY/VIDEO_*/
    // futuros) se ofrecen a HookCommandList.
    const uint32_t types[] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 0x7FFFFFFFu, 0xFFFFFFFFu};
    for (uint32_t t : types) {
        Check(ShouldHookCommandListType(t), "todos los tipos de command list se ofrecen al hook");
    }
}

void TestSyntheticStandinParser() {
    Check(!ParseSyntheticStandin(nullptr), "parser: null -> false");
    Check(!ParseSyntheticStandin(""), "parser: vacio -> false");
    Check(!ParseSyntheticStandin("   "), "parser: solo espacios -> false");
    Check(!ParseSyntheticStandin("0"), "parser: 0 -> false");
    Check(!ParseSyntheticStandin("false"), "parser: false -> false");
    Check(!ParseSyntheticStandin("off"), "parser: off -> false");
    Check(!ParseSyntheticStandin("no"), "parser: no -> false");
    Check(!ParseSyntheticStandin("truth"), "parser: truth -> false");
    Check(!ParseSyntheticStandin("enable"), "parser: enable -> false");
    Check(ParseSyntheticStandin("1"), "parser: 1 -> true");
    Check(ParseSyntheticStandin(" true "), "parser: ' true ' -> true");
    Check(ParseSyntheticStandin("YES"), "parser: YES -> true");
    Check(ParseSyntheticStandin("On"), "parser: On -> true");
    Check(ParseSyntheticStandin("\tTRUE\n"), "parser: TRIM+TRUE -> true");
}

void TestStandinPolicyPreference() {
    const StandinCandidateEntry cands[] = {
        Cand(StandInCandidate::kFallbackGfx, 0x500),
        Cand(StandInCandidate::kFastGfx, 0x100),
        Cand(StandInCandidate::kFastCs, 0x200),
    };
    CollisionSet empty;
    StandinPolicyResult r = ChooseStandinPolicy(cands, 3, &CollideFn, &empty);
    Check(r.choice == StandinPolicyChoice::kReal && r.kind == StandInCandidate::kFastGfx && r.addr == 0x100,
          "preferencia: fast.gfx antes que fast.cs/fallback.gfx");

    CollisionSet collideFastGfx;
    collideFastGfx.addrs.push_back(0x100);
    r = ChooseStandinPolicy(cands, 3, &CollideFn, &collideFastGfx);
    Check(r.choice == StandinPolicyChoice::kReal && r.kind == StandInCandidate::kFastCs && r.addr == 0x200,
          "preferencia: colision en fast.gfx salta a fast.cs");

    // Orden completo fast.gfx -> fast.cs -> fallback.gfx -> fallback.cs -> as_cs -> tier0.gfx.
    const StandinCandidateEntry all[] = {
        Cand(StandInCandidate::kTier0Gfx, 0x600),    Cand(StandInCandidate::kAsCs, 0x550),
        Cand(StandInCandidate::kFallbackCs, 0x450),   Cand(StandInCandidate::kFallbackGfx, 0x400),
        Cand(StandInCandidate::kFastCs, 0x200),       Cand(StandInCandidate::kFastGfx, 0x100),
    };
    CollisionSet c;
    const uintptr_t expectedAddrs[] = {0x100, 0x200, 0x400, 0x450, 0x550, 0x600};
    const StandInCandidate expectedKinds[] = {
        StandInCandidate::kFastGfx,     StandInCandidate::kFastCs, StandInCandidate::kFallbackGfx,
        StandInCandidate::kFallbackCs,  StandInCandidate::kAsCs,   StandInCandidate::kTier0Gfx,
    };
    for (size_t i = 0; i < 6; ++i) {
        r = ChooseStandinPolicy(all, 6, &CollideFn, &c);
        bool ok = (r.choice == StandinPolicyChoice::kReal && r.kind == expectedKinds[i] && r.addr == expectedAddrs[i]);
        Check(ok, "preferencia: orden completo de candidatos");
        c.addrs.push_back(expectedAddrs[i]);
    }
    r = ChooseStandinPolicy(all, 6, &CollideFn, &c);
    Check(r.choice == StandinPolicyChoice::kDummy, "preferencia: todos colisionan -> dummy");

    // Candidato con direccion nula se ignora y candidato vacio -> dummy.
    const StandinCandidateEntry withNull[] = {Cand(StandInCandidate::kFastGfx, 0),
                                              Cand(StandInCandidate::kFastCs, 0x200)};
    CollisionSet none;
    r = ChooseStandinPolicy(withNull, 2, &CollideFn, &none);
    Check(r.choice == StandinPolicyChoice::kReal && r.kind == StandInCandidate::kFastCs && r.addr == 0x200,
          "preferencia: candidato nulo se salta");
    r = ChooseStandinPolicy(nullptr, 0, &CollideFn, &none);
    Check(r.choice == StandinPolicyChoice::kDummy, "preferencia: lista vacia -> dummy");
}

void TestStandinPolicyExt() {
    const StandinCandidateEntry cands[] = {Cand(StandInCandidate::kFastGfx, 0x100)};
    CollisionSet allCollide;
    allCollide.addrs.push_back(0x100);
    CollisionSet none;

    Check(ChooseStandinPolicyExt(cands, 1, &CollideFn, &allCollide, true, false).choice ==
              StandinPolicyChoice::kFallbackStream,
          "ext: colision sin dummy -> fallback stream");
    Check(ChooseStandinPolicyExt(nullptr, 0, &CollideFn, &none, true, false).choice ==
              StandinPolicyChoice::kFallbackStream,
          "ext: sin candidatos ni dummy -> fallback stream");
    Check(ChooseStandinPolicyExt(nullptr, 0, &CollideFn, &none, true, true).choice == StandinPolicyChoice::kDummy,
          "ext: dummy disponible -> dummy");
    Check(ChooseStandinPolicyExt(cands, 1, &CollideFn, &allCollide, true, true).choice == StandinPolicyChoice::kDummy,
          "ext: colision con dummy -> dummy");
    Check(ChooseStandinPolicyExt(cands, 1, &CollideFn, &none, false, true).choice ==
              StandinPolicyChoice::kFallbackStream,
          "ext: RIID no soportado -> fallback stream aunque haya candidato/dummy");
    StandinPolicyResult r = ChooseStandinPolicyExt(cands, 1, &CollideFn, &none, true, true);
    Check(r.choice == StandinPolicyChoice::kReal && r.kind == StandInCandidate::kFastGfx && r.addr == 0x100,
          "ext: candidato real gana con RIID soportado y sin colision");
}

void TestHookGuards() {
    auto* realPso = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));

    // Reset / ClearState / CreateCommandList(initial state).
    Check(SanitizeInitialPsoForDriver(nullptr, false) == nullptr, "guard: inicial null -> null");
    Check(SanitizeInitialPsoForDriver(realPso, false) == realPso, "guard: inicial real se conserva");
    Check(SanitizeInitialPsoForDriver(realPso, true) == nullptr, "guard: inicial emulado se convierte a null");

    // SetPipelineState.
    Check(ShouldForwardSetPipelineState(false), "guard: SetPipelineState real se reenvia");
    Check(!ShouldForwardSetPipelineState(true), "guard: SetPipelineState emulado se descarta");

    // ExecuteBundle.
    Check(!ShouldForwardExecuteBundle(nullptr, false), "guard: ExecuteBundle null no se reenvia");
    Check(!ShouldForwardExecuteBundle(realPso, true), "guard: ExecuteBundle emulado no se reenvia");
    Check(ShouldForwardExecuteBundle(realPso, false), "guard: ExecuteBundle real se reenvia");
}

// ---------------------------------------------------------------------------
// Bloque 3 (v0.10.2): root signatures 53-64 DWORDs, variantes compact/full,
// mapas old->new, indices exactos, host blob saneado y fallo limpio.
// ---------------------------------------------------------------------------
const GUID kIIDVersionedRsDeserializer = {
    0x7F91CE67u, 0x090Cu, 0x4BB7u, {0xB7u, 0x8Eu, 0xEDu, 0x8Fu, 0xF2u, 0xE3u, 0x1Du, 0xA0u}};

struct RsTestApi {
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE ser = nullptr;
    PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER deser = nullptr;
    bool ok = false;
};

RsTestApi& GetRsTestApi() {
    static RsTestApi api;
    static bool tried = false;
    if (tried) return api;
    tried = true;
    wchar_t sys[MAX_PATH] = {};
    const DWORD n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0 || static_cast<size_t>(n) + 12u >= MAX_PATH) return api;
    std::wstring path(sys);
    path += L"\\d3d12.dll";
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryW(path.c_str());
    if (!mod) return api;
    api.ser = reinterpret_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12SerializeVersionedRootSignature")));
    api.deser = reinterpret_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
        reinterpret_cast<void*>(GetProcAddress(mod, "D3D12CreateVersionedRootSignatureDeserializer")));
    api.ok = api.ser != nullptr && api.deser != nullptr;
    if (api.ok) mh::emu::SetRootSigApi(api.ser, api.deser);
    return api;
}

D3D12_ROOT_PARAMETER1 RsConstParam(UINT reg, UINT numDwords, D3D12_SHADER_VISIBILITY vis) {
    D3D12_ROOT_PARAMETER1 p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.ShaderRegister = reg;
    p.Constants.RegisterSpace = 0;
    p.Constants.Num32BitValues = numDwords;
    p.ShaderVisibility = vis;
    return p;
}

D3D12_STATIC_SAMPLER_DESC RsSampler(UINT reg, D3D12_SHADER_VISIBILITY vis) {
    D3D12_STATIC_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MipLODBias = 0.0f;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    s.MinLOD = 0.0f;
    s.MaxLOD = 3.4f;
    s.ShaderRegister = reg;
    s.RegisterSpace = 0;
    s.ShaderVisibility = vis;
    return s;
}

bool RsBlobToVec(ID3DBlob* blob, std::vector<uint8_t>& out) {
    if (!blob || !blob->lpVtbl) return false;
    const void* p = blob->lpVtbl->GetBufferPointer(blob);
    const SIZE_T n = blob->lpVtbl->GetBufferSize(blob);
    if (!p || n == 0) return false;
    const uint8_t* b = static_cast<const uint8_t*>(p);
    out.assign(b, b + n);
    return true;
}

bool SerializeRsBlob(const RsTestApi& api, const D3D12_ROOT_PARAMETER1* params, UINT numParams,
                     const D3D12_STATIC_SAMPLER_DESC* samplers, UINT numSamplers,
                     D3D12_ROOT_SIGNATURE_FLAGS flags, std::vector<uint8_t>& out) {
    out.clear();
    if (!api.ser) return false;
    D3D12_ROOT_SIGNATURE_DESC1 d1{};
    d1.NumParameters = numParams;
    d1.pParameters = numParams ? params : nullptr;
    d1.NumStaticSamplers = numSamplers;
    d1.pStaticSamplers = numSamplers ? samplers : nullptr;
    d1.Flags = flags;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vd{};
    vd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vd.Desc_1_1 = d1;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = api.ser(&vd, &blob, &err);
    if (err) err->lpVtbl->Release(err);
    if (FAILED(hr) || !blob) {
        if (blob) blob->lpVtbl->Release(blob);
        return false;
    }
    const bool ok = RsBlobToVec(blob, out);
    blob->lpVtbl->Release(blob);
    return ok;
}

uint32_t TestRootCost(const D3D12_ROOT_PARAMETER1& p) {
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1u;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
    default: return 2u;
    }
}

struct InspectedRs {
    bool ok = false;
    UINT flags = 0;
    uint32_t cost = 0;
    std::vector<UINT> paramTypes;
    std::vector<UINT> paramVis;
    std::vector<UINT> paramRegs;
    std::vector<UINT> paramSpaces;
    std::vector<UINT> samplerRegs;
    std::vector<UINT> samplerVis;
};

bool InspectRsBlob(const RsTestApi& api, const std::vector<uint8_t>& blob, InspectedRs& out) {
    out = InspectedRs{};
    if (!api.deser || blob.empty()) return false;
    ID3D12VersionedRootSignatureDeserializer* des = nullptr;
    const HRESULT hr =
        api.deser(blob.data(), blob.size(), kIIDVersionedRsDeserializer, reinterpret_cast<void**>(&des));
    if (FAILED(hr) || !des || !des->lpVtbl) return false;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
    const HRESULT hr2 = des->lpVtbl->GetRootSignatureDescAtVersion(des, D3D_ROOT_SIGNATURE_VERSION_1_1, &vd);
    if (FAILED(hr2) || !vd) {
        des->lpVtbl->Release(des);
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
    out.ok = true;
    out.flags = d.Flags;
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        out.paramTypes.push_back(static_cast<UINT>(p.ParameterType));
        out.paramVis.push_back(static_cast<UINT>(p.ShaderVisibility));
        out.cost += TestRootCost(p);
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            out.paramRegs.push_back(p.Constants.ShaderRegister);
            out.paramSpaces.push_back(p.Constants.RegisterSpace);
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            out.paramRegs.push_back(0u);
            out.paramSpaces.push_back(0u);
        } else {
            out.paramRegs.push_back(p.Descriptor.ShaderRegister);
            out.paramSpaces.push_back(p.Descriptor.RegisterSpace);
        }
    }
    for (UINT i = 0; i < d.NumStaticSamplers; ++i) {
        const D3D12_STATIC_SAMPLER_DESC& s = d.pStaticSamplers[i];
        out.samplerRegs.push_back(s.ShaderRegister);
        out.samplerVis.push_back(static_cast<UINT>(s.ShaderVisibility));
    }
    des->lpVtbl->Release(des);
    return true;
}

bool AllParamsVisible(const InspectedRs& ins, D3D12_SHADER_VISIBILITY vis) {
    for (UINT v : ins.paramVis) {
        if (v != static_cast<UINT>(vis)) return false;
    }
    return true;
}

void TestRootSignatureVariants() {
    RsTestApi& api = GetRsTestApi();
    Check(api.ok, "root_sig: System32 d3d12.dll con serialize/deserializer");
    if (!api.ok) return;

    // 1) 53 DWORDs todo ALL: compact (8 overhead), maps [0,1], indices exactos.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 32, D3D12_SHADER_VISIBILITY_ALL),
            RsConstParam(1, 21, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 2, samplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "53dw: serializa RS sintetica");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "53dw: variantes construidas");
        Check(mh::emu::RootSigRewrite{}.gfxParamMap.empty() && rw.rewriteGfx, "53dw: rewriteGfx");
        Check(rw.offIsCbv, "53dw: 53+12>64 selecciona compact (off_is_cbv)");
        Check((rw.gfxParamMap == std::vector<int32_t>{0, 1}), "53dw: gfxParamMap [0,1]");
        Check((rw.computeParamMap == std::vector<int32_t>{0, 1}), "53dw: computeParamMap [0,1]");
        Check(rw.emuUav == 2 && rw.emuSrv == 3 && rw.emuArgsCompute == 4 && rw.emuOffCompute == 5 &&
                  rw.emuArgsGfx == 4 && rw.emuOffGfx == 5,
              "53dw: indices exactos compact (uav=2 srv=3 args=4 off=5)");
        for (const std::vector<uint8_t>* b : {&rw.gfxBlob, &rw.computeBlob}) {
            InspectedRs ins;
            Check(InspectRsBlob(api, *b, ins), "53dw: variante deserializable");
            Check(ins.cost == 53u + 8u, "53dw: coste 53+8=61");
            Check(!ins.paramTypes.empty() && ins.paramTypes.back() == D3D12_ROOT_PARAMETER_TYPE_CBV,
                  "53dw: b0 compact es root CBV");
            Check(!ins.paramSpaces.empty() && ins.paramSpaces.back() == 999u, "53dw: b0 en space999");
            Check(AllParamsVisible(ins, D3D12_SHADER_VISIBILITY_ALL), "53dw: visibilidad ALL en params");
        }
        InspectedRs c;
        Check(InspectRsBlob(api, rw.computeBlob, c) && (c.samplerRegs == std::vector<UINT>{0, 2}),
              "53dw: compute conserva samplers MESH+ALL");
        Check(AllParamsVisible(c, D3D12_SHADER_VISIBILITY_ALL), "53dw: compute samplers vis ALL");
        InspectedRs g;
        Check(InspectRsBlob(api, rw.gfxBlob, g) && (g.samplerRegs == std::vector<UINT>{0, 1, 2}),
              "53dw: gfx conserva samplers MESH+PIXEL+ALL");
        Check((g.samplerVis == std::vector<UINT>{static_cast<UINT>(D3D12_SHADER_VISIBILITY_VERTEX),
                                                 static_cast<UINT>(D3D12_SHADER_VISIBILITY_PIXEL),
                                                 static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)}),
              "53dw: gfx remapea sampler MESH->VERTEX");
        // La API publica con requireMeshVisibility=true no reescribe una RS sin
        // visibilidad MESH/AMP (aqui params y samplers todo ALL).
        const D3D12_STATIC_SAMPLER_DESC allOnlySamplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_ALL),
            RsSampler(1, D3D12_SHADER_VISIBILITY_ALL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blobStrict;
        Check(SerializeRsBlob(api, params, 2, allOnlySamplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blobStrict),
              "53dw: serializa RS todo-ALL (sin MESH/AMP)");
        mh::emu::RootSigRewrite strict;
        Check(!mh::emu::BuildRootSignatureVariants(blobStrict.data(), blobStrict.size(), strict),
              "53dw: requireMeshVisibility=true rechaza RS todo-ALL");
        Check(mh::emu::BuildRootSignatureVariants(blobStrict.data(), blobStrict.size(), strict, false),
              "53dw: requireMeshVisibility=false acepta RS todo-ALL que cabe");
    }

    // 2) 56 DWORDs all ALL: compact exacto (coste 64).
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 32, D3D12_SHADER_VISIBILITY_ALL),
            RsConstParam(1, 24, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 2, samplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "56dw: serializa");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "56dw: variantes construidas");
        Check(rw.offIsCbv, "56dw: compact");
        InspectedRs g, c;
        Check(InspectRsBlob(api, rw.gfxBlob, g) && InspectRsBlob(api, rw.computeBlob, c), "56dw: deserializa");
        Check(g.cost == 64u && c.cost == 64u, "56dw: coste exacto 64/64");
    }

    // 3) 62 DWORDs mixto: intento1 no cabe, intento2 full, coste 54/54.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 20, D3D12_SHADER_VISIBILITY_MESH),
            RsConstParam(1, 20, D3D12_SHADER_VISIBILITY_PIXEL),
            RsConstParam(2, 22, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 3, samplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "62dw: serializa");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "62dw: variantes construidas");
        Check(!rw.offIsCbv, "62dw: full (42+12=54)");
        Check((rw.gfxParamMap == std::vector<int32_t>{-1, 0, 1}), "62dw: gfxParamMap [-1,0,1]");
        Check((rw.computeParamMap == std::vector<int32_t>{0, -1, 1}), "62dw: computeParamMap [0,-1,1]");
        Check(rw.emuUav == 2 && rw.emuArgsCompute == 4 && rw.emuOffCompute == 5 && rw.emuSrv == 3 &&
                  rw.emuArgsGfx == 4 && rw.emuOffGfx == 5,
              "62dw: indices exactos full");
        InspectedRs g, c;
        Check(InspectRsBlob(api, rw.gfxBlob, g) && InspectRsBlob(api, rw.computeBlob, c), "62dw: deserializa");
        Check(g.cost == 54u && c.cost == 54u, "62dw: coste 54/54");
        Check(g.paramRegs.size() >= 2 && g.paramRegs[0] == 1 && g.paramRegs[1] == 2,
              "62dw: gfx conserva PIXEL/ALL");
        Check((g.paramVis.size() >= 2 && g.paramVis[0] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_PIXEL) &&
               g.paramVis[1] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)),
              "62dw: gfx vis PIXEL/ALL");
        Check(g.paramTypes.back() == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
              "62dw: full usa root constants b0[6]");
        Check(g.paramSpaces.back() == 999u, "62dw: b0 full space999");
        Check((g.samplerRegs == std::vector<UINT>{1, 2}), "62dw: gfx samplers PIXEL/ALL");
        Check(c.paramRegs.size() >= 2 && c.paramRegs[0] == 0 && c.paramRegs[1] == 2,
              "62dw: compute conserva MESH/ALL");
        Check(c.paramVis[0] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL) &&
                  c.paramVis[1] == static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL),
              "62dw: compute vis ALL");
        Check((c.samplerRegs == std::vector<UINT>{0, 2}), "62dw: compute samplers MESH/ALL");
    }

    // 4) 64 DWORDs mixto: full, coste 56/56.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 20, D3D12_SHADER_VISIBILITY_MESH),
            RsConstParam(1, 20, D3D12_SHADER_VISIBILITY_PIXEL),
            RsConstParam(2, 24, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 3, samplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "64dw-mix: serializa");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "64dw-mix: variantes construidas");
        Check(!rw.offIsCbv, "64dw-mix: full");
        Check((rw.gfxParamMap == std::vector<int32_t>{-1, 0, 1}), "64dw-mix: gfxMap");
        Check((rw.computeParamMap == std::vector<int32_t>{0, -1, 1}), "64dw-mix: computeMap");
        InspectedRs g, c;
        Check(InspectRsBlob(api, rw.gfxBlob, g) && InspectRsBlob(api, rw.computeBlob, c), "64dw-mix: deserializa");
        Check(g.cost == 56u && c.cost == 56u, "64dw-mix: coste 56/56");
    }

    // 5) 64 DWORDs todo ALL: no cabe ni en compact -> false limpio.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 32, D3D12_SHADER_VISIBILITY_ALL),
            RsConstParam(1, 32, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {RsSampler(0, D3D12_SHADER_VISIBILITY_MESH)};
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 2, samplers, 1, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "64dw-all: serializa");
        mh::emu::RootSigRewrite rw;
        rw.rewriteGfx = true;  // debe quedar limpio tras el rechazo
        Check(!mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "64dw-all: BuildRootSignatureVariants devuelve false");
        Check(!rw.rewriteGfx && rw.gfxBlob.empty() && rw.computeBlob.empty() && rw.emuUav < 0 &&
                  rw.gfxParamMap.empty(),
              "64dw-all: salida reseteada sin variantes");
    }

    // 6) MESH+PIXEL grandes: intento1 (70) no cabe, intento2 sin MESH (full) si.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 30, D3D12_SHADER_VISIBILITY_MESH),
            RsConstParam(1, 20, D3D12_SHADER_VISIBILITY_PIXEL),
            RsConstParam(2, 20, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(2, D3D12_SHADER_VISIBILITY_ALL),
        };
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 3, samplers, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, blob),
              "large: serializa");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "large: variantes construidas");
        Check(!rw.offIsCbv, "large: full (compute 62, gfx 52)");
        Check((rw.gfxParamMap == std::vector<int32_t>{-1, 0, 1}), "large: GFX descarta MESH");
        Check((rw.computeParamMap == std::vector<int32_t>{0, -1, 1}), "large: compute conserva MESH");
        InspectedRs g, c;
        Check(InspectRsBlob(api, rw.gfxBlob, g) && InspectRsBlob(api, rw.computeBlob, c), "large: deserializa");
        Check(g.cost == 52u && c.cost == 62u, "large: costes 52/62");
        Check(g.paramRegs.size() >= 2 && g.paramRegs[0] == 1 && g.paramRegs[1] == 2,
              "large: gfx PIXEL/ALL");
        Check((g.samplerRegs == std::vector<UINT>{1, 2}), "large: gfx samplers PIXEL/ALL");
        Check(c.paramRegs[0] == 0 && c.paramRegs[1] == 2, "large: compute MESH/ALL");
        Check((c.samplerRegs == std::vector<UINT>{0, 2}), "large: compute samplers MESH/ALL");
    }

    // 7) BuildHostRootSignatureBlob: remapea MESH/AMP -> VERTEX/HULL, limpia
    // DENY_VERTEX|DENY_HULL y conserva numero/orden/registro de parametros.
    {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 2, D3D12_SHADER_VISIBILITY_MESH),
            RsConstParam(1, 2, D3D12_SHADER_VISIBILITY_AMPLIFICATION),
            RsConstParam(2, 2, D3D12_SHADER_VISIBILITY_PIXEL),
            RsConstParam(3, 2, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_STATIC_SAMPLER_DESC samplers[] = {
            RsSampler(0, D3D12_SHADER_VISIBILITY_MESH),
            RsSampler(1, D3D12_SHADER_VISIBILITY_AMPLIFICATION),
            RsSampler(2, D3D12_SHADER_VISIBILITY_PIXEL),
            RsSampler(3, D3D12_SHADER_VISIBILITY_ALL),
        };
        const D3D12_ROOT_SIGNATURE_FLAGS flags =
            static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                                                    D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 4, samplers, 4, flags, blob), "host: serializa original");
        std::vector<uint8_t> host;
        Check(mh::emu::BuildHostRootSignatureBlob(blob.data(), blob.size(), host), "host: blob saneado");
        InspectedRs ins;
        Check(InspectRsBlob(api, host, ins), "host: blob saneado deserializable");
        Check(ins.paramTypes.size() == 4, "host: conserva 4 parametros (sin aux)");
        Check((ins.paramRegs == std::vector<UINT>{0, 1, 2, 3}), "host: orden/registro preservados");
        Check((ins.paramVis == std::vector<UINT>{static_cast<UINT>(D3D12_SHADER_VISIBILITY_VERTEX),
                                                 static_cast<UINT>(D3D12_SHADER_VISIBILITY_HULL),
                                                 static_cast<UINT>(D3D12_SHADER_VISIBILITY_PIXEL),
                                                 static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)}),
              "host: vis remapeadas MESH->VERTEX AMP->HULL");
        Check((ins.samplerRegs == std::vector<UINT>{0, 1, 2, 3}), "host: samplers preservados");
        Check((ins.samplerVis == std::vector<UINT>{static_cast<UINT>(D3D12_SHADER_VISIBILITY_VERTEX),
                                                   static_cast<UINT>(D3D12_SHADER_VISIBILITY_HULL),
                                                   static_cast<UINT>(D3D12_SHADER_VISIBILITY_PIXEL),
                                                   static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)}),
              "host: sampler vis remapeadas");
        Check((ins.flags & (D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS)) == 0,
              "host: DENY_VERTEX/DENY_HULL limpiados");
        Check(ins.cost == 8u, "host: coste 8");
    }
}

template <typename T>
void AddSub(std::vector<char>& buf, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const T& v) {
    const size_t off = buf.size();
    const size_t sz = mh::SubObjSize(t);
    buf.resize(off + sz, 0);
    mh::SubObj<T> s{};
    s.type = t;
    s.inner = v;
    const size_t copy = sizeof(s) < sz ? sizeof(s) : sz;
    std::memcpy(buf.data() + off, &s, copy);
}

uint32_t ReadSubU32(const mh::StreamItem* it) {
    uint32_t v = 0;
    if (it && it->size >= 8) std::memcpy(&v, it->ptr + 4, 4);
    return v;
}

std::vector<uint8_t> MakeDxbcWithSfi0(uint64_t flags, size_t truncateTo = 0) {
    std::vector<uint8_t> b(56, 0);
    b[0] = 'D';
    b[1] = 'X';
    b[2] = 'B';
    b[3] = 'C';
    uint32_t total = 56;
    uint32_t parts = 1;
    uint32_t off = 40;
    uint32_t sz = 8;
    std::memcpy(&b[24], &total, 4);
    std::memcpy(&b[28], &parts, 4);
    std::memcpy(&b[32], &off, 4);
    std::memcpy(&b[40], "SFI0", 4);
    std::memcpy(&b[44], &sz, 4);
    std::memcpy(&b[48], &flags, 8);
    if (truncateTo != 0 && truncateTo < b.size()) b.resize(truncateTo);
    return b;
}

void TestVariantPolicyAndFailureFlags() {
    // 0x4000 = MregFlags::PSO_CREATE_FAILED (contexto de fallo de PSO), no un
    // flag de D3D12_PIPELINE_STATE_FLAGS del stream.
    Check(static_cast<uint32_t>(mh::registry::MregFlags::PSO_CREATE_FAILED) == 0x4000u,
          "PSO_CREATE_FAILED == 0x4000");
    Check(static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS) == 0x4u,
          "D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS == 4");
    Check((static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG) & 0x4000u) == 0,
          "TOOL_DEBUG no comparte 0x4000");
    Check((static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS) & 0x4000u) == 0,
          "DYNAMIC_DEPTH_BIAS no comparte 0x4000");
    Check((static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_DYNAMIC_INDEX_BUFFER_STRIP_CUT) & 0x4000u) == 0,
          "DYNAMIC_INDEX_BUFFER_STRIP_CUT no comparte 0x4000");
    Check(BuildPsoFailureFlags(0u, false) == 0u, "flags: sin marcar no anade 0x4000");
    Check(BuildPsoFailureFlags(0x11u, false) == 0x11u, "flags: sin marcar preserva entryFlags");
    Check(BuildPsoFailureFlags(0u, true) == 0x4000u, "flags: marcar anade PSO_CREATE_FAILED=0x4000");
    Check(BuildPsoFailureFlags(0x11u, true) == 0x4011u, "flags: marcar OR-ea 0x4000 al contexto");
    Check(BuildPsoFailureFlags(0x4000u, true) == 0x4000u, "flags: marcar es idempotente");

    // Depth-only / auto-FAST degradado a FALLBACK.
    Check(!ShouldAttemptAutoFast(false, true, true), "auto_fast: PS nulo no se intenta");
    Check(!ShouldAttemptAutoFast(true, false, true), "auto_fast: FAST no disponible no se intenta");
    Check(!ShouldAttemptAutoFast(true, true, false), "auto_fast: sin NAN_SANITIZED no se intenta");
    Check(ShouldAttemptAutoFast(true, true, true), "auto_fast: PS+FAST+sanitizado si se intenta");

    VariantValidationPlan p = PlanVariantValidation(false, false, true, true, true);
    Check(!p.validateFast && !p.validateAutoFast, "plan: depth-only (res ausente) no valida FAST");
    p = PlanVariantValidation(false, true, false, true, true);
    Check(!p.validateFast && !p.validateAutoFast, "plan: depth-only (res presente) no valida FAST");
    p = PlanVariantValidation(true, false, true, false, false);
    Check(!p.validateFast && !p.validateAutoFast, "plan: auto-fast sin FAST disponible degrada");
    p = PlanVariantValidation(true, false, true, true, false);
    Check(!p.validateFast && !p.validateAutoFast, "plan: auto-fast sin NAN_SANITIZED degrada");
    p = PlanVariantValidation(true, false, true, true, true);
    Check(!p.validateFast && p.validateAutoFast, "plan: auto-fast valido se intenta");
    p = PlanVariantValidation(true, false, false, true, true);
    Check(!p.validateFast && !p.validateAutoFast, "plan: auto_fast deshabilitado no valida");
    p = PlanVariantValidation(true, true, false, false, false);
    Check(p.validateFast && !p.validateAutoFast, "plan: entrada de registro valida FAST");

    // Con FAST no validada y FALLBACK disponible la seleccion es FALLBACK.
    Check(ChooseVariantForPso(true, true, false, false, false, true) == mh::emu::VariantChoice::kFallback,
          "depth-only: seleccion final FALLBACK");
    Check(ChooseVariantForPso(true, false, false, false, false, true) == mh::emu::VariantChoice::kFallback,
          "depth-only: sin evidencia index usa FALLBACK");
    Check(ChooseVariantForPso(true, false, false, false, false, false) == mh::emu::VariantChoice::kNone,
          "depth-only: sin variantes queda kNone (fail-safe)");

    // Fallo de variante emulada (fast/fallback ausente): el handle real se
    // adquiere por el fallback null_vs del stream (o dummy si este falla),
    // nunca por stand-in sintetico; no se marca pso_failed.
    Check(ChooseStandinSelectionMode(false) == mh::emu::StandinSelectionMode::kStreamFallbackFirst,
          "fallback variante: sin variantes -> stream fallback null_vs primero");
    Check(ChooseStandinSelectionMode(true) == mh::emu::StandinSelectionMode::kEmuCandidatesFirst,
          "fallback variante: con variante -> candidato real/dummy primero");
    {
        const StandinCandidateEntry none[1] = {Cand(StandInCandidate::kFastGfx, 0)};
        CollisionSet noCollision;
        StandinPolicyResult r = ChooseStandinPolicyExt(none, 1, &CollideFn, &noCollision, true, false);
        Check(r.choice == StandinPolicyChoice::kFallbackStream,
              "fallback variante: sin candidato real ni dummy -> null_vs stream fallback");
        r = ChooseStandinPolicyExt(none, 1, &CollideFn, &noCollision, true, true);
        Check(r.choice == StandinPolicyChoice::kDummy, "fallback variante: si null_vs falla queda dummy real");
    }

    // ShaderNeedsNative16: solo bit 0x40000 (LowerPsIfNeeded se dispara con el).
    const std::vector<uint8_t> ps16 = MakeDxbcWithSfi0(0x40000ull);
    Check(mh::emu::ShaderNeedsNative16(ps16.data(), ps16.size()),
          "native16: SFI0 0x40000 detectado");
    const std::vector<uint8_t> ps16low = MakeDxbcWithSfi0(0x40020ull);
    Check(mh::emu::ShaderNeedsNative16(ps16low.data(), ps16low.size()),
          "native16: 0x40020 detectado");
    const std::vector<uint8_t> psMinPrec = MakeDxbcWithSfi0(0x20ull);
    Check(!mh::emu::ShaderNeedsNative16(psMinPrec.data(), psMinPrec.size()),
          "native16: 0x20 (min precision) no exige lower16");
    const std::vector<uint8_t> psNone = MakeDxbcWithSfi0(0ull);
    Check(!mh::emu::ShaderNeedsNative16(psNone.data(), psNone.size()),
          "native16: flags 0 no exige lower16");
    const std::vector<uint8_t> psTrunc = MakeDxbcWithSfi0(0x40000ull, 52);
    Check(!mh::emu::ShaderNeedsNative16(psTrunc.data(), psTrunc.size()),
          "native16: contenedor truncado no se detecta");
}

void TestStreamFlagsSubobject() {
    // Tamanios de subobjeto del SDK Agility 1.620.2 / Win64 (paridad Rust stream.rs).
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) == 8, "SubObjSize FLAGS=8");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) == 64, "SubObjSize DS2=64");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) == 64, "SubObjSize DS1=64");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) == 48, "SubObjSize RASTERIZER1=48");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) == 48, "SubObjSize RASTERIZER2=48");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) == 32, "SubObjSize VIEW_INSTANCING=32");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) == 40,
          "SubObjSize RT_FORMATS=40");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) == 40, "SubObjSize STREAM_OUTPUT=40");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) == 336, "SubObjSize BLEND=336");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) == 16, "SubObjSize SAMPLE_DESC=16");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) == 24, "SubObjSize CACHED_PSO=24");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) == 16,
          "SubObjSize ROOT_SIGNATURE=16");
    Check(mh::SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == 24, "SubObjSize MS=24");

    ID3D12RootSignature* fakeRs = reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x1000));
    const uint8_t fakeMs[16] = {1};
    const uint8_t fakePs[16] = {2};
    const uint8_t fakeVs[16] = {3};
    D3D12_SHADER_BYTECODE msBc{fakeMs, sizeof(fakeMs)};
    D3D12_SHADER_BYTECODE psBc{fakePs, sizeof(fakePs)};
    D3D12_SHADER_BYTECODE vsBc{fakeVs, sizeof(fakeVs)};
    D3D12_CACHED_PIPELINE_STATE cached{};
    D3D12_RASTERIZER_DESC1 r1{};
    r1.FillMode = D3D12_FILL_MODE_SOLID;
    r1.CullMode = D3D12_CULL_MODE_BACK;
    D3D12_RASTERIZER_DESC2 r2{};
    r2.FillMode = D3D12_FILL_MODE_WIREFRAME;
    r2.CullMode = D3D12_CULL_MODE_NONE;
    D3D12_DEPTH_STENCIL_DESC2 ds2{};
    ds2.DepthEnable = TRUE;
    ds2.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    D3D12_VIEW_INSTANCING_DESC vi{};
    vi.ViewInstanceCount = 1;
    D3D12_RT_FORMAT_ARRAY rtf{};
    rtf.NumRenderTargets = 1;
    rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_STREAM_OUTPUT_DESC so{};
    DXGI_SAMPLE_DESC sd{1, 0};

    std::vector<char> raw;
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, fakeRs);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsBc);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, cached);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
           D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    // FLAGS con payload opaco 0x4000 (NO es MregFlags; se preserva tal cual).
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS,
           static_cast<D3D12_PIPELINE_STATE_FLAGS>(0x4000));
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, 1u);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1, r1);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2, r2);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, ds2);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, vi);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtf);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT, so);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sd);
    Check((raw.size() & 7u) == 0u, "stream flags: tamano multiplo de 8");

    D3D12_PIPELINE_STATE_STREAM_DESC desc{};
    desc.SizeInBytes = raw.size();
    desc.pPipelineStateSubobjectStream = raw.data();
    mh::StreamView sv(&desc);
    Check(sv.ok, "stream flags: StreamView parsea stream con FLAGS/modernos");
    const mh::StreamItem* flagsIt = sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
    Check(flagsIt && flagsIt->size == 8 && ReadSubU32(flagsIt) == 0x4000u,
          "stream flags: FLAGS parsea payload opaco 0x4000");
    Check(sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) != nullptr, "stream: RASTERIZER1 presente");
    Check(sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) != nullptr, "stream: RASTERIZER2 presente");
    Check(sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) != nullptr, "stream: DS2 presente");
    Check(sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) != nullptr,
          "stream: VIEW_INSTANCING presente");

    mh::emu::MeshStreamParts parts;
    Check(mh::emu::SplitMeshPipelineStream(sv, parts), "stream flags: SplitMeshPipelineStream OK");
    // VIEW_INSTANCING no es POD-safe: el sidecar gfx_state.bin se desactiva.
    Check(!parts.podGfxStreamSafe, "stream flags: VIEW_INSTANCING -> podGfxStreamSafe=false");
    Check(!parts.baseStream.empty() && !parts.emuBaseStream.empty() && !parts.podBaseStream.empty(),
          "stream flags: partes no vacias");

    {
        D3D12_PIPELINE_STATE_STREAM_DESC bd{};
        bd.SizeInBytes = parts.baseStream.size();
        bd.pPipelineStateSubobjectStream = parts.baseStream.data();
        mh::StreamView bsv(&bd);
        Check(bsv.ok, "stream flags: baseStream reparseable");
        Check(bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == nullptr &&
                  bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) == nullptr &&
                  bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) == nullptr &&
                  bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) == nullptr,
              "stream flags: baseStream excluye shaders/topologia");
        const mh::StreamItem* bf = bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(bf && ReadSubU32(bf) == 0x4000u, "stream flags: baseStream conserva FLAGS 0x4000");
        Check(bsv.rootSignature() == fakeRs, "stream flags: baseStream conserva ROOT_SIGNATURE");
    }
    {
        D3D12_PIPELINE_STATE_STREAM_DESC ed{};
        ed.SizeInBytes = parts.emuBaseStream.size();
        ed.pPipelineStateSubobjectStream = parts.emuBaseStream.data();
        mh::StreamView esv(&ed);
        Check(esv.ok, "stream flags: emuBaseStream reparseable");
        const mh::StreamItem* ef = esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(ef && ef->size == 8 && ReadSubU32(ef) == 0u,
              "stream flags: emuBaseStream sanea FLAGS (0x4000 & 3 = 0)");
        Check(esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) != nullptr,
              "stream flags: emuBaseStream anade INPUT_LAYOUT vacio");
        Check(esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) == nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) == nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) == nullptr,
              "stream flags: emuBaseStream sin RS/MS/PS/topologia");
        Check(esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) != nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) != nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) != nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) != nullptr,
              "stream flags: emuBaseStream conserva subobjetos modernos");
        // Construir el stream emulado final (RS gfx + PS + VS + topologia) no
        // corrompe FLAGS ni el resto del estado.
        std::vector<char> emuFinal = parts.emuBaseStream;
        AddSub(emuFinal, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
        AddSub(emuFinal, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsBc);
        AddSub(emuFinal, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
               D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        AddSub(emuFinal, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, fakeRs);
        D3D12_PIPELINE_STATE_STREAM_DESC fd{};
        fd.SizeInBytes = emuFinal.size();
        fd.pPipelineStateSubobjectStream = emuFinal.data();
        mh::StreamView fsv(&fd);
        Check(fsv.ok, "stream flags: emu stream final reparseable");
        const mh::StreamItem* ff = fsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(ff && ReadSubU32(ff) == 0u, "stream flags: emu stream final sanea FLAGS (0)");
    }
    // FLAGS moderno real (DYNAMIC_DEPTH_BIAS=0x4) y caso 100% POD-safe.
    {
        std::vector<char> raw2;
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, fakeRs);
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, psBc);
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS,
               D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS);
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1, r1);
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, ds2);
        AddSub(raw2, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sd);
        D3D12_PIPELINE_STATE_STREAM_DESC d2{};
        d2.SizeInBytes = raw2.size();
        d2.pPipelineStateSubobjectStream = raw2.data();
        mh::StreamView sv2(&d2);
        Check(sv2.ok, "stream flags: stream DYNAMIC_DEPTH_BIAS parsea");
        const mh::StreamItem* f2 = sv2.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(f2 && ReadSubU32(f2) == 0x4u, "stream flags: DYNAMIC_DEPTH_BIAS=0x4 preservado");
        mh::emu::MeshStreamParts p2;
        Check(mh::emu::SplitMeshPipelineStream(sv2, p2), "stream flags: split stream POD-safe OK");
        Check(p2.podGfxStreamSafe, "stream flags: stream solo-POD -> podGfxStreamSafe=true");
        Check(p2.emuBaseStream.size() == p2.podBaseStream.size() + 24u,
              "stream flags: emuBaseStream == podBaseStream + INPUT_LAYOUT vacio");
        D3D12_PIPELINE_STATE_STREAM_DESC p2d{};
        p2d.SizeInBytes = p2.podBaseStream.size();
        p2d.pPipelineStateSubobjectStream = p2.podBaseStream.data();
        mh::StreamView p2sv(&p2d);
        Check(p2sv.ok, "stream flags: podBaseStream reparseable");
        const mh::StreamItem* pf = p2sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(pf && ReadSubU32(pf) == 0x4u, "stream flags: podBaseStream conserva FLAGS=0x4");
        D3D12_PIPELINE_STATE_STREAM_DESC e2d{};
        e2d.SizeInBytes = p2.emuBaseStream.size();
        e2d.pPipelineStateSubobjectStream = p2.emuBaseStream.data();
        mh::StreamView e2sv(&e2d);
        Check(e2sv.ok, "stream flags: emuBaseStream POD reparseable");
        const mh::StreamItem* e2f = e2sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(e2f && ReadSubU32(e2f) == 0u, "stream flags: emuBaseStream sanea FLAGS=0x4 -> 0");
    }
}

void TestV0106FlagsAndStreamHelpers() {
    // --- Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3) ---
    // Flags GFX/host: limpia TODOS los DENY_*, conserva stream-output/heap y
    // fuerza ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
    const uint32_t allDeny = 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x100u | 0x200u;  // 0x33e
    Check(mh::emu::GfxRootSignatureFlags(0u) == 0x1u, "v0106 flags: orig=0 -> 0x1 (ALLOW_IA)");
    Check(mh::emu::GfxRootSignatureFlags(allDeny) == 0x1u, "v0106 flags: todo DENY -> 0x1");
    const uint32_t origAll =
        allDeny | 0x80u /* LOCAL_ROOT (no se conserva) */ | 0x40u | 0x400u | 0x800u;
    Check(mh::emu::GfxRootSignatureFlags(origAll) == (0x1u | 0x40u | 0x400u | 0x800u),
          "v0106 flags: preserva STREAM_OUTPUT/heap y limpia DENY/LOCAL_ROOT");
    Check((mh::emu::GfxRootSignatureFlags(origAll) & allDeny) == 0u, "v0106 flags: sin DENY_*");

    // Helpers de stream (stream.{h,cpp}).
    Check(std::string(mh::SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)) ==
              std::string("ROOT_SIGNATURE"),
          "v0106 stream: nombre ROOT_SIGNATURE");
    Check(std::string(mh::SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT)) ==
              std::string("INPUT_LAYOUT"),
          "v0106 stream: nombre INPUT_LAYOUT");
    Check(std::string(mh::SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS)) == std::string("FLAGS"),
          "v0106 stream: nombre FLAGS");
    Check(std::string(mh::SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2)) ==
              std::string("DEPTH_STENCIL2"),
          "v0106 stream: nombre DEPTH_STENCIL2");
    Check(std::string(mh::SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2)) ==
              std::string("RASTERIZER2"),
          "v0106 stream: nombre RASTERIZER2");
    Check(std::string(mh::SubobjectTypeName(static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(999))) ==
              std::string("UNKNOWN"),
          "v0106 stream: nombre UNKNOWN");
    Check(mh::SanitizeGfxPipelineFlags(0xFFFFu) == 0x3u && mh::SanitizeGfxPipelineFlags(0xDEADu) == 0x1u &&
              mh::SanitizeGfxPipelineFlags(0x4u) == 0u,
          "v0106 stream: SanitizeGfxPipelineFlags mascara 0x3");

    std::vector<char> emptyIl;
    mh::AppendEmptyInputLayout(emptyIl);
    Check(emptyIl.size() == 24u, "v0106 stream: AppendEmptyInputLayout 24 B");
    uint32_t emptyIlType = 0;
    if (emptyIl.size() >= 4u) std::memcpy(&emptyIlType, emptyIl.data(), 4);
    bool emptyIlZero = true;
    for (size_t i = 4; i < emptyIl.size(); ++i)
        if (emptyIl[i] != 0) emptyIlZero = false;
    Check(emptyIlType == static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) &&
              emptyIlZero,
          "v0106 stream: AppendEmptyInputLayout type INPUT_LAYOUT + resto cero");

    // Stream crudo con FLAGS no saneado, INPUT_LAYOUT no vacio, POD y mesh.
    ID3D12RootSignature* fakeRs = reinterpret_cast<ID3D12RootSignature*>(static_cast<uintptr_t>(0x1000));
    D3D12_INPUT_ELEMENT_DESC elem{};
    D3D12_INPUT_LAYOUT_DESC il{};
    il.pInputElementDescs = &elem;
    il.NumElements = 1;
    DXGI_SAMPLE_DESC sd{1, 0};
    uint8_t msData[16] = {};
    D3D12_SHADER_BYTECODE msBc{msData, sizeof msData};
    std::vector<char> raw;
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS,
           static_cast<D3D12_PIPELINE_STATE_FLAGS>(0xDEADu));
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, il);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sd);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, fakeRs);
    AddSub(raw, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, msBc);
    Check((raw.size() & 7u) == 0u, "v0106 stream: raw alineado");

    D3D12_PIPELINE_STATE_STREAM_DESC rd{};
    rd.SizeInBytes = raw.size();
    rd.pPipelineStateSubobjectStream = raw.data();
    mh::StreamView rsv(&rd);
    Check(rsv.ok, "v0106 stream: StreamView parsea raw");
    Check(rsv.HasInputLayout(), "v0106 stream: HasInputLayout true");
    const std::vector<uint32_t> expectedTypes = {
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS),
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT),
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC),
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE),
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS),
    };
    Check(rsv.SubobjectTypes() == expectedTypes, "v0106 stream: SubobjectTypes ordenado");
    Check(rsv.DescribeSubobjects() == "FLAGS,INPUT_LAYOUT,SAMPLE_DESC,ROOT_SIGNATURE,MS",
          "v0106 stream: DescribeSubobjects");
    const std::optional<uint32_t> flagsOpt = rsv.ReadFlags();
    Check(flagsOpt.has_value() && *flagsOpt == 0xDEADu, "v0106 stream: ReadFlags raw 0xDEAD");
    const auto ilInfo = rsv.InputLayoutInfo();
    Check(ilInfo.has_value() && ilInfo->first == static_cast<const void*>(&elem) && ilInfo->second == 1u,
          "v0106 stream: InputLayoutInfo ptr/numElements");

    const mh::StreamDiag diag = mh::InspectStreamBytes(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
    Check(diag.ok && diag.flags.has_value() && *diag.flags == 0xDEADu && diag.hasInputLayout &&
              diag.inputLayoutElements.has_value() && *diag.inputLayoutElements == 1u &&
              diag.description == rsv.DescribeSubobjects() && diag.types == expectedTypes,
          "v0106 stream: InspectStreamBytes snapshot completo");
    uint8_t bad8[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    Check(!mh::InspectStreamBytes(nullptr, 0).ok && !mh::InspectStreamBytes(bad8, 7).ok &&
              !mh::InspectStreamBytes(bad8, 8).ok,
          "v0106 stream: InspectStreamBytes rechaza null/desalineado/tipo invalido");

    mh::emu::MeshStreamParts parts;
    Check(mh::emu::SplitMeshPipelineStream(rsv, parts), "v0106 split: OK");
    Check(parts.podGfxStreamSafe, "v0106 split: INPUT_LAYOUT/RS/MS excluidos -> pod seguro");
    {
        D3D12_PIPELINE_STATE_STREAM_DESC bd{};
        bd.SizeInBytes = parts.baseStream.size();
        bd.pPipelineStateSubobjectStream = parts.baseStream.data();
        mh::StreamView bsv(&bd);
        Check(bsv.ok, "v0106 split: baseStream reparseable");
        const mh::StreamItem* bif = bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
        Check(bif != nullptr && bif->size == 24u, "v0106 split: baseStream conserva INPUT_LAYOUT raw");
        const auto bil = bsv.InputLayoutInfo();
        Check(bil.has_value() && bil->first == static_cast<const void*>(&elem) && bil->second == 1u,
              "v0106 split: baseStream INPUT_LAYOUT ptr/num intactos");
        const mh::StreamItem* bf = bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(bf != nullptr && ReadSubU32(bf) == 0xDEADu, "v0106 split: baseStream FLAGS raw intacto");
        Check(bsv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == nullptr,
              "v0106 split: baseStream excluye MS");
        Check(bsv.rootSignature() == fakeRs, "v0106 split: baseStream conserva ROOT_SIGNATURE");
    }
    {
        D3D12_PIPELINE_STATE_STREAM_DESC ed{};
        ed.SizeInBytes = parts.emuBaseStream.size();
        ed.pPipelineStateSubobjectStream = parts.emuBaseStream.data();
        mh::StreamView esv(&ed);
        Check(esv.ok, "v0106 split: emuBaseStream reparseable");
        Check(esv.SubobjectTypes() ==
                  std::vector<uint32_t>{
                      static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS),
                      static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC),
                      static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT)},
              "v0106 split: emuBaseStream orden FLAGS,SAMPLE_DESC,INPUT_LAYOUT vacio");
        const mh::StreamItem* ef = esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(ef != nullptr && ReadSubU32(ef) == (0xDEADu & 0x3u), "v0106 split: emuBaseStream FLAGS saneado");
        const auto eil = esv.InputLayoutInfo();
        Check(eil.has_value() && eil->first == nullptr && eil->second == 0u,
              "v0106 split: emuBaseStream INPUT_LAYOUT vacio (null,0)");
        Check(esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) == nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == nullptr &&
                  esv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) != nullptr,
              "v0106 split: emuBaseStream excluye RS/MS y anade INPUT_LAYOUT");
        const mh::StreamDiag ediag = mh::InspectStreamBytes(
            reinterpret_cast<const uint8_t*>(parts.emuBaseStream.data()), parts.emuBaseStream.size());
        Check(ediag.ok && ediag.flags.has_value() && *ediag.flags == 1u && ediag.hasInputLayout &&
                  ediag.inputLayoutElements.has_value() && *ediag.inputLayoutElements == 0u,
              "v0106 split: InspectStreamBytes emu flags=1 input_layout=0");
    }
    {
        D3D12_PIPELINE_STATE_STREAM_DESC pd{};
        pd.SizeInBytes = parts.podBaseStream.size();
        pd.pPipelineStateSubobjectStream = parts.podBaseStream.data();
        mh::StreamView psv(&pd);
        Check(psv.ok, "v0106 split: podBaseStream reparseable");
        Check(psv.SubobjectTypes() ==
                  std::vector<uint32_t>{
                      static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS),
                      static_cast<uint32_t>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC)},
              "v0106 split: podBaseStream FLAGS,SAMPLE_DESC (sin INPUT_LAYOUT)");
        const mh::StreamItem* pf = psv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
        Check(pf != nullptr && ReadSubU32(pf) == 0xDEADu, "v0106 split: podBaseStream FLAGS raw intacto");
    }

    // --- Root flags reales con serialize/deserialize (si hay d3d12.dll) ---
    RsTestApi& api = GetRsTestApi();
    if (api.ok) {
        const D3D12_ROOT_PARAMETER1 params[] = {
            RsConstParam(0, 4, D3D12_SHADER_VISIBILITY_MESH),
            RsConstParam(1, 4, D3D12_SHADER_VISIBILITY_PIXEL),
        };
        const uint32_t origFlags = allDeny | 0x40u;  // todos DENY_* + ALLOW_STREAM_OUTPUT
        std::vector<uint8_t> blob;
        Check(SerializeRsBlob(api, params, 2, nullptr, 0,
                              static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(origFlags), blob),
              "v0106 rs: serializa con DENY_* + STREAM_OUTPUT");
        mh::emu::RootSigRewrite rw;
        Check(mh::emu::BuildRootSignatureVariants(blob.data(), blob.size(), rw, false),
              "v0106 rs: BuildRootSignatureVariants");
        const uint32_t expectedGfx = mh::emu::GfxRootSignatureFlags(origFlags);
        Check(expectedGfx == 0x41u, "v0106 rs: gfx esperado 0x41 (ALLOW_IA|STREAM_OUTPUT)");
        Check(rw.origFlags == origFlags && rw.gfxFlags == expectedGfx && rw.computeFlags == 0u,
              "v0106 rs: orig/gfx/compute flags propagados");
        InspectedRs g;
        Check(InspectRsBlob(api, rw.gfxBlob, g), "v0106 rs: gfx blob deserializable");
        Check((static_cast<uint32_t>(g.flags) & allDeny) == 0u &&
                  static_cast<uint32_t>(g.flags) == expectedGfx,
              "v0106 rs: gfx blob limpia DENY y activa ALLOW_IA/STREAM_OUTPUT");
        InspectedRs c;
        Check(InspectRsBlob(api, rw.computeBlob, c) && static_cast<uint32_t>(c.flags) == 0u,
              "v0106 rs: compute blob solo heap flags (0)");
        std::vector<uint8_t> host;
        Check(mh::emu::BuildHostRootSignatureBlob(blob.data(), blob.size(), host), "v0106 rs: host blob");
        InspectedRs h;
        Check(InspectRsBlob(api, host, h) && static_cast<uint32_t>(h.flags) == expectedGfx,
              "v0106 rs: host blob misma politica gfx");
        // orig NONE -> gfx 0x1
        std::vector<uint8_t> blobNone;
        Check(SerializeRsBlob(api, params, 2, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_NONE, blobNone),
              "v0106 rs: serializa NONE");
        mh::emu::RootSigRewrite rwNone;
        Check(mh::emu::BuildRootSignatureVariants(blobNone.data(), blobNone.size(), rwNone, false) &&
                  rwNone.origFlags == 0u && rwNone.gfxFlags == 0x1u,
              "v0106 rs: orig NONE -> gfxFlags/0x1");
    }
}

}  // namespace

int test_hito10_v0102_main() {
    g_failures = 0;
    TestSlotAndTypePolicy();
    TestSyntheticStandinParser();
    TestStandinPolicyPreference();
    TestStandinPolicyExt();
    TestHookGuards();
    TestRootSignatureVariants();
    TestVariantPolicyAndFailureFlags();
    TestStreamFlagsSubobject();
    TestV0106FlagsAndStreamHelpers();
    if (g_failures == 0) {
        std::printf("test_hito10_v0102: OK\n");
        return 0;
    }
    std::fprintf(stderr, "test_hito10_v0102: %d fallo(s)\n", g_failures);
    return 1;
}
