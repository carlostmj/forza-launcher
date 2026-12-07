#pragma once

#include "guest_memory.hpp"
#include "xex2_loader.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace x360 {

struct GuestThread;
class XenonKernel;

struct InsnStepInfo {
    uint32_t pc = 0;
    uint32_t insn = 0;
    uint8_t modified_reg = 0xFF; // Primary modified GPR, or 0xFF if none
    uint64_t old_val = 0;
    uint64_t new_val = 0;
    uint8_t secondary_reg = 0xFF; // Secondary modified GPR (e.g. update-form), or 0xFF
    uint64_t sec_old_val = 0;
    uint64_t sec_new_val = 0;
    uint32_t ea = 0;
    bool has_ea = false;
};

class InsnTraceRing {
public:
    static constexpr size_t kCapacity = 64;

    void push(const InsnStepInfo& step) {
        ring_[write_pos_ % kCapacity] = step;
        ++write_pos_;
        if (count_ < kCapacity) ++count_;
    }

    std::vector<InsnStepInfo> get_last_n(size_t n) const {
        std::vector<InsnStepInfo> out;
        size_t take = (n < count_) ? n : count_;
        out.reserve(take);
        size_t start = write_pos_ - take;
        for (size_t i = 0; i < take; ++i) {
            out.push_back(ring_[(start + i) % kCapacity]);
        }
        return out;
    }

    void clear() {
        write_pos_ = 0;
        count_ = 0;
    }

private:
    std::array<InsnStepInfo, kCapacity> ring_{};
    size_t write_pos_ = 0;
    size_t count_ = 0;
};

enum class ApiConfidence : uint8_t {
    Unknown = 0,
    WeakHypothesis = 1,
    ProbableHypothesis = 2,
    Confirmed = 3
};

struct ApiDiscoveryEntry {
    std::string module;
    uint16_t ordinal = 0;
    std::string name;
    std::string signature;
    ApiConfidence confidence = ApiConfidence::Unknown;
    uint32_t sample_pc = 0;
    uint32_t sample_lr = 0;
    std::array<uint32_t, 8> sample_gpr{}; // r3..r10
    uint32_t sp54 = 0;
    uint32_t sp58 = 0;
    std::string notes;
};

struct ExecTraceEntry {
    uint32_t thread_id = 0;
    uint32_t pc = 0;
    uint32_t lr = 0;
    uint32_t target = 0;
    std::string module_name;
};

class ExecTraceRing {
public:
    static constexpr size_t kCapacity = 256;

    void push(uint32_t tid, uint32_t pc, uint32_t lr, uint32_t target, const std::string& mod);
    std::vector<ExecTraceEntry> snapshot() const;
    void clear();

private:
    std::array<ExecTraceEntry, kCapacity> ring_{};
    size_t write_pos_ = 0;
    size_t count_ = 0;
};

struct GpuDiagnosticEvent {
    std::string type;
    uint32_t pc = 0;
    uint32_t lr = 0;
    uint32_t address = 0;
    uint32_t value = 0;
    uint32_t arg0 = 0;
    uint32_t arg1 = 0;
    uint32_t thread_id = 0;
    uint64_t sequence = 0;
};

class GpuDiagnostics {
public:
    static constexpr size_t kCapacity = 8192;
    void record(const GpuDiagnosticEvent& event);
    std::vector<GpuDiagnosticEvent> snapshot() const;
    void clear();
private:
    std::array<GpuDiagnosticEvent, kCapacity> ring_{};
    size_t write_pos_ = 0;
    size_t count_ = 0;
    uint64_t next_sequence_ = 1;
};

class KnowledgeDb {
public:
    void upsert(const ApiDiscoveryEntry& entry);
    const ApiDiscoveryEntry* find(const std::string& module, uint16_t ordinal) const;
    const std::vector<ApiDiscoveryEntry>& entries() const noexcept { return entries_; }
    bool save_json(const std::string& path_utf8) const;
    bool save_json(const std::string& path_utf8, const ExecTraceRing& trace,
                   const GpuDiagnostics& gpu, const std::vector<std::string>& graphics_imports,
                   const std::vector<GuestThread>& threads) const;

private:
    std::vector<ApiDiscoveryEntry> entries_;
};

/// Safely inspects a guest pointer for a readable ASCII string (returns empty if invalid/non-ASCII).
std::string probe_guest_ascii(const GuestMemory& mem, uint32_t addr, size_t max_len = 64);

/// Safely inspects a guest pointer for an OBJECT_ATTRIBUTES-like struct and extracts its virtual path.
std::string probe_guest_object_attributes(const GuestMemory& mem, uint32_t obj_attr_ptr);

/// Disassembles a single 32-bit PowerPC/Xenon instruction into a human-readable string.
std::string disassemble_ppc_insn(uint32_t pc, uint32_t insn);

/// Disassembles a guest code window [start_pc, start_pc + count * 4).
std::vector<std::string> disassemble_ppc_range(const GuestMemory& mem, uint32_t start_pc, uint32_t count);

/// Analyzes caller flow around LR (preceding calls, return comparisons, and conditional branches).
std::vector<std::string> analyze_caller_flow(const GuestMemory& mem, uint32_t lr);

/// Formats a structured XEX2 + PE section analysis report for a parsed module.
std::string analyze_xex2_module(const std::string& name, const Xex2Parsed& parsed);

/// Comprehensive automatic fault investigation for memory reads, writes, and fetches.
void log_memory_fault_investigation(
    const XenonKernel& kernel,
    const GuestMemory& mem,
    const GuestThread& thread,
    uint32_t fault_pc,
    uint32_t fault_insn,
    uint32_t fault_addr,
    bool is_write,
    const InsnTraceRing& trace_ring
);

} // namespace x360
