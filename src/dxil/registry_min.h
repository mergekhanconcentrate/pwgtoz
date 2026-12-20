// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// src/dxil/registry_min.h — lector mínimo de mesh_registry.bin v1 para
// ConvertDumpDirectory (mesh_dxil sólo puede depender de shared/ y src/dxil/).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mh::dxil::minreg {

struct MinEntry {
    uint64_t mesh_group_id = 0;
    uint64_t layout_hash = 0;
    uint16_t index_size = 4;
    uint16_t uvi_size = 4;
    uint16_t max_verts = 0;
    uint16_t max_prims = 0;
    uint16_t output_topology = 3;
    uint32_t flags = 0;
    uint32_t convert_abi = 0;
};

class MinRegistry {
public:
    bool LoadFile(const std::wstring& path) noexcept;
    bool FindByLayoutHash(uint64_t layout_hash, MinEntry& out) const noexcept;
    bool Loaded() const noexcept { return loaded_; }

private:
    bool loaded_ = false;
    uint32_t index_capacity_ = 0;
    std::vector<uint32_t> slots_;
    std::vector<uint8_t> valid_;
    std::vector<MinEntry> entries_;
};

}  // namespace mh::dxil::minreg
