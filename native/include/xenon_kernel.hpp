#pragma once

#include "guest_memory.hpp"
#include "xenon_cpu.hpp"
#include "xenon_vfs.hpp"
#include "xex2_loader.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace x360 {

struct GuestThread {
    uint32_t handle = 0;
    uint32_t thread_id = 0;
    XenonCpuState cpu{};
    bool suspended = false;
    bool terminated = false;
    bool waiting = false;
    std::unordered_map<uint32_t, uint32_t> tls_values;
};

class XenonKernel {
public:
    void reset();
    void init_main_thread(GuestMemory& mem, uint32_t entry_point, uint32_t stack_size);
    void resolve_imports(const Xex2Parsed& xex, GuestMemory& mem);

    /// Returns true if handled (CPU should return to LR), false if unimplemented (CPU stops and reports).
    bool handle_thunk(uint8_t lib_index, uint16_t ordinal, GuestThread& thread, GuestMemory& mem, bool& out_yield, std::string& out_detail);

    std::vector<GuestThread>& threads() { return threads_; }
    XenonVfs& vfs() { return vfs_; }
    const XenonVfs& vfs() const { return vfs_; }
    void dump_recent_calls() const;

private:
    struct CallRecord {
        uint32_t tid;
        uint32_t pc;
        uint32_t lr;
        std::string lib;
        uint16_t ordinal;
        uint32_t r3, r4, r5;
    };
    std::vector<CallRecord> recent_calls_;
    std::vector<std::string> lib_names_;
    std::vector<Xex2ResourceEntry> resources_;
    Xex2TlsInfo tls_info_{};
    XenonVfs vfs_;
    uint32_t next_heap_addr_ = 0x40000000U;
    uint32_t next_handle_ = 0x100U;
    uint32_t next_thread_id_ = 2U;
    uint32_t next_tls_slot_ = 0U;
    uint32_t next_dyn_thunk_ = 0U;
    uint8_t xam_lib_idx_ = 1U;
    std::unordered_map<uint32_t, uint32_t> tls_values_;
    std::vector<GuestThread> threads_;
};

} // namespace x360
