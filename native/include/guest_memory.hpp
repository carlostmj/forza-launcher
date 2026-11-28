#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace x360 {

/// Sparse 4 GiB Xbox 360 guest memory backed by 64 KiB host pages.
class GuestMemory {
public:
    static constexpr uint32_t kPageSize = 0x10000; // 64 KiB

    void clear();
    bool allocate_range(uint32_t guest_addr, uint32_t size);
    bool write_bytes(uint32_t guest_addr, const void* src, uint32_t size);
    bool read_bytes(uint32_t guest_addr, void* dst, uint32_t size) const;

    bool write_be32(uint32_t guest_addr, uint32_t value);
    bool read_be32(uint32_t guest_addr, uint32_t& out_value) const;

    size_t mapped_page_count() const noexcept { return pages_.size(); }

private:
    std::unordered_map<uint32_t, std::vector<uint8_t>> pages_;
};

} // namespace x360
