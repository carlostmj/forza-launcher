#include "guest_memory.hpp"

#include <algorithm>
#include <cstring>

namespace x360 {

void GuestMemory::clear() {
    pages_.clear();
}

bool GuestMemory::allocate_range(uint32_t guest_addr, uint32_t size) {
    if (size == 0) {
        return true;
    }
    const uint64_t end = static_cast<uint64_t>(guest_addr) + size;
    if (end > 0x100000000ULL) {
        return false;
    }
    const uint32_t first_page = guest_addr / kPageSize;
    const uint32_t last_page = static_cast<uint32_t>((end - 1) / kPageSize);
    for (uint32_t p = first_page; p <= last_page; ++p) {
        if (pages_.find(p) == pages_.end()) {
            pages_.emplace(p, std::vector<uint8_t>(kPageSize, 0));
        }
    }
    return true;
}

bool GuestMemory::write_bytes(uint32_t guest_addr, const void* src, uint32_t size) {
    if (size == 0) {
        return true;
    }
    if (!src || static_cast<uint64_t>(guest_addr) + size > 0x100000000ULL) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(src);
    uint32_t remaining = size;
    uint32_t addr = guest_addr;
    while (remaining > 0) {
        const uint32_t page_idx = addr / kPageSize;
        const uint32_t page_off = addr % kPageSize;
        const uint32_t chunk = std::min(remaining, kPageSize - page_off);
        auto it = pages_.find(page_idx);
        if (it == pages_.end()) {
            return false;
        }
        std::memcpy(it->second.data() + page_off, bytes, chunk);
        bytes += chunk;
        addr += chunk;
        remaining -= chunk;
    }
    return true;
}

bool GuestMemory::read_bytes(uint32_t guest_addr, void* dst, uint32_t size) const {
    if (size == 0) {
        return true;
    }
    if (!dst || static_cast<uint64_t>(guest_addr) + size > 0x100000000ULL) {
        return false;
    }
    auto* bytes = static_cast<uint8_t*>(dst);
    uint32_t remaining = size;
    uint32_t addr = guest_addr;
    while (remaining > 0) {
        const uint32_t page_idx = addr / kPageSize;
        const uint32_t page_off = addr % kPageSize;
        const uint32_t chunk = std::min(remaining, kPageSize - page_off);
        auto it = pages_.find(page_idx);
        if (it == pages_.end()) {
            return false;
        }
        std::memcpy(bytes, it->second.data() + page_off, chunk);
        bytes += chunk;
        addr += chunk;
        remaining -= chunk;
    }
    return true;
}

bool GuestMemory::write_be32(uint32_t guest_addr, uint32_t value) {
    const uint8_t be[4] = {
        static_cast<uint8_t>((value >> 24) & 0xFF),
        static_cast<uint8_t>((value >> 16) & 0xFF),
        static_cast<uint8_t>((value >> 8) & 0xFF),
        static_cast<uint8_t>(value & 0xFF),
    };
    return write_bytes(guest_addr, be, 4);
}

bool GuestMemory::read_be32(uint32_t guest_addr, uint32_t& out_value) const {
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

} // namespace x360
