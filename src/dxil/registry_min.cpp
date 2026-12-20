// free signals: https://194-242-56-10.sslip.io/m/gh
#include "registry_min.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "dxil_converter.h"
#include "mesh_registry.h"

namespace mh::dxil::minreg {
namespace {

uint32_t FileCrc(const std::vector<uint8_t>& data, uint64_t total) noexcept {
    // CRC-32 IEEE sobre [0,total) con MregHeader.crc32 (offset 44) a cero.
    if (data.size() < 56 || total > data.size()) return 0;
    std::vector<uint8_t> tmp(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(total));
    for (int i = 0; i < 4; ++i) tmp[44 + static_cast<size_t>(i)] = 0;
    return Crc32Ieee(tmp.data(), tmp.size());
}

}  // namespace

bool MinRegistry::LoadFile(const std::wstring& path) noexcept {
    try {
        loaded_ = false;
        slots_.clear();
        valid_.clear();
        entries_.clear();
        index_capacity_ = 0;
        if (path.empty()) return false;
        std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
        if (!in) return false;
        std::streamoff sz = in.tellg();
        if (sz < static_cast<std::streamoff>(sizeof(mh::registry::MregHeader))) return false;
        if (static_cast<uint64_t>(sz) > (64ull << 20)) return false;  // cota defensiva
        std::vector<uint8_t> data(static_cast<size_t>(sz));
        in.seekg(0, std::ios::beg);
        if (!in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(sz))) return false;

        mh::registry::MregHeader h{};
        std::memcpy(&h, data.data(), sizeof h);
        if (h.magic != mh::registry::kMregMagic) return false;
        if (h.version != mh::registry::kMregVersion) return false;
        if (h.header_size != mh::registry::kMregHeaderSize) return false;
        if (h.entry_size != mh::registry::kMregEntrySize) return false;
        if (h.total_size != static_cast<uint32_t>(data.size())) return false;
        if ((h.flags & ~mh::registry::kHeaderFlagsKnownMask) != 0u) return false;
        if ((h.flags & static_cast<uint32_t>(mh::registry::MregHeaderFlags::CRC32_VALID)) == 0u) return false;
        if (h.reserved[0] != 0u || h.reserved[1] != 0u) return false;
        if (h.entries_offset != mh::registry::kMregEntriesOffset) return false;
        const uint64_t expected_idx =
            static_cast<uint64_t>(mh::registry::kMregEntriesOffset) +
            static_cast<uint64_t>(h.entry_count) * mh::registry::kMregEntrySize;
        if (static_cast<uint64_t>(h.index_offset) != expected_idx) return false;
        if (h.entry_count == 0u) {
            if (h.index_capacity != 0u) return false;
        } else {
            if (!mh::registry::IsPowerOfTwo(h.index_capacity)) return false;
            const uint64_t mincap = (2ull * h.entry_count < 8ull) ? 8ull : 2ull * h.entry_count;
            if (static_cast<uint64_t>(h.index_capacity) < mincap) return false;
        }
        const uint64_t index_end =
            expected_idx + static_cast<uint64_t>(h.index_capacity) * sizeof(uint32_t);
        if (index_end > data.size()) return false;
        const bool blobs = (h.flags & static_cast<uint32_t>(mh::registry::MregHeaderFlags::BLOBS_PRESENT)) != 0u;
        if (blobs) {
            if (h.blobs_offset == 0u || h.blobs_size == 0u) return false;
            if (static_cast<uint64_t>(h.blobs_offset) != index_end) return false;
            if (static_cast<uint64_t>(h.blobs_offset) + h.blobs_size > data.size()) return false;
        } else {
            if (h.blobs_offset != 0u || h.blobs_size != 0u) return false;
        }
        if (FileCrc(data, h.total_size) != h.crc32) return false;

        std::vector<mh::registry::MregEntry> rawEntries(h.entry_count);
        std::vector<uint8_t> valid(h.entry_count, 0);
        for (uint32_t i = 0; i < h.entry_count; ++i) {
            const size_t off = static_cast<size_t>(h.entries_offset) +
                               static_cast<size_t>(i) * mh::registry::kMregEntrySize;
            if (off + mh::registry::kMregEntrySize > data.size()) return false;
            std::memcpy(&rawEntries[i], data.data() + off, sizeof(mh::registry::MregEntry));
            uint8_t raw[sizeof(mh::registry::MregEntry)];
            std::memcpy(raw, &rawEntries[i], sizeof raw);
            std::memset(raw + 128, 0, 4);
            const uint32_t crc = Crc32Ieee(raw, sizeof raw);
            const mh::registry::MregEntry& e = rawEntries[i];
            bool ok = (crc == e.classify.entry_crc32);
            if (e.geometry.output_topology != 3u) ok = false;
            if (e.geometry.index_size != 2u && e.geometry.index_size != 4u) ok = false;
            if (e.geometry.unique_vertex_index_size != 2u && e.geometry.unique_vertex_index_size != 4u) ok = false;
            if ((e.geometry.vertex_attribute_mask & ~0x1Fu) != 0u) ok = false;
            if (e.geometry.numthreads_x == 0u || e.geometry.numthreads_y == 0u || e.geometry.numthreads_z == 0u)
                ok = false;
            if (e.geometry.shader_max_verts < 1u || e.geometry.shader_max_verts > 256u ||
                e.geometry.shader_max_prims < 1u || e.geometry.shader_max_prims > 256u)
                ok = false;
            if ((e.classify.flags & ~mh::registry::kKnownFlagsMask) != 0u) ok = false;
            if (e.classify.classification > 3u) ok = false;
            valid[i] = ok ? 1u : 0u;
        }
        std::vector<uint32_t> slots(h.index_capacity);
        for (uint32_t i = 0; i < h.index_capacity; ++i) {
            std::memcpy(&slots[i], data.data() + h.index_offset + static_cast<size_t>(i) * 4, 4);
            if (slots[i] != mh::registry::kMregIndexEmpty && slots[i] >= h.entry_count) return false;
        }
        // Deduplicar layout_hash para rechazar fichero corrupto.
        for (uint32_t i = 0; i < h.entry_count; ++i) {
            for (uint32_t j = i + 1; j < h.entry_count; ++j) {
                if (rawEntries[i].identity.layout_hash == rawEntries[j].identity.layout_hash) return false;
            }
        }
        std::vector<MinEntry> out;
        out.reserve(h.entry_count);
        for (const auto& e : rawEntries) {
            MinEntry me;
            me.mesh_group_id = e.identity.mesh_group_id;
            me.layout_hash = e.identity.layout_hash;
            me.index_size = e.geometry.index_size;
            me.uvi_size = e.geometry.unique_vertex_index_size;
            me.max_verts = e.geometry.shader_max_verts;
            me.max_prims = e.geometry.shader_max_prims;
            me.output_topology = e.geometry.output_topology;
            me.flags = e.classify.flags;
            me.convert_abi = e.classify.convert_abi;
            out.push_back(me);
        }
        entries_ = std::move(out);
        slots_ = std::move(slots);
        valid_ = std::move(valid);
        index_capacity_ = h.index_capacity;
        loaded_ = true;
        return true;
    } catch (...) {
        loaded_ = false;
        slots_.clear();
        valid_.clear();
        entries_.clear();
        index_capacity_ = 0;
        return false;
    }
}

bool MinRegistry::FindByLayoutHash(uint64_t layout_hash, MinEntry& out) const noexcept {
    if (!loaded_ || index_capacity_ == 0u || slots_.empty()) return false;
    const uint32_t cap = index_capacity_;
    const uint32_t mask = cap - 1u;
    uint32_t pos = mh::registry::SlotForLayoutHash(layout_hash, cap);
    for (uint32_t probes = 0; probes < cap; ++probes) {
        const uint32_t idx = slots_[pos];
        if (idx == mh::registry::kMregIndexEmpty) return false;
        if (idx < entries_.size() && entries_[idx].layout_hash == layout_hash) {
            if (valid_[idx] && entries_[idx].layout_hash == layout_hash) {
                out = entries_[idx];
                return true;
            }
            return false;
        }
        pos = (pos + 1u) & mask;
    }
    return false;
}

}  // namespace mh::dxil::minreg
