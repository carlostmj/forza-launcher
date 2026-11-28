#pragma once

#include "guest_memory.hpp"
#include <cstdint>
#include <string>

namespace x360 {

class XenonKernel;

enum class CpuStopReason : uint32_t {
    BudgetExhausted = 0,
    UnmappedFetch = 1,
    UnmappedMemory = 2,
    UnsupportedInstruction = 3,
    SyscallOrTrap = 4,
    AllThreadsTerminated = 5
};

struct XenonCpuState {
    uint64_t gpr[32]{};
    uint64_t fpr[32]{};
    uint8_t vr[128][16]{};
    uint32_t pc = 0;
    uint64_t lr = 0;
    uint64_t ctr = 0;
    uint32_t cr = 0;
    uint64_t xer = 0;
    uint64_t msr = 0x9030ULL;
    uint32_t vrsave = 0xFFFFFFFFU;
    uint32_t reserve_addr = 0;
    bool has_reserve = false;
};

struct CpuRunResult {
    CpuStopReason stop_reason = CpuStopReason::BudgetExhausted;
    uint64_t steps_executed = 0;
    uint32_t last_pc = 0;
    uint32_t fault_pc = 0;
    uint32_t fault_insn = 0;
    uint32_t fault_addr = 0;
    std::string detail;
};

void init_thread_cpu(XenonCpuState& cpu, GuestMemory& mem, uint32_t entry_point, uint32_t stack_base, uint32_t stack_size, uint32_t pcr_addr, uint32_t thread_id);
CpuRunResult run_xenon_scheduler(XenonKernel& kernel, GuestMemory& mem, uint64_t max_steps);

} // namespace x360
