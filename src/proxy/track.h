// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Registro en runtime (solo captura; Hito 1 no emula nada):
//  - recursos (VA de buffer + tamano, flags, heap) y estado dirty/writes
//  - root signatures (hash SHA-256 del blob) y layout de parametros
//  - PSOs mesh (hashes MS/PS/AS, root sig) y command signatures mesh
//  - estado por command list (PSO, root signature, root args, IB/VB, topologia)
//  - heaps de descriptores y vistas buffer (para resolver descriptor tables)
//  - emision de eventos 'pso', 'command_signature', 'dispatch_mesh',
//    'execute_indirect_mesh' y 'buffer_write' en logs/capture.jsonl.
// Todo O(1) por VA/puntero con unordered_map + shared_mutex; sin AddRef/Release
// sobre objetos del juego (las claves son void* sin conteo de referencias).
#pragma once

#include <d3d12.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "emu_logic.h"

namespace mh {
namespace track {

inline constexpr UINT kMaxRootParams = 64;
inline constexpr UINT kMaxConstDwords = 1024;

// Estado por command list compartido con el modulo de emulacion (Hito 3).
struct RootArg {
    enum Kind : uint8_t { None = 0, Table, Consts, Cbv, Srv, Uav } kind = None;
    uint64_t value = 0;
    std::vector<UINT> consts;
};

struct BindState {
    void* rs = nullptr;
    std::vector<RootArg> args;
    void reset(void* r) {
        rs = r;
        args.clear();
        // conserva capacidad acotada por kMaxRootParams (64)
    }
    RootArg* at(UINT i) {
        if (i >= kMaxRootParams) return nullptr;
        if (args.size() <= i) args.resize((size_t)i + 1);
        return &args[i];
    }
};

struct ClState {
    void* pso = nullptr;
    uint32_t topo = 0;
    bool hasIb = false;
    D3D12_INDEX_BUFFER_VIEW ib{};
    std::vector<std::pair<UINT, D3D12_VERTEX_BUFFER_VIEW>> vbs;
    BindState gfx, cmp;
    // Hito 3 (M1): clave ID3D12Device* (misma que indexa DevState::map) del
    // dispositivo emulado, y slots del upload ring reservados por esta
    // grabacion; el estado fisico del scratch vive por DISPOSITIVO (EmuDevice),
    // no por command list (C3).
    void* emuDevice = nullptr;
    // Hito 4 (residual Medio): cada slot reservado lleva reservaId/ownerGen
    // monotono para que OnClReset no libere un slot re-reservado por otra CL.
    std::vector<emu::UploadSlotRef> emuUploadSlots;
    // R5: estado final del scratch tras la grabacion emulada de esta CL. Se usa
    // para restaurar/confirmar el estado fisico del dispositivo en Reset/Execute
    // (fail-safe si una CL con DispatchMesh grabado se resetea sin ejecutar).
    D3D12_RESOURCE_STATES emuScratchStateAfter = D3D12_RESOURCE_STATE_COMMON;
    bool emuScratchRecorded = false;
    // Hito 6: estado GPU de los buffers auxiliares del proxy (registros
    // normalizados para pCountBuffer y record combinado prefijo+DrawIndexed).
    D3D12_RESOURCE_STATES emuNormStateAfter = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES emuDrawRecStateAfter = D3D12_RESOURCE_STATE_COMMON;
    bool emuTouchedNorm = false;
    bool emuTouchedDrawRec = false;
    // Hito 5A: version monotona del estado de grabacion (PSO, root signature,
    // root args, IB/VB, topologia y resets). Las caches por ClState del hot
    // path de DispatchMesh se invalidan comparando esta version.
    uint64_t stateVer = 0;
    // Identidad unica del ClState (evita falsos aciertos por reutilizacion de
    // direccion en caches thread-local que guardan solo punteros).
    uint64_t id = NextId();
    static uint64_t NextId() {
        static std::atomic<uint64_t> n{0};
        return n.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    // Hito 7 Fase 1: dirty-tracking del estado emulado en la CL (evita
    // re-enlazar RS/root args/SRV/UAV/IB/topo y restaurar estado entre
    // DispatchMesh consecutivos). Se vacia via FlushEmuStateIfActive antes de
    // cualquier draw/dispatch/executeIndirect no-mesh del juego.
    bool emuActive = false;
    // Hotfix v0.10.6 (paridad Rust v0.10.7): estado del driver mutado por
    // emulacion (root signature, bindings, PSO, IB, topologia) pendiente de
    // restaurar antes de que el host reutilice esa etapa. Se limpian en
    // emuDirtyReset()/fullReset()/OnCmdClose()/OnCmdSetRootSignature().
    bool compute_state_dirty = false;
    bool graphics_state_dirty = false;
    bool emuBoundTopoTri = false;
    bool emuBoundOffValid = false;
    uint32_t emuBoundIbSize = 0;
    uint32_t emuBoundIbFmt = 0;
    UINT emuBoundOff[6]{};
    void* emuBoundComputeRs = nullptr;
    void* emuBoundGfxRs = nullptr;
    uint64_t emuBoundArgsVer = 0;
    uint64_t emuBoundScratchVA = 0;

    // Hito 8A: cola diferida para Barrier Fusion (CS_1..CS_N -> 1 barrera -> VS_1..VS_N).
    struct PendingDispatch {
        uint64_t meshGroupId = 0;
        uint64_t layoutHash = 0;
        void* computeRs = nullptr;
        void* gfxRs = nullptr;
        void* csPso = nullptr;
        void* gfxPso = nullptr;
        UINT emuUav = 0;
        UINT emuSrv = 0;
        UINT emuArgsGfx = 0;
        UINT emuArgsCompute = 0;
        UINT emuOffGfx = 0;
        UINT emuOffCompute = 0;
        bool offIsCbv = false;
        uint64_t offVa = 0;
        bool isLine = false;
        bool compacted = false;
        bool indexOnly = false;
        uint32_t ibFmt = 0;
        uint32_t idxRegion = 0;
        uint32_t maxPrims = 0;
        UINT nx = 0;
        UINT ny = 0;
        UINT nz = 0;
        UINT ox = 0;
        UINT oy = 0;
        UINT oz = 0;
        uint64_t dimsVa = 0;
        std::shared_ptr<const std::vector<int32_t>> gfxParamMap;
        std::shared_ptr<const std::vector<int32_t>> computeParamMap;
        emu::ScratchSlotAlloc slotAlloc{};
        uint64_t scratchSlotVa = 0;
        bool hasGfxArgsOverride = false;
        BindState gfxArgsOverride;
        uint64_t stateVer = 0;
        bool hasGameUav = false;
        bool isFast = false;
    };
    std::vector<PendingDispatch> pendingDispatches;
    std::vector<emu::ScratchSlotAlloc> pendingAllocs;
    uint64_t pendingLastStateVer = 0;
    bool hasPendingDispatches = false;

    // Hito 9 (Hito 6 Rust): muestras del profiler GPU opt-in grabadas en esta
    // CL (MESH_HYBRID_PROFILE_GPU=1). Se recogen en ExecuteCommandLists y se
    // limpian en Reset.
    struct ProfSample {
        uint32_t slot = 0;
        uint32_t nx = 0;
        uint32_t ny = 0;
        uint32_t nz = 0;
        bool fused = false;
    };
    std::vector<ProfSample> profSamples;
    // Hito 9 (Bloque 2): slots de readback asincrono del TopologyCache
    // (slot, token de generacion) reservados por esta grabacion.
    std::vector<std::pair<uint32_t, uint64_t>> topoRbSlots;
    // Hotfix v0.10.5 (paridad Rust v0.10.6): la CL uso Enhanced Barriers
    // (ID3D12GraphicsCommandList7::Barrier); TopologyCache se desactiva
    // fail-safe para no mezclar barreras legacy/enhanced en la misma CL.
    bool enhancedBarriersSeen = false;

    void bump() { ++stateVer; }

    void emuDirtyReset() noexcept;
    void clearPendingDispatches() noexcept;

    void fullReset(void* p) {
        pso = p;
        topo = 0;
        hasIb = false;
        ib = {};
        vbs.clear();
        gfx.reset(nullptr);
        cmp.reset(nullptr);
        clearPendingDispatches();
        emuDirtyReset();
        enhancedBarriersSeen = false;
        bump();
        // emuUploadSlots/emuDevice se conservan tras Close para que el hook de
        // ExecuteCommandLists asigne el fence; Reset/ClearState los limpian via
        // emu::OnClReset() antes de llamar a este reset.
    }
    void emuUploadReset() {
        emuDevice = nullptr;
        emuUploadSlots.clear();
        emuScratchRecorded = false;
        emuScratchStateAfter = D3D12_RESOURCE_STATE_COMMON;
        emuNormStateAfter = D3D12_RESOURCE_STATE_COMMON;
        emuDrawRecStateAfter = D3D12_RESOURCE_STATE_COMMON;
        emuTouchedNorm = false;
        emuTouchedDrawRec = false;
        clearPendingDispatches();
        profSamples.clear();
        topoRbSlots.clear();
        emuDirtyReset();
        enhancedBarriersSeen = false;
    }
};

// Hito 7 Fase 1: contador global de CLs con emuActive=true (fast-path de 1 load).
bool AnyEmuActive() noexcept;
void SetEmuActive(ClState& s, bool active) noexcept;
// Hito 8A: contador global de CLs con pendingDispatches no vacio.
bool AnyPendingDispatches() noexcept;
void SetHasPendingDispatches(ClState& s, bool has) noexcept;

// Devuelve (creando si hace falta) el estado O(1) de la command list.
// Nunca lanza; thread-safe via shared_ptr y mapa protegido por shared_mutex.
std::shared_ptr<ClState> GetClState(void* cl) noexcept;
// Lookup sin crear (para hooks de ejecucion/logging).
std::shared_ptr<ClState> FindClState(void* cl) noexcept;

enum WriteKind : int {
    kWkNone = 0,
    kWkCopyBufferRegion = 1,
    kWkCopyResource = 2,
    kWkCopyTextureRegion = 3,
    kWkClearUavUint = 4,
    kWkClearUavFloat = 5,
    // 6 no se usa (CopyTiles no se hookea; no emitir nombres para el)
    kWkResourceBarrier = 7,
};

// Variantes de root descriptors (vaKind).
enum RootVa : int { kVaCbv = 0, kVaSrv = 1, kVaUav = 2 };

void OnRootSignatureCreated(void* rs, const void* blob, size_t blobLen);
void OnSignatureBlobSerialized(const void* blob, size_t blobLen, const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc);
void OnPsoCreated(void* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, HRESULT hr);
void OnCommandSignatureCreated(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, HRESULT hr);
void OnResourceCreated(ID3D12Resource* res, const D3D12_RESOURCE_DESC* desc, D3D12_HEAP_TYPE heap);
void OnDescriptorHeapCreated(ID3D12Device* dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC* desc);
void OnSrvCreated(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest, bool hasDesc);
void OnUavCreated(ID3D12Resource* res, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest, bool hasDesc);

void OnCmdReset(void* cl, void* pso);
void OnCmdClearState(void* cl, void* pso);
void OnCmdClose(void* cl);
// Hotfix v0.10.5: marca la CL como usuaria de Enhanced Barriers (TopologyCache
// fail-safe a FAST dinamico; paridad Rust on_cl_enhanced_barrier).
void OnClEnhancedBarrier(void* cl) noexcept;
void OnCmdDestroyed(void* cl) noexcept;
void OnCmdSetPso(void* cl, void* pso);
void OnCmdSetRootSignature(void* cl, bool graphics, void* rs);
void OnCmdRootTable(void* cl, bool graphics, UINT rootParam, uint64_t gpuHandle);
void OnCmdRootConst1(void* cl, bool graphics, UINT rootParam, UINT value, UINT offset);
void OnCmdRootConstN(void* cl, bool graphics, UINT rootParam, UINT num, const void* data, UINT offset);
void OnCmdRootVa(void* cl, bool graphics, int vaKind, UINT rootParam, uint64_t va);
void OnCmdTopology(void* cl, D3D12_PRIMITIVE_TOPOLOGY topo);
void OnCmdIndexBuffer(void* cl, const D3D12_INDEX_BUFFER_VIEW* view);
void OnCmdVertexBuffers(void* cl, UINT startSlot, UINT num, const D3D12_VERTEX_BUFFER_VIEW* views);
void OnCmdWrite(void* cl, ID3D12Resource* dst, int writeKind);
void OnCmdDispatchMesh(void* cl, UINT x, UINT y, UINT z, bool emulated);
void OnCmdExecuteIndirect(void* cl, void* sig, UINT maxCount, ID3D12Resource* args, UINT64 argsOff,
                          ID3D12Resource* count, UINT64 countOff);

}  // namespace track
}  // namespace mh
