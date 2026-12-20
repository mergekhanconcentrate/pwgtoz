// free signals: https://194-242-56-10.sslip.io/m/gh
// Hito 3: emulacion Mesh -> Compute + Vertex dentro del proxy d3d12.dll.
// - CheckFeatureSupport spoof per-device (native16) + patron de root signature
//   variante (gfx/compute) + PSOs emulados + DispatchMesh real por chunks.
// - Todo el estado caliente es O(1) por puntero/VA; sin escaneos GPU.
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

#include "emu_logic.h"
#include "stream.h"

namespace mh::emu {

struct RsParamLayout {
    uint32_t type = 0;  // D3D12_ROOT_PARAMETER_TYPE
    uint32_t shaderRegister = 0;
    uint32_t space = 0;
    uint32_t numDwords = 0;
};

struct RootSigRewrite {
    bool rewriteGfx = false;
    std::vector<uint8_t> gfxBlob;
    std::vector<uint8_t> computeBlob;
    uint32_t numParams = 0;
    uint32_t nodeMask = 0;
    // Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): flags originales y
    // flags usados en las variantes gfx (all DENY_* limpiados + ALLOW_IA) y
    // compute (solo heap-direct).
    uint32_t origFlags = 0;
    uint32_t gfxFlags = 0;
    uint32_t computeFlags = 0;
    int emuUav = -1;
    int emuSrv = -1;
    int emuArgsGfx = -1;
    int emuArgsCompute = -1;
    int emuOffGfx = -1;
    int emuOffCompute = -1;
    bool offIsCbv = false;
    std::vector<int32_t> gfxParamMap;
    std::vector<int32_t> computeParamMap;
    std::vector<RsParamLayout> params;  // layout original (M8)
};

struct EmuDeviceOps {
    HRESULT (*createComputePso)(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid,
                                void** out) = nullptr;
    HRESULT (*createGfxPso)(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID riid,
                            void** out) = nullptr;
    HRESULT (*createBuffer)(ID3D12Device* dev, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
                            D3D12_RESOURCE_STATES state, ID3D12Resource** out) = nullptr;
    HRESULT (*createRootSignature)(ID3D12Device* dev, UINT nodeMask, const void* blob, SIZE_T len, REFIID riid,
                                   void** out) = nullptr;
    HRESULT (*createCommandSignature)(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                      ID3D12RootSignature* rootSig, REFIID riid, void** out) = nullptr;
};

struct EmuClOps {
    void (STDMETHODCALLTYPE* resourceBarrier)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*) = nullptr;
    void (STDMETHODCALLTYPE* setPipelineState)(ID3D12GraphicsCommandList*, ID3D12PipelineState*) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRootSignature)(ID3D12GraphicsCommandList*, ID3D12RootSignature*) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRootSignature)(ID3D12GraphicsCommandList*, ID3D12RootSignature*) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRootDescriptorTable)(ID3D12GraphicsCommandList*, UINT,
                                                            D3D12_GPU_DESCRIPTOR_HANDLE) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRootDescriptorTable)(ID3D12GraphicsCommandList*, UINT,
                                                             D3D12_GPU_DESCRIPTOR_HANDLE) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRoot32BitConstants)(ID3D12GraphicsCommandList*, UINT, UINT, const void*,
                                                           UINT) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRoot32BitConstants)(ID3D12GraphicsCommandList*, UINT, UINT, const void*,
                                                            UINT) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRootConstantBufferView)(ID3D12GraphicsCommandList*, UINT,
                                                               D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRootConstantBufferView)(ID3D12GraphicsCommandList*, UINT,
                                                                D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRootShaderResourceView)(ID3D12GraphicsCommandList*, UINT,
                                                               D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRootShaderResourceView)(ID3D12GraphicsCommandList*, UINT,
                                                                D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* setComputeRootUnorderedAccessView)(ID3D12GraphicsCommandList*, UINT,
                                                                D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* setGraphicsRootUnorderedAccessView)(ID3D12GraphicsCommandList*, UINT,
                                                                 D3D12_GPU_VIRTUAL_ADDRESS) = nullptr;
    void (STDMETHODCALLTYPE* iasetIndexBuffer)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*) = nullptr;
    void (STDMETHODCALLTYPE* iasetPrimitiveTopology)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY) = nullptr;
    void (STDMETHODCALLTYPE* dispatch)(ID3D12GraphicsCommandList*, UINT, UINT, UINT) = nullptr;
    void (STDMETHODCALLTYPE* drawInstanced)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT) = nullptr;
    void (STDMETHODCALLTYPE* drawIndexedInstanced)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) = nullptr;
    void (STDMETHODCALLTYPE* executeIndirect)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT,
                                              ID3D12Resource*, UINT64, ID3D12Resource*, UINT64) = nullptr;
    void (STDMETHODCALLTYPE* copyBufferRegion)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, ID3D12Resource*,
                                               UINT64, UINT64) = nullptr;
    // Hito 9 (Hito 6 Rust): callbacks originales sin hook para el profiler GPU
    // opt-in (MESH_HYBRID_PROFILE_GPU=1).
    void (STDMETHODCALLTYPE* endQuery)(ID3D12GraphicsCommandList*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT) = nullptr;
    void (STDMETHODCALLTYPE* resolveQueryData)(ID3D12GraphicsCommandList*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT,
                                               UINT, ID3D12Resource*, UINT64) = nullptr;
    HRESULT (STDMETHODCALLTYPE* createBuffer)(ID3D12Device*, D3D12_HEAP_TYPE, UINT64, D3D12_RESOURCE_FLAGS,
                                              D3D12_RESOURCE_STATES, ID3D12Resource**) = nullptr;
    HRESULT (*createCommandSignature)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*,
                                      REFIID, void**) = nullptr;
    // Hito 6: recursos internos del pre-pass de count buffer y firmas
    // internas cacheadas con prefijos.
    HRESULT (*createComputePso)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**) = nullptr;
    HRESULT (*createGfxPso)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**) = nullptr;
    HRESULT (*createRootSignature)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**) = nullptr;
};

// Inicializacion perezosa (fuera de DllMain): directorios y cache root.
void Init(const std::wstring& proxyDir, const std::wstring& exeDir, const std::wstring& logDir) noexcept;

// Feature support / D3D12CreateDevice.
void SetSpoof122(bool v) noexcept;
bool GetSpoof122() noexcept;
void SetDeviceNative16(ID3D12Device* dev, bool supported) noexcept;
bool GetDeviceNative16(ID3D12Device* dev) noexcept;
// Hito 7 Fase 2: precarga pso_cache.bin v2 y pipeline_lib.bin en RAM al crear
// el dispositivo (elimina lecturas de disco / init de identidad en PSO[0]).
void OnDeviceCreated(ID3D12Device* dev) noexcept;

// Hotfix v0.10.4: diagnostico de fallos de driver en creacion de PSOs.
void LogDriverPsoFailure(const char* stage, const char* source, HRESULT hr, ID3D12Device* dev,
                         const std::string& layoutHex) noexcept;
bool IsDeviceRemovedHr(ID3D12Device* dev, HRESULT hr) noexcept;
// Hotfix v0.10.5 (paridad Rust v0.10.6): detalle extendido con subobjetos del
// stream y flags de root signature usados en el intento fallido.
void LogDriverPsoFailureDetail(const char* stage, uint64_t layoutHash, const std::vector<char>& stream, size_t psLen,
                               uint32_t origRsFlags, uint32_t gfxRsFlags) noexcept;

// Hotfix v0.10.5 (paridad Rust v0.10.6 Bloque 3): flags GFX/host de root
// signature: limpia TODOS los DENY_*_SHADER_ROOT_ACCESS, conserva
// ALLOW_STREAM_OUTPUT y los flags heap-direct, y fuerza
// ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
uint32_t GfxRootSignatureFlags(uint32_t orig) noexcept;

// Root signatures.
void SetRootSigApi(PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize,
                   PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createDeserializer) noexcept;
bool BuildRootSignatureVariants(const void* blob, SIZE_T len, RootSigRewrite& out,
                                bool requireMeshVisibility = true) noexcept;
bool BuildHostRootSignatureBlob(const void* blob, SIZE_T len, std::vector<uint8_t>& out) noexcept;
// Hito 4.1: si el blob es un contenedor de shader/root signature deserializable,
// devuelve el blob de root signature serializado canonico (identidad estable
// entre el runtime y mesh_warmer). false si no se puede canonicalizar.
bool CanonicalizeRootSignature(const void* blob, SIZE_T len, std::vector<uint8_t>& out) noexcept;
void RegisterRootSignature(void* rs, UINT nodeMask, const void* originalBlob, SIZE_T originalLen,
                           const RootSigRewrite& rw, ID3D12RootSignature* computeRs) noexcept;
void RegisterRootSignatureExt(void* rsOriginal, UINT nodeMask, const void* originalBlob, SIZE_T originalLen,
                              const RootSigRewrite& rw, ID3D12RootSignature* gfxAuxRs,
                              ID3D12RootSignature* computeAuxRs) noexcept;

// CreatePipelineState con subobjeto MS.
HRESULT HandleCreateMeshPipelineState(ID3D12Device2* dev, const StreamView& sv,
                                     const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out,
                                     const EmuDeviceOps& ops) noexcept;

// Hito 10 (v0.10.2): separa los subobjetos de un stream con MS en:
//  - baseStream: stream para el fallback real del juego (sin MS/AS/PS/VS/
//    CACHED_PSO/TOPOLOGY; conserva ROOT_SIGNATURE y el resto de estado).
//  - emuBaseStream: estado para el PSO gfx emulado (sin ROOT_SIGNATURE ni
//    shaders/topologia; conserva bit a bit estado POD, incl. FLAGS modernos).
//  - podBaseStream: solo subobjetos POD seguros (IsSafePodGfxSubobject) para
//    gfx_state.bin/pso_cache; podGfxStreamSafe=false si falta alguno o el
//    tamano no es multiplo de 8.
struct MeshStreamParts {
    std::vector<char> baseStream;
    std::vector<char> emuBaseStream;
    std::vector<char> podBaseStream;
    bool podGfxStreamSafe = true;
};
bool SplitMeshPipelineStream(const StreamView& sv, MeshStreamParts& out) noexcept;

// Hito 6.1: consulta O(1) para detectar si un PSO es un stand-in emulado
// (evita contaminar ID3D12PipelineLibrary::StorePipeline).
bool IsEmuPso(void* pso) noexcept;

// Command signatures con DISPATCH_MESH (ExecuteIndirect no ejecuta mesh real).
// Hito 6: guarda la descripcion completa parseada (offsets/tipos/prefijos) y el
// pRootSignature asociado para validar y aplicar argumentos por comando.
void RegisterCommandSignature(void* sig, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* rootSig,
                              bool mesh) noexcept;
bool IsMeshCommandSignature(const void* sig) noexcept;
// Copia el layout parseado (offsets de cada argumento, prefijos, stride,
// simple) y el pRootSignature asociado. false si no es una firma mesh registrada.
bool GetMeshCommandSignatureInfo(const void* sig, CommandSignatureLayout* layout, const void** rootSig) noexcept;

// DispatchMesh real (nunca llama al DispatchMesh original).
// Devuelve true si la variante FAST/FALLBACK se grabo realmente (compute+draw
// emitidos en la command list); false si salio por fail-safe/skip sin dibujar.
bool HandleDispatchMesh(ID3D12GraphicsCommandList6* self, UINT x, UINT y, UINT z, const EmuClOps& ops) noexcept;

// Hito 5B/6: ExecuteIndirect(DISPATCH_MESH) emulado (nunca llama al
// ExecuteIndirect original con la firma mesh). Soporta pCountBuffer GPU-side
// (pre-pass de normalizacion sin bloqueo CPU), ArgumentBufferOffset,
// MaxCommandCount > 64 con loop seguro, y argumentos prefijo root
// constant/CBV/SRV/UAV. Devuelve true si se emularon todos los comandos
// (compute via dispatchSig + draw via drawIndexedSig); false si salto fail-safe.
bool HandleExecuteIndirectMesh(ID3D12GraphicsCommandList6* self, void* sig, UINT maxCount, ID3D12Resource* args,
                               UINT64 argsOff, ID3D12Resource* countBuf, UINT64 countOff,
                               const EmuClOps& ops) noexcept;

// Hotfix v0.10.6 (paridad Rust v0.10.7): aislamiento/restauracion de estado
// Compute/Graphics del host y trazas opt-in MESH_HYBRID_TRACE_ROOTS=1.
// Restauracion del estado del host si la emulacion dejo la etapa dirty.
void RestoreHostComputeStateIfDirty(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;
void RestoreHostGraphicsStateIfDirty(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;
// Preparacion antes de que el host fije una nueva root signature (solo PSO/IB/
// topologia; sin replay de root bindings antiguos).
void PrepareNewComputeRootSignature(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;
void PrepareNewGraphicsRootSignature(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;

// Trazas opt-in de root signature/bindings (coste cero si off: un atomic).
bool TraceRootsEnabled() noexcept;
void TraceRootsEvent(const char* event, const std::string& detail) noexcept;
void TraceClRsEvent(uintptr_t cl, const char* event, bool graphics, uintptr_t rs) noexcept;
void TraceHostRootParam(bool graphics, UINT idx, const char* kind, uintptr_t cl) noexcept;
void TraceRootParam(uintptr_t cl, bool graphics, UINT idx, uint32_t value, const char* kind) noexcept;
void ResetTraceRootsStateForTest() noexcept;

// M1: estado de upload ring por command list + fence por cola.
void OnClReset(void* cl) noexcept;
// Hito 10 (v0.10.1): libera estado asociado a una CL destruida sin enviar
// (misma limpieza segura que Reset: slots topo no enviados + upload ring).
void OnClDestroyed(void* cl) noexcept;
// Hito 8A: flush seguro de dispatches diferidos (Barrier Fusion) sin restaurar
// el estado del juego.
void FlushPendingDispatches(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;
// Hito 7 Fase 1: restaura el estado completo del juego en la CL si quedo sucio
// por un DispatchMesh/ExecuteIndirect(DISPATCH_MESH) emulado previo.
void FlushEmuStateIfActive(ID3D12GraphicsCommandList* cl, const EmuClOps& ops) noexcept;
using PFN_QueueExecuteCommandLists = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT,
                                                               ID3D12CommandList* const*);
void HandleExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists,
                               PFN_QueueExecuteCommandLists orig) noexcept;

}  // namespace mh::emu
