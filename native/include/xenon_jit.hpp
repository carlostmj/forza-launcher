#pragma once

#include "guest_memory.hpp"
#include "xenon_cpu.hpp"

#include <cstdint>
#include <vector>

namespace x360 {

class XenonKernel;

// Compiled native x86-64 basic-block function.
// Returns (uint64_t(steps_executed) << 32) | next_pc.
using JitBlockFn = uint64_t (*)(XenonCpuState* cpu, uint8_t* const* page_table);

class XenonJit {
public:
    XenonJit();
    ~XenonJit();

    XenonJit(const XenonJit&) = delete;
    XenonJit& operator=(const XenonJit&) = delete;

    void clear();

    // Fast O(1) lookup; compiles a block once `pc` reaches the hot threshold.
    JitBlockFn get_or_compile(uint32_t pc, const GuestMemory& mem, const XenonKernel& kernel);

    inline JitBlockFn lookup_fast(uint32_t pc) const noexcept {
        JitPage* page = pages_[pc >> 12];
        return page ? page->fns[(pc >> 2) & 0x3FFU] : nullptr;
    }

    uint64_t compiled_block_count() const noexcept { return compiled_blocks_; }

private:
    static constexpr uint32_t kNumPages = GuestMemory::kNumPages;
    static constexpr uint32_t kInsnsPerPage = GuestMemory::kPageSize / 4U;
    static constexpr uint16_t kHotThreshold = 4U;
    static constexpr uint16_t kUncompilable = 0xFFFFU;

    struct JitPage {
        JitBlockFn fns[kInsnsPerPage]{};
        uint16_t hot[kInsnsPerPage]{};
    };

    JitBlockFn compile_block(uint32_t start_pc, const GuestMemory& mem, const XenonKernel& kernel);
    uint8_t* alloc_code_mem(size_t size);

    std::vector<JitPage*> pages_;
    struct CodeChunk {
        uint8_t* base = nullptr;
        size_t capacity = 0;
        size_t used = 0;
    };
    std::vector<CodeChunk> chunks_;
    uint64_t compiled_blocks_ = 0;
    bool has_ssse3_ = false;
};

} // namespace x360
