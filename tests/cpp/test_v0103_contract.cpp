// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Verificacion estatica ABI v0.10.3 (paridad Rust types.rs / vtables.rs):
// structs Enhanced Barriers y slot 80 de ID3D12GraphicsCommandList7::Barrier.
#include <windows.h>
#define CINTERFACE
#include <d3d12.h>
#undef CINTERFACE

#include <cstddef>

static_assert(sizeof(D3D12_GLOBAL_BARRIER) == 16, "D3D12_GLOBAL_BARRIER debe medir 16 bytes");
static_assert(offsetof(D3D12_GLOBAL_BARRIER, AccessAfter) == 12,
              "D3D12_GLOBAL_BARRIER::AccessAfter debe estar en offset 12");

static_assert(sizeof(D3D12_BUFFER_BARRIER) == 40, "D3D12_BUFFER_BARRIER debe medir 40 bytes");
static_assert(offsetof(D3D12_BUFFER_BARRIER, pResource) == 16,
              "D3D12_BUFFER_BARRIER::pResource debe estar en offset 16");
static_assert(offsetof(D3D12_BUFFER_BARRIER, Offset) == 24,
              "D3D12_BUFFER_BARRIER::Offset debe estar en offset 24");
static_assert(offsetof(D3D12_BUFFER_BARRIER, Size) == 32,
              "D3D12_BUFFER_BARRIER::Size debe estar en offset 32");

static_assert(sizeof(D3D12_TEXTURE_BARRIER) == 64, "D3D12_TEXTURE_BARRIER debe medir 64 bytes");
static_assert(offsetof(D3D12_TEXTURE_BARRIER, pResource) == 24,
              "D3D12_TEXTURE_BARRIER::pResource debe estar en offset 24");
static_assert(offsetof(D3D12_TEXTURE_BARRIER, Subresources) == 32,
              "D3D12_TEXTURE_BARRIER::Subresources debe estar en offset 32");
static_assert(offsetof(D3D12_TEXTURE_BARRIER, Flags) == 56,
              "D3D12_TEXTURE_BARRIER::Flags debe estar en offset 56");

static_assert(sizeof(D3D12_BARRIER_GROUP) == 16, "D3D12_BARRIER_GROUP debe medir 16 bytes");
static_assert(offsetof(D3D12_BARRIER_GROUP, pGlobalBarriers) == 8,
              "D3D12_BARRIER_GROUP::pGlobalBarriers debe estar en offset 8");
static_assert(offsetof(D3D12_BARRIER_GROUP, pTextureBarriers) == 8,
              "D3D12_BARRIER_GROUP::pTextureBarriers debe estar en offset 8");
static_assert(offsetof(D3D12_BARRIER_GROUP, pBufferBarriers) == 8,
              "D3D12_BARRIER_GROUP::pBufferBarriers debe estar en offset 8");

static_assert(offsetof(ID3D12GraphicsCommandList7Vtbl, Barrier) / sizeof(void*) == 80,
              "ID3D12GraphicsCommandList7::Barrier debe ser el slot 80");
static_assert(sizeof(ID3D12GraphicsCommandList7Vtbl) == 81 * sizeof(void*),
              "ID3D12GraphicsCommandList7Vtbl debe tener 81 slots");

// Ancla para evitar LNK4221 (TU solo de static_asserts).
extern "C" int mh_v0103_contract_anchor = 0;
