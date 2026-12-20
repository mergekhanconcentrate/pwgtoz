// src/proxy/pso_cache_identity.h — Hito 5B: identidad (adapter_luid +
// driver_version) para validar cache/pso_cache.bin. Header-only; lo consumen
// mesh_warmer.exe y el proxy d3d12.dll. Ambos targets enlazan dxgi.
//
// adapter_luid: LUID del adaptador empaquetado como
//   (uint64)(uint32)LowPart | ((uint64)(uint32)HighPart << 32).
//
// driver_version (campo u64 del fichero, sin cambiar el formato): identidad de
// runtime = UMD version + huella estable del D3D12Core.dll cargado en el
// proceso. Algoritmo determinista (no usa direcciones, ruta ni CWD):
//
//   1) umd_version = (uint64)umd.QuadPart de
//        IDXGIAdapter1::CheckInterfaceSupport(__uuidof(ID3D11Device), &umd)
//      y, si falla, __uuidof(ID3D10Device). Los GUID se declaran localmente
//      para no enlazar d3d11.lib/d3d10.lib. Si ambos fallan, umd_version = 0.
//   2) Si D3D12Core.dll esta cargado en el proceso:
//        HMODULE m = GetModuleHandleW(L"D3D12Core.dll")
//        ruta = GetModuleFileNameW(m)
//        HANDLE f = CreateFileW(ruta, FILE_READ_ATTRIBUTES, ...)
//        GetFileInformationByHandle(f, &info)
//      core_fnv = FNV-1a 64 (offset 0xCBF29CE484222325, prime 0x100000001B3)
//      sobre los 16 bytes little-endian:
//        (u64)file_size = (info.nFileSizeHigh << 32) | info.nFileSizeLow
//        (u64)last_write_time = FILETIME ftLastWriteTime como u64
//      en ese orden (8 bytes LE de file_size y luego 8 bytes LE de mtime).
//   3) Mix64 es el finalizador SplitMix64 (constantes 0x9E3779B97F4A7C15,
//      0xBF58476D1CE4E5B9, 0x94D049BB133111EB; identico a shared/mesh_registry.h):
//        driver_version = Mix64(umd_version ^ Mix64(core_fnv ^ 0x9E3779B97F4A7C15))
//      Si D3D12Core.dll no esta cargado o falla cualquier paso de fichero:
//        driver_version = umd_version (comportamiento previo, sin fallar).
//
// Asi warmer y proxy que usan el MISMO D3D12Core.dll (p.ej. ambos Agility SDK
// 1.618.3) producen la misma identidad; inbox vs Agility difiere y el proxy
// ignora el cache de forma fail-safe sin provocar D3D12_ERROR_DRIVER_VERSION_MISMATCH.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifndef _WINDOWS_
#include <windows.h>
#endif
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace mh::pso_cache {

namespace detail {

// IID_ID3D11Device = {db6f6ddb-ac77-4e88-8253-819df9bbf140}
inline const GUID kIidD3D11Device = {0xdb6f6ddb,
                                     0xac77,
                                     0x4e88,
                                     {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
// IID_ID3D10Device = {9b7e4c0f-342c-4106-a19f-4f2704f689f0}
inline const GUID kIidD3D10Device = {0x9b7e4c0f,
                                     0x342c,
                                     0x4106,
                                     {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};

// Finalizador SplitMix64 (mismas constantes que mh::registry::Mix64).
inline uint64_t Mix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// FNV-1a 64 sobre dos u64 volcados en little-endian (16 bytes).
inline uint64_t Fnv1a64Le16(uint64_t a, uint64_t b) noexcept {
    constexpr uint64_t kOffset = 0xCBF29CE484222325ull;
    constexpr uint64_t kPrime = 0x00000100000001B3ull;
    uint64_t h = kOffset;
    for (int i = 0; i < 8; ++i) {
        h ^= (a >> (8 * i)) & 0xFFull;
        h *= kPrime;
    }
    for (int i = 0; i < 8; ++i) {
        h ^= (b >> (8 * i)) & 0xFFull;
        h *= kPrime;
    }
    return h;
}

// Mezcla determinista de la UMD version con la huella FNV del D3D12Core.dll.
inline uint64_t MixIdentityWithCore(uint64_t umd_version, uint64_t core_fnv) noexcept {
    return Mix64(umd_version ^ Mix64(core_fnv ^ 0x9E3779B97F4A7C15ull));
}

// Huella FNV-1a 64 de (file_size, ftLastWriteTime) del D3D12Core.dll cargado.
// Devuelve false si el modulo no esta cargado o falla la consulta.
inline bool CoreModuleFingerprint(uint64_t& out_fnv) noexcept {
    out_fnv = 0;
    try {
        HMODULE mod = GetModuleHandleW(L"D3D12Core.dll");
        if (!mod) return false;
        std::wstring path;
        std::vector<wchar_t> buf;
        for (size_t cap = 1024; cap <= 32768; cap *= 2) {
            buf.resize(cap);
            const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(cap));
            if (n == 0) return false;
            if (n < cap - 1 || cap >= 32768) {
                path.assign(buf.data(), static_cast<size_t>(n));
                break;
            }
        }
        if (path.empty()) return false;

        HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION info{};
        const BOOL ok = GetFileInformationByHandle(h, &info);
        CloseHandle(h);
        if (!ok) return false;

        const uint64_t size =
            (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
        const uint64_t mtime = (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                               static_cast<uint64_t>(info.ftLastWriteTime.dwLowDateTime);
        out_fnv = Fnv1a64Le16(size, mtime);
        return true;
    } catch (...) {
        out_fnv = 0;
        return false;
    }
}

}  // namespace detail

// Devuelve true si se pudo obtener adapter_luid (identidad basica valida).
// driver_version puede quedar a 0 si el driver no expone CheckInterfaceSupport
// y no hay D3D12Core.dll cargado. Nunca lanza.
inline bool QueryPsoCacheIdentity(ID3D12Device* dev, uint64_t& adapter_luid, uint64_t& driver_version,
                                  std::string* err = nullptr) {
    adapter_luid = 0;
    driver_version = 0;
    if (err) {
        try {
            err->clear();
        } catch (...) {
        }
    }
    try {
        if (!dev) {
            if (err) *err = "null device";
            return false;
        }
        const LUID luid = dev->GetAdapterLuid();
        adapter_luid = static_cast<uint64_t>(static_cast<uint32_t>(luid.LowPart)) |
                       (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32);

        using Microsoft::WRL::ComPtr;
        uint64_t umd_version = 0;
        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) {
            factory.Reset();
            hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        }
        if (FAILED(hr) || !factory) {
            // Sin factory no se puede consultar la version UMD; no es fatal.
            if (err) *err = "CreateDXGIFactory failed; UMD version unavailable";
        } else {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
            if (FAILED(hr) || !adapter) {
                if (err) *err = "EnumAdapterByLuid failed; UMD version unavailable";
            } else {
                LARGE_INTEGER umd{};
                hr = adapter->CheckInterfaceSupport(detail::kIidD3D11Device, &umd);
                if (FAILED(hr)) {
                    umd.QuadPart = 0;
                    hr = adapter->CheckInterfaceSupport(detail::kIidD3D10Device, &umd);
                }
                if (SUCCEEDED(hr)) {
                    umd_version = static_cast<uint64_t>(umd.QuadPart);
                }
            }
        }

        uint64_t core_fnv = 0;
        if (detail::CoreModuleFingerprint(core_fnv)) {
            driver_version = detail::MixIdentityWithCore(umd_version, core_fnv);
        } else {
            driver_version = umd_version;
        }
        return true;
    } catch (...) {
        adapter_luid = 0;
        driver_version = 0;
        if (err) {
            try {
                *err = "exception";
            } catch (...) {
            }
        }
        return false;
    }
}

}  // namespace mh::pso_cache
