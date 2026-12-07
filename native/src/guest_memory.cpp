#include "guest_memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace x360 {

void GuestMemory::clear() {
    pages_.clear();
    decommitted_pages_.clear();
    std::fill(page_table_.begin(), page_table_.end(), nullptr);
}

bool GuestMemory::allocate_range(uint32_t guest_addr, uint32_t size, bool zero_new_pages) {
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
        if (page_table_[p] == nullptr) {
            auto cached = decommitted_pages_.find(p);
            if (!zero_new_pages && cached != decommitted_pages_.end()) {
                auto [it, _] = pages_.emplace(p, std::move(cached->second));
                page_table_[p] = it->second.data();
                decommitted_pages_.erase(cached);
            } else {
                auto [it, _] = pages_.emplace(p, std::vector<uint8_t>(kPageSize, 0));
                page_table_[p] = it->second.data();
                decommitted_pages_.erase(p);
            }
        }
    }
    return true;
}

bool GuestMemory::decommit_range(uint32_t guest_addr, uint32_t size, bool preserve_contents) {
    if (size == 0) {
        return true;
    }
    const uint64_t end = static_cast<uint64_t>(guest_addr) + size;
    if (end > 0x100000000ULL) {
        return false;
    }
    const uint32_t first_page = guest_addr / kPageSize;
    const uint32_t last_page = static_cast<uint32_t>((end - 1) / kPageSize);
    for (uint32_t page = first_page; page <= last_page; ++page) {
        page_table_[page] = nullptr;
        auto mapped = pages_.find(page);
        if (mapped != pages_.end()) {
            if (preserve_contents) {
                decommitted_pages_[page] = std::move(mapped->second);
            } else {
                decommitted_pages_.erase(page);
            }
        }
        pages_.erase(page);
    }
    return true;
}

extern thread_local uint32_t g_current_pc;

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
        const uint32_t page_idx = addr >> 12;
        const uint32_t page_off = addr & 0xFFFU;
        const uint32_t chunk = std::min(remaining, kPageSize - page_off);
        uint8_t* page_ptr = page_table_[page_idx];
        if (!page_ptr) {
            return false;
        }
        std::memcpy(page_ptr + page_off, bytes, chunk);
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
        const uint32_t page_idx = addr >> 12;
        const uint32_t page_off = addr & 0xFFFU;
        const uint32_t chunk = std::min(remaining, kPageSize - page_off);
        const uint8_t* page_ptr = page_table_[page_idx];
        if (!page_ptr) {
            return false;
        }
        std::memcpy(bytes, page_ptr + page_off, chunk);
        bytes += chunk;
        addr += chunk;
        remaining -= chunk;
    }
    return true;
}

bool GuestMemory::write_be16(uint32_t guest_addr, uint16_t value) {
    const uint8_t be[2] = {
        static_cast<uint8_t>((value >> 8) & 0xFF),
        static_cast<uint8_t>(value & 0xFF),
    };
    return write_bytes(guest_addr, be, 2);
}

bool GuestMemory::read_be16(uint32_t guest_addr, uint16_t& out_value) const {
    uint8_t be[2] = {0, 0};
    if (!read_bytes(guest_addr, be, 2)) {
        return false;
    }
    out_value = (static_cast<uint16_t>(be[0]) << 8) | static_cast<uint16_t>(be[1]);
    return true;
}

bool GuestMemory::is_mapped(uint32_t guest_addr) const {
    return page_table_[guest_addr >> 12] != nullptr;
}

std::vector<std::pair<uint32_t, uint32_t>> GuestMemory::get_mapped_ranges() const {
    std::vector<uint32_t> page_indices;
    page_indices.reserve(pages_.size());
    for (const auto& [p, _] : pages_) {
        page_indices.push_back(p);
    }
    std::sort(page_indices.begin(), page_indices.end());

    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    if (page_indices.empty()) return ranges;

    uint32_t start_p = page_indices[0];
    uint32_t prev_p = start_p;

    for (size_t i = 1; i < page_indices.size(); ++i) {
        if (page_indices[i] == prev_p + 1) {
            prev_p = page_indices[i];
        } else {
            ranges.emplace_back(start_p * kPageSize, (prev_p + 1) * kPageSize);
            start_p = page_indices[i];
            prev_p = start_p;
        }
    }
    ranges.emplace_back(start_p * kPageSize, (prev_p + 1) * kPageSize);
    return ranges;
}

void GuestMemory::get_nearest_mappings(uint32_t addr, std::string& out_below, std::string& out_above) const {
    auto ranges = get_mapped_ranges();
    out_below = "none";
    out_above = "none";
    char buf[128];
    for (const auto& r : ranges) {
        if (r.second <= addr) {
            std::snprintf(buf, sizeof(buf), "[0x%08X - 0x%08X] (size 0x%X, distance -0x%X)",
                          r.first, r.second, r.second - r.first, addr - r.second);
            out_below = buf;
        } else if (r.first >= addr) {
            if (out_above == "none") {
                std::snprintf(buf, sizeof(buf), "[0x%08X - 0x%08X] (size 0x%X, distance +0x%X)",
                              r.first, r.second, r.second - r.first, r.first - addr);
                out_above = buf;
            }
        }
    }
}

} // namespace x360
