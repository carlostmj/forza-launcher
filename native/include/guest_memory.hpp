#pragma once

#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace x360 {

/// Sparse 4 GiB Xbox 360 guest memory backed by 4 KiB guest pages.
class GuestMemory {
public:
    static constexpr uint32_t kPageSize = 0x1000; // Xbox virtual-memory page size
    static constexpr uint32_t kNumPages = 1048576; // 4 GiB / 4 KiB

    GuestMemory() : page_table_(kNumPages, nullptr) {}

    void clear();
    bool allocate_range(uint32_t guest_addr, uint32_t size, bool zero_new_pages = true);
    bool decommit_range(uint32_t guest_addr, uint32_t size, bool preserve_contents = false);
    bool write_bytes(uint32_t guest_addr, const void* src, uint32_t size);
    bool read_bytes(uint32_t guest_addr, void* dst, uint32_t size) const;

    bool write_be16(uint32_t guest_addr, uint16_t value);
    bool read_be16(uint32_t guest_addr, uint16_t& out_value) const;
    inline bool write_be32(uint32_t guest_addr, uint32_t value) {
        if ((guest_addr & 0xFFFU) <= 0xFFCU) {
            uint8_t* p = page_table_[guest_addr >> 12];
            if (!p) return false;
            const uint32_t be = __builtin_bswap32(value);
            std::memcpy(p + (guest_addr & 0xFFFU), &be, 4);
            return true;
        }
        const uint8_t be[4] = {
            static_cast<uint8_t>((value >> 24) & 0xFF),
            static_cast<uint8_t>((value >> 16) & 0xFF),
            static_cast<uint8_t>((value >> 8) & 0xFF),
            static_cast<uint8_t>(value & 0xFF),
        };
        return write_bytes(guest_addr, be, 4);
    }
    inline bool read_be32(uint32_t guest_addr, uint32_t& out_value) const {
        if ((guest_addr & 0xFFFU) <= 0xFFCU) {
            const uint8_t* p = page_table_[guest_addr >> 12];
            if (!p) return false;
            uint32_t raw = 0;
            std::memcpy(&raw, p + (guest_addr & 0xFFFU), 4);
            out_value = __builtin_bswap32(raw);
            return true;
        }
        uint8_t be[4]{};
        if (!read_bytes(guest_addr, be, 4)) {
            return false;
        }
        out_value = (static_cast<uint32_t>(be[0]) << 24) |
                    (static_cast<uint32_t>(be[1]) << 16) |
                    (static_cast<uint32_t>(be[2]) << 8) |
                    static_cast<uint32_t>(be[3]);
        return true;
    }
    const uint8_t* get_page_ptr(uint32_t page_idx) const noexcept { return page_table_[page_idx]; }
    uint8_t* const* page_table_data() const noexcept { return page_table_.data(); }

    size_t mapped_page_count() const noexcept { return pages_.size(); }
    bool is_mapped(uint32_t guest_addr) const;
    std::vector<std::pair<uint32_t, uint32_t>> get_mapped_ranges() const;
    void get_nearest_mappings(uint32_t addr, std::string& out_below, std::string& out_above) const;

private:
    std::vector<uint8_t*> page_table_;
    std::unordered_map<uint32_t, std::vector<uint8_t>> pages_;
    std::unordered_map<uint32_t, std::vector<uint8_t>> decommitted_pages_;
};

} // namespace x360
