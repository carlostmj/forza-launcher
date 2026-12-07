#include "xenon_cpu.hpp"
#include "xenon_jit.hpp"
#include "xenon_kernel.hpp"
#include "xenon_re_lab.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unordered_map>

namespace x360 {
namespace {

inline int64_t sext16(uint32_t v) {
    return static_cast<int64_t>(static_cast<int16_t>(v & 0xFFFFU));
}

inline int64_t sext26(uint32_t v) {
    uint32_t x = v & 0x03FFFFFFU;
    if (x & 0x02000000U) x |= 0xFC000000U;
    return static_cast<int64_t>(static_cast<int32_t>(x));
}

inline uint32_t rotl32(uint32_t x, uint32_t n) {
    n &= 31U;
    return n == 0 ? x : ((x << n) | (x >> (32 - n)));
}

inline uint32_t ppc_mask32(uint32_t mb, uint32_t me) {
    // PPC mask bit numbering starts at the most significant bit.
    uint32_t mask = 0;
    for (uint32_t bit = 0; bit < 32; ++bit) {
        const bool selected = (mb <= me) ? (bit >= mb && bit <= me)
                                         : (bit >= mb || bit <= me);
        if (selected) mask |= 1U << (31U - bit);
    }
    return mask;
}

inline void set_cr_field_signed(uint32_t& cr, uint32_t field, int64_t a, int64_t b) {
    uint32_t bits = (a < b) ? 8U : (a > b) ? 4U : 2U;
    uint32_t shift = (7 - field) * 4;
    cr = (cr & ~(0xFU << shift)) | (bits << shift);
}

inline void set_cr_field_unsigned(uint32_t& cr, uint32_t field, uint64_t a, uint64_t b) {
    uint32_t bits = (a < b) ? 8U : (a > b) ? 4U : 2U;
    uint32_t shift = (7 - field) * 4;
    cr = (cr & ~(0xFU << shift)) | (bits << shift);
}

inline void update_cr0(uint32_t& cr, int64_t val) {
    // Xbox 360 user-mode runs with MSR.SF=0 (32-bit CR0 comparison on low 32 bits)
    set_cr_field_signed(cr, 0, static_cast<int32_t>(val), 0);
}

bool eval_bo_bi(uint32_t bo, uint32_t bi, uint32_t cr, uint64_t& ctr) {
    if ((bo & 0x04) == 0) {
        --ctr;
        const uint32_t ctr32 = static_cast<uint32_t>(ctr);
        bool ctr_ok = ((bo & 0x02) != 0) ? (ctr32 == 0U) : (ctr32 != 0U);
        if (!ctr_ok) return false;
    }
    if ((bo & 0x10) == 0) {
        bool cr_bit = ((cr >> (31 - bi)) & 1U) != 0;
        bool want = ((bo & 0x08) != 0);
        if (cr_bit != want) return false;
    }
    return true;
}

} // namespace

void init_thread_cpu(XenonCpuState& cpu, GuestMemory& mem, uint32_t entry_point, uint32_t stack_base, uint32_t stack_size, uint32_t pcr_addr, uint32_t thread_id) {
    cpu = {};
    const uint32_t sz = stack_size != 0 ? stack_size : 0x10000U;
    mem.allocate_range(stack_base, sz);
    const uint32_t teb_addr = pcr_addr + 0x200U;
    mem.allocate_range(pcr_addr, 0x1000U);
    mem.write_be32(pcr_addr + 0x100U, teb_addr);
    mem.write_be32(teb_addr + 0x14CU, thread_id);

    cpu.gpr[1] = stack_base + sz - 0x100U;
    cpu.gpr[2] = 0x20000000ULL;
    cpu.gpr[13] = pcr_addr;
    cpu.vrsave = 0xFFFFFFFFU;
    cpu.pc = entry_point;
}

thread_local uint32_t g_current_pc = 0;

CpuRunResult run_xenon_scheduler(XenonKernel& kernel, GuestMemory& mem, uint64_t max_steps) {
    CpuRunResult res{};
    char msg[512];
    size_t cur_thread_idx = 0;
    uint32_t slice = 0;
    uint32_t trace_pc[128]{};
    uint32_t trace_insn[128]{};
    uint64_t trace_pos = 0;
    InsnTraceRing insn_trace_ring;
    XenonJit jit;
    uint8_t* const* pt_data = mem.page_table_data();
    uint32_t cached_pc_page_idx = 0xFFFFFFFFU;
    const uint8_t* cached_pc_page_ptr = nullptr;

    for (uint64_t step = 0; step < max_steps; ++step) {
        auto& threads = kernel.threads();
        if (threads.empty()) {
            res.stop_reason = CpuStopReason::AllThreadsTerminated;
            res.detail = "No threads registered.";
            return res;
        }

        if (slice == 0 || threads[cur_thread_idx].waiting || threads[cur_thread_idx].terminated) {
            // Wake up any threads waiting on a terminated thread, signaled event, or positive semaphore
            auto& events = kernel.events();
            auto& semaphores = kernel.semaphores();
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            for (auto& wt : threads) {
                if (wt.waiting && wt.wait_deadline_ns != 0ULL && now_ns >= wt.wait_deadline_ns) {
                    const bool is_delay = (wt.wait_handle == 0 && wt.wait_handles.empty() &&
                                           !wt.waiting_critical_section && !wt.waiting_guest_objects);
                    wt.waiting = false;
                    wt.wait_deadline_ns = 0;
                    wt.wait_handle = 0;
                    wt.wait_handles.clear();
                    wt.waiting_critical_section = false;
                    wt.waiting_guest_objects = false;
                    wt.cpu.gpr[3] = is_delay ? 0U : 0x00000102U; // STATUS_SUCCESS or STATUS_TIMEOUT
                    continue;
                }
                if (wt.waiting && wt.wait_handle != 0) {
                    bool woke = false;
                    if (!wt.wait_handles.empty()) {
                        const auto is_signaled = [&](uint32_t handle) {
                            if (wt.waiting_guest_objects) {
                                uint8_t hdr[8]{};
                                if (!mem.read_bytes(handle, hdr, sizeof(hdr))) return false;
                                const uint32_t signal_state =
                                    (static_cast<uint32_t>(hdr[4]) << 24) |
                                    (static_cast<uint32_t>(hdr[5]) << 16) |
                                    (static_cast<uint32_t>(hdr[6]) << 8) |
                                    static_cast<uint32_t>(hdr[7]);
                                return static_cast<int32_t>(signal_state) > 0;
                            }
                            for (const auto& target : threads)
                                if (target.handle == handle && target.terminated) return true;
                            for (const auto& ev : events)
                                if (ev.handle == handle && ev.signaled) return true;
                            for (const auto& sem : semaphores)
                                if (sem.handle == handle && sem.count > 0) return true;
                            return false;
                        };
                        size_t signaled_index = wt.wait_handles.size();
                        if (wt.wait_type == 1U) {
                            for (size_t i = 0; i < wt.wait_handles.size(); ++i) {
                                if (is_signaled(wt.wait_handles[i])) { signaled_index = i; break; }
                            }
                            woke = signaled_index < wt.wait_handles.size();
                        } else {
                            woke = std::all_of(wt.wait_handles.begin(), wt.wait_handles.end(), is_signaled);
                        }
                        if (woke) {
                            const size_t first = wt.wait_type == 1U ? signaled_index : 0U;
                            const size_t last = wt.wait_type == 1U ? signaled_index + 1U : wt.wait_handles.size();
                            for (size_t i = first; i < last; ++i) {
                                const uint32_t handle = wt.wait_handles[i];
                                if (wt.waiting_guest_objects) {
                                    uint8_t hdr[8]{};
                                    if (mem.read_bytes(handle, hdr, sizeof(hdr)) &&
                                        (hdr[0] == 1U || hdr[0] == 5U)) {
                                        uint32_t signal_state =
                                            (static_cast<uint32_t>(hdr[4]) << 24) |
                                            (static_cast<uint32_t>(hdr[5]) << 16) |
                                            (static_cast<uint32_t>(hdr[6]) << 8) |
                                            static_cast<uint32_t>(hdr[7]);
                                        if (signal_state > 0) mem.write_be32(handle + 4U, signal_state - 1U);
                                    }
                                    continue;
                                }
                                for (auto& ev : events) {
                                    if (ev.handle == handle && !ev.manual_reset) ev.signaled = false;
                                }
                                for (auto& sem : semaphores) {
                                    if (sem.handle == handle && sem.count > 0) --sem.count;
                                }
                            }
                            wt.cpu.gpr[3] = wt.wait_type == 1U ? static_cast<uint32_t>(signaled_index) : 0U;
                        }
                        // Multi-object waits must check every handle; the legacy
                        // single-handle path below would otherwise wake too early
                        // for WaitAll or miss a signaled non-first handle for WaitAny.
                        if (woke) {
                            wt.waiting = false;
                            wt.wait_handle = 0;
                            wt.wait_handles.clear();
                            wt.waiting_critical_section = false;
                            wt.waiting_guest_objects = false;
                        }
                        continue;
                    }
                    if (wt.waiting_critical_section) {
                        uint32_t owner = 0;
                        if (mem.read_be32(wt.wait_handle + 0x18U, owner) && owner == 0) {
                            mem.write_be32(wt.wait_handle + 0x18U, wt.thread_id);
                            mem.write_be32(wt.wait_handle + 0x14U, 1U);
                            mem.write_be32(wt.wait_handle + 0x10U, 0U);
                            wt.waiting = false;
                            wt.wait_handle = 0;
                            wt.wait_handles.clear();
                            wt.waiting_critical_section = false;
                            wt.cpu.gpr[3] = 0;
                        }
                        continue;
                    }
                    for (const auto& target : threads) {
                        if (woke) break;
                        if (target.handle == wt.wait_handle && target.terminated) {
                            wt.waiting = false;
                            wt.wait_handle = 0;
                            wt.wait_handles.clear();
                            wt.cpu.gpr[3] = 0; // STATUS_WAIT_0
                            woke = true;
                            break;
                        }
                    }
                    if (!woke) {
                        for (auto& ev : events) {
                            if (ev.handle == wt.wait_handle && ev.signaled) {
                                if (!ev.manual_reset) ev.signaled = false;
                                wt.waiting = false;
                                wt.wait_handle = 0;
                                wt.wait_handles.clear();
                                wt.cpu.gpr[3] = 0; // STATUS_WAIT_0
                                woke = true;
                                break;
                            }
                        }
                    }
                    if (!woke) {
                        for (auto& sem : semaphores) {
                            if (sem.handle == wt.wait_handle && sem.count > 0) {
                                --sem.count;
                                wt.waiting = false;
                                wt.wait_handle = 0;
                                wt.wait_handles.clear();
                                wt.cpu.gpr[3] = 0; // STATUS_WAIT_0
                                woke = true;
                                break;
                            }
                        }
                    }
                    // Kernel dispatcher objects may live in ordinary guest heap
                    // memory (for example 0x601603CC), not only in the high system
                    // address range. GuestMemory::read_bytes safely rejects bad
                    // pointers, so probe the object without an address threshold.
                    if (!woke) {
                        uint8_t hdr[8]{};
                        if (mem.read_bytes(wt.wait_handle, hdr, 8)) {
                            int32_t sig = static_cast<int32_t>(
                                (static_cast<uint32_t>(hdr[4]) << 24) |
                                (static_cast<uint32_t>(hdr[5]) << 16) |
                                (static_cast<uint32_t>(hdr[6]) << 8)  |
                                static_cast<uint32_t>(hdr[7]));
                            if (sig > 0) {
                                if (hdr[0] == 1 || hdr[0] == 5) {
                                    mem.write_be32(wt.wait_handle + 4U, static_cast<uint32_t>(sig - 1));
                                }
                                wt.waiting = false;
                                wt.wait_handle = 0;
                                wt.wait_handles.clear();
                                wt.cpu.gpr[3] = 0; // STATUS_WAIT_0
                            }
                        }
                    }
                    if (woke) wt.waiting_critical_section = false;
                }
            }

            // Find next runnable thread
            bool found = false;
            for (size_t attempt = 0; attempt < threads.size(); ++attempt) {
                size_t idx = (cur_thread_idx + attempt) % threads.size();
                if (!threads[idx].terminated && !threads[idx].suspended && !threads[idx].waiting) {
                    cur_thread_idx = idx;
                    found = true;
                    break;
                }
            }
            if (!found) {
                uint64_t min_deadline = UINT64_MAX;
                for (const auto& wt : threads) {
                    if (wt.waiting && wt.wait_deadline_ns != 0ULL && wt.wait_deadline_ns < min_deadline) {
                        min_deadline = wt.wait_deadline_ns;
                    }
                }
                if (min_deadline != UINT64_MAX) {
                    const uint64_t cur_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    if (min_deadline > cur_ns) {
                        std::this_thread::sleep_for(std::chrono::nanoseconds(
                            std::min<uint64_t>(min_deadline - cur_ns, 50000000ULL)));
                    }
                    const uint64_t wake_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    for (size_t idx = 0; idx < threads.size(); ++idx) {
                        auto& wt = threads[idx];
                        if (wt.waiting && wt.wait_deadline_ns != 0ULL && wake_ns >= wt.wait_deadline_ns) {
                            const bool is_delay = (wt.wait_handle == 0 && wt.wait_handles.empty() &&
                                                   !wt.waiting_critical_section && !wt.waiting_guest_objects);
                            wt.waiting = false;
                            wt.wait_deadline_ns = 0;
                            wt.wait_handle = 0;
                            wt.wait_handles.clear();
                            wt.waiting_critical_section = false;
                            wt.waiting_guest_objects = false;
                            wt.cpu.gpr[3] = is_delay ? 0U : 0x00000102U;
                            if (!found && !wt.terminated && !wt.suspended) {
                                cur_thread_idx = idx;
                                found = true;
                            }
                        }
                    }
                }
            }
            if (!found) {
                for (const auto& t : kernel.threads()) {
                    std::fprintf(stderr, "[SCHED END] T%u handle=0x%X PC=0x%08X LR=0x%08X susp=%d term=%d wait=%d wait_h=0x%X\n",
                                 t.thread_id, t.handle, t.cpu.pc, static_cast<uint32_t>(t.cpu.lr),
                                 t.suspended ? 1 : 0, t.terminated ? 1 : 0, t.waiting ? 1 : 0, t.wait_handle);
                }
                res.stop_reason = CpuStopReason::AllThreadsTerminated;
                res.steps_executed = step;
                res.detail = "All threads terminated or suspended/waiting.";
                return res;
            }
        }

        GuestThread& active_thread = threads[cur_thread_idx];
        XenonCpuState& cpu = active_thread.cpu;
        bool yield_now = false;
        static int hb_stage = 0;
        if (slice == 0) {
            static uint32_t slice_tick = 0;
            ++slice_tick;
            if ((slice_tick & 0xFU) == 0U) kernel.tick_xma_contexts(mem);
            if ((slice_tick & 0x3FU) == 0U) kernel.tick_audio_callbacks(mem);
            if ((slice_tick & 0x3FFU) == 0U) {
                static uint32_t prev_11152 = 0;
                static int chg_logs = 0;
                uint32_t dev_ptr_loc = 0, dev = 0;
                if (mem.read_be32(0x82000BA8U, dev_ptr_loc) && dev_ptr_loc > 0x30000000U) {
                    mem.read_be32(dev_ptr_loc, dev);
                }
                if (dev > 0x30000000U && dev < 0x80000000U) {
                    uint32_t f11152 = 0;
                    mem.read_be32(dev + 11152U, f11152);
                    if (f11152 != prev_11152 && chg_logs < 30) {
                        ++chg_logs;
                        uint32_t p13760 = 0, p13772 = 0;
                        mem.read_be32(dev + 13760U, p13760);
                        mem.read_be32(dev + 13772U, p13772);
                        std::fprintf(stderr, "[11152-DEV] %u -> %u dev=0x%08X 13760=0x%08X 13772=0x%08X\n",
                                     prev_11152, f11152, dev, p13760, p13772);
                    }
                    prev_11152 = f11152;
                }
                if (hb_stage == 0) {
                    static uint32_t f11152_stuck = 0;
                    for (const auto& t : threads) {
                        if (t.thread_id == 18U) {
                            uint32_t dev = static_cast<uint32_t>(t.cpu.gpr[29]);
                            uint32_t f11152 = 0;
                            if (dev) mem.read_be32(dev + 11152U, f11152);
                            if (f11152 != 0) ++f11152_stuck;
                            else f11152_stuck = 0;
                            if (f11152_stuck >= 200U) {
                                hb_stage = 1;
                                uint32_t f13600 = 0, f11068 = 0, f12256 = 0, f15332 = 0, p48 = 0, p56 = 0, f11024 = 0, wb = 0, f11036 = 0;
                                mem.read_be32(dev + 13600U, f13600);
                                mem.read_be32(dev + 11068U, f11068);
                                mem.read_be32(dev + 12256U, f12256);
                                mem.read_be32(dev + 15332U, f15332);
                                mem.read_be32(dev + 48U, p48);
                                mem.read_be32(dev + 56U, p56);
                                mem.read_be32(dev + 11024U, f11024);
                                if (f11024) mem.read_be32(f11024, wb);
                                mem.read_be32(dev + 11036U, f11036);
                                std::fprintf(stderr, "[DEV-FLAGS] pc=0x%08X lr=0x%08X dev=0x%08X 13600=%u flags=0x%08X 12256=%u 11152=%u 15332=0x%08X p48=0x%08X p56=0x%08X wb=0x%X/0x%X\n",
                                             t.cpu.pc, static_cast<uint32_t>(t.cpu.lr), dev, f13600, f11068, f12256, f11152, f15332, p48, p56, wb, f11036);
                            }
                        }
                    }
                    if (hb_stage == 1) {
                        for (const auto& t : threads) {
                            if (!t.terminated) {
                                std::fprintf(stderr, "[THR-115] T%u pc=0x%08X lr=0x%08X susp=%d\n",
                                             t.thread_id, t.cpu.pc, static_cast<uint32_t>(t.cpu.lr),
                                             t.suspended ? 1 : 0);
                            }
                        }
                    }
                }
            }
        }
        uint32_t cur_pc = cpu.pc;
        if ((step & 0x1FFFU) == 0U) kernel.record_cpu_pc_sample(cur_pc);
        if (JitBlockFn jfn = jit.get_or_compile(cur_pc, mem, kernel)) {
            uint64_t total_jdone = 0;
            uint32_t last_block_pc = cur_pc;
            while (jfn && slice < 16384U && (step + total_jdone) < max_steps) {
                const uint64_t jret = jfn(&cpu, pt_data);
                const uint32_t jdone = static_cast<uint32_t>(jret >> 32);
                if (jdone == 0U) break;
                last_block_pc = cur_pc;
                cur_pc = static_cast<uint32_t>(jret);
                total_jdone += jdone;
                slice += jdone;
                jfn = jit.lookup_fast(cur_pc);
            }
            if (total_jdone > 0U) {
                res.last_pc = last_block_pc;
                res.steps_executed = step + total_jdone;
                step += (total_jdone - 1U);
                cpu.pc = cur_pc;
                if (slice >= 16384U) {
                    slice = 0U;
                    cur_thread_idx = (cur_thread_idx + 1U) % threads.size();
                }
                continue;
            }
        }
#if 0
        if (false && (cur_pc == 0x82CAB81CU || cur_pc == 0x82A831B0U || cur_pc == 0x82CA7B90U)) {
            std::fprintf(stderr, "[DIAG-TABLE-LOOKUP] PC=%08X T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r31=%08X\n",
                         cur_pc, active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[31]));
            for (uint32_t address : {static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                                    static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[31])}) {
                uint8_t data[48]{};
                if (address != 0U && mem.read_bytes(address, data, sizeof(data))) {
                    std::fprintf(stderr, "[DIAG-TABLE-LOOKUP-DATA] %08X", address);
                    for (uint8_t byte : data) std::fprintf(stderr, " %02X", byte);
                    std::fprintf(stderr, "\n");
                }
            }
            for (const auto& line : disassemble_ppc_range(mem, cur_pc, 20U))
                std::fprintf(stderr, "[DIAG-TABLE-LOOKUP-CODE] %s\n", line.c_str());
        }
        if (false && cur_pc == 0x82CAB828U) {
            std::fprintf(stderr, "[DIAG-BAD-INDEX] T%u LR=%08X SP=%08X r3=%08X r31=%08X r10=%08X r11=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]));
            for (uint32_t base : {static_cast<uint32_t>(cpu.gpr[3]) - 0x20U,
                                  static_cast<uint32_t>(cpu.gpr[31]) - 0x10U}) {
                uint8_t bytes[64]{};
                if (mem.read_bytes(base, bytes, sizeof(bytes))) {
                    std::fprintf(stderr, "[DIAG-BAD-INDEX-DATA] %08X", base);
                    for (uint8_t byte : bytes) std::fprintf(stderr, " %02X", byte);
                    std::fprintf(stderr, "\n");
                }
            }
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x50U, 48U))
                std::fprintf(stderr, "[DIAG-BAD-INDEX-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82A71728U) {
            std::fprintf(stderr, "[DIAG-NODE-INIT] T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X r26=%08X r27=%08X r28=%08X r29=%08X r30=%08X r31=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[12]),
                         static_cast<uint32_t>(cpu.gpr[26]), static_cast<uint32_t>(cpu.gpr[27]),
                         static_cast<uint32_t>(cpu.gpr[28]), static_cast<uint32_t>(cpu.gpr[29]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x30U, 32U))
                std::fprintf(stderr, "[DIAG-NODE-INIT-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82471248U) {
            const uint32_t object = static_cast<uint32_t>(cpu.gpr[11]);
            std::fprintf(stderr, "[DIAG-NULL-RESOURCE] T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r26=%08X r30=%08X r31=%08X CR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         object, static_cast<uint32_t>(cpu.gpr[26]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]), cpu.cr);
            std::fprintf(stderr, "[DIAG-NULL-RESOURCE-STRINGS] r3='%s' r26='%s' r30='%s' r11='%s'\n",
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[3]), 128U).c_str(),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[26]), 128U).c_str(),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[30]), 128U).c_str(),
                         probe_guest_ascii(mem, object, 128U).c_str());
            std::fprintf(stderr, "[DIAG-NULL-RESOURCE-STACK-STRINGS] a='%s' b='%s' c='%s'\n",
                         probe_guest_ascii(mem, 0x605946A4U, 128U).c_str(),
                         probe_guest_ascii(mem, 0x60584E10U, 128U).c_str(),
                         probe_guest_ascii(mem, 0x605A2504U, 128U).c_str());
            uint8_t prefix[64]{};
            if (mem.read_bytes(static_cast<uint32_t>(cpu.gpr[3]), prefix, sizeof(prefix))) {
                std::fprintf(stderr, "[DIAG-NULL-RESOURCE-PREFIX]");
                for (uint8_t value : prefix) std::fprintf(stderr, " %02X", value);
                std::fprintf(stderr, "\n");
            }
            std::vector<uint8_t> payload(static_cast<uint32_t>(cpu.gpr[4]));
            if (!payload.empty() && payload.size() <= 0x10000U &&
                mem.read_bytes(static_cast<uint32_t>(cpu.gpr[3]), payload.data(), static_cast<uint32_t>(payload.size()))) {
                std::string printable;
                uint32_t string_index = 0;
                for (uint8_t value : payload) {
                    if (value >= 32U && value <= 126U) {
                        printable.push_back(static_cast<char>(value));
                    } else {
                        if (printable.size() >= 5U)
                            std::fprintf(stderr, "[DIAG-NULL-RESOURCE-TEXT] +%04X '%s'\n", string_index - static_cast<uint32_t>(printable.size()), printable.c_str());
                        printable.clear();
                    }
                    ++string_index;
                }
                if (printable.size() >= 5U)
                    std::fprintf(stderr, "[DIAG-NULL-RESOURCE-TEXT] +%04X '%s'\n", string_index - static_cast<uint32_t>(printable.size()), printable.c_str());
            }
            for (int32_t off = -0x10; off <= 0x30; off += 4) {
                uint32_t value = 0;
                mem.read_be32(static_cast<uint32_t>(object + off), value);
                std::fprintf(stderr, "[DIAG-NULL-RESOURCE-WORD] %08X %08X\n", static_cast<uint32_t>(object + off), value);
            }
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x60U, 40U))
                std::fprintf(stderr, "[DIAG-NULL-RESOURCE-CODE] %s\n", line.c_str());
            for (const auto& line : disassemble_ppc_range(mem, static_cast<uint32_t>(cpu.lr) - 0x80U, 64U))
                std::fprintf(stderr, "[DIAG-NULL-RESOURCE-CALLER] %s\n", line.c_str());
        }
        if (cur_pc == 0x82415EB0U && static_cast<uint32_t>(cpu.gpr[3]) == 0x6015D580U) {
            static uint32_t logged_copy_entries = 0;
            if (logged_copy_entries++ < 8U) {
                std::fprintf(stderr, "[DIAG-COPY-ENTRY] T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%016llX r9=%08X r10=%08X r11=%08X r12=%08X r26=%08X r27=%08X r28=%08X r29=%08X r30=%08X r31=%08X\n",
                             active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                             static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                             static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                             static_cast<uint32_t>(cpu.gpr[7]), static_cast<unsigned long long>(cpu.gpr[8]),
                             static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                             static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[12]),
                             static_cast<uint32_t>(cpu.gpr[26]), static_cast<uint32_t>(cpu.gpr[27]),
                             static_cast<uint32_t>(cpu.gpr[28]), static_cast<uint32_t>(cpu.gpr[29]),
                             static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]));
            }
        }
        if (cur_pc == 0x82415F40U) {
            static bool logged_memory_scan = false;
            if (!logged_memory_scan) {
                logged_memory_scan = true;
                std::fprintf(stderr, "[DIAG-MEMORY-SCAN] T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r26=%08X r28=%08X r29=%08X r30=%08X r31=%08X CR=%08X\n",
                             active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                             static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                             static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                             static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                             static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                             static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[26]),
                             static_cast<uint32_t>(cpu.gpr[28]), static_cast<uint32_t>(cpu.gpr[29]),
                             static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]), cpu.cr);
                for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x60U, 32U))
                    std::fprintf(stderr, "[DIAG-MEMORY-SCAN-CODE] %s\n", line.c_str());
            }
            if (static_cast<uint32_t>(cpu.gpr[29]) >= 0x62520000U && static_cast<uint32_t>(cpu.gpr[29]) < 0x62530000U) {
                static uint32_t logged_heap_scans = 0;
                if (logged_heap_scans++ < 3U) {
                    std::fprintf(stderr, "[DIAG-HEAP-SCAN] T%u LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r26=%08X r27=%08X r28=%08X r29=%08X r30=%08X r31=%08X CR=%08X\n",
                                 active_thread.thread_id, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                                 static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                                 static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                                 static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                                 static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                                 static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[26]),
                                 static_cast<uint32_t>(cpu.gpr[27]), static_cast<uint32_t>(cpu.gpr[28]),
                                 static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                                 static_cast<uint32_t>(cpu.gpr[31]), cpu.cr);
                    if (logged_heap_scans == 1U) {
                        for (const auto& line : disassemble_ppc_range(mem, 0x82415E80U, 56U))
                            std::fprintf(stderr, "[DIAG-HEAP-SCAN-ENTRY] %s\n", line.c_str());
                    }
                }
            }
        }
        if (cur_pc == 0x82D87D20U || cur_pc == 0x82D87D24U || cur_pc == 0x82D87D28U || cur_pc == 0x82D87D2CU || cur_pc == 0x82D87D30U) {
            uint32_t local = 0;
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x50U, local);
            std::fprintf(stderr, "[DIAG-NULL-CHECK] PC=%08X r1=%08X r3=%08X r4=%08X r11=%08X local=%08X CR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[1]), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[11]), local, cpu.cr);
        }
        if (cur_pc == 0x82E61748U && static_cast<uint32_t>(cpu.lr) == 0x82D87D20U) {
            std::fprintf(stderr, "[DIAG-PROVIDER] PC=%08X LR=%08X r3=%08X r4=%08X r29=%08X r31=%08X\n", cur_pc,
                         static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc, 24U))
                std::fprintf(stderr, "[DIAG-PROVIDER-CODE] %s\n", line.c_str());
        }
        if (false && cur_pc == 0x82C40DA0U && static_cast<uint32_t>(cpu.lr) == 0x82E61764U) {
            std::fprintf(stderr, "[DIAG-HANDLE-QUERY] PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x10U, 24U))
                std::fprintf(stderr, "[DIAG-HANDLE-QUERY-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82C835D8U && static_cast<uint32_t>(cpu.lr) == 0x82D87D0CU) {
            std::fprintf(stderr, "[DIAG-OBJECT-LOOKUP] PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x18U, 44U))
                std::fprintf(stderr, "[DIAG-OBJECT-LOOKUP-CODE] %s\n", line.c_str());
        }
        if (cur_pc >= 0x82C83608U && cur_pc <= 0x82C83650U && static_cast<uint32_t>(cpu.lr) == 0x82D87D0CU) {
            uint32_t slot = 0;
            mem.read_be32(0x83486728U, slot);
            std::fprintf(stderr, "[DIAG-OBJECT-SLOT] PC=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X slot=%08X CR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.gpr[11]), slot, cpu.cr);
        }
        if (cur_pc == 0x82C82DD0U && static_cast<uint32_t>(cpu.lr) == 0x82C83634U) {
            std::fprintf(stderr, "[DIAG-OBJECT-CREATE] PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 8U, 36U))
                std::fprintf(stderr, "[DIAG-OBJECT-CREATE-CODE] %s\n", line.c_str());
        }
        if ((cur_pc == 0x82E43F64U || cur_pc == 0x82E43E6CU) &&
            static_cast<uint32_t>(cpu.gpr[31]) == 0x605A0200U) {
            std::fprintf(stderr, "[DIAG-OBJECT-CLASS-SET] T%u PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r30=%08X r31=%08X\n",
                         active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, 0x82E43EB0U, 48U))
                std::fprintf(stderr, "[DIAG-OBJECT-CLASS-SET-CODE] %s\n", line.c_str());
            if (cur_pc == 0x82E43F64U && static_cast<uint32_t>(cpu.gpr[30]) == 6U) {
                for (uint32_t back = 16U; back > 0U; --back) {
                    const uint32_t idx = (trace_pos - back) & 127U;
                    std::fprintf(stderr, "[DIAG-FAILED-LOAD-HISTORY] %08X:%08X\n", trace_pc[idx], trace_insn[idx]);
                }
            }
        }
        if (cur_pc == 0x82E61774U && static_cast<uint32_t>(cpu.lr) == 0x82E61774U &&
            static_cast<uint32_t>(cpu.gpr[30]) == 0x83486728U) {
            std::fprintf(stderr, "[DIAG-PROVIDER-STATUS] status=%08X object_slot=%08X out=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, 0x8243CB38U, 24U))
                std::fprintf(stderr, "[DIAG-OBJECT-STATUS-CODE] %s\n", line.c_str());
        }
        if (false && cur_pc == 0x82412688U && static_cast<uint32_t>(cpu.lr) == 0x8243CB54U) {
            std::fprintf(stderr, "[DIAG-OBJECT-VALIDATE] PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc, 32U))
                std::fprintf(stderr, "[DIAG-OBJECT-VALIDATE-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x8243CB54U && static_cast<uint32_t>(cpu.gpr[31]) == 0x605A0200U) {
            uint32_t word0 = 0, word28 = 0, bytes28 = 0, vtable = 0;
            mem.read_be32(0x605A0200U, word0);
            mem.read_be32(0x605A0228U, word28);
            mem.read_be32(0x605A0200U, vtable);
            mem.read_be32(0x605A0228U, bytes28);
            std::fprintf(stderr, "[DIAG-OBJECT-VALIDATE-RESULT] r3=%08X object=%08X vtable=%08X field28=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[31]), vtable, bytes28);
        }
        if (cur_pc == 0x824E81E4U) {
            uint32_t slot = 0;
            mem.read_be32(0x83486728U, slot);
            std::fprintf(stderr, "[DIAG-OBJECT-REGISTER] PC=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X slot=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.gpr[11]), slot);
        }
        if (cur_pc == 0x82E6178CU && static_cast<uint32_t>(cpu.gpr[30]) == 0x83486728U &&
            static_cast<uint32_t>(cpu.gpr[31]) == 0x7163E0C0U) {
            uint32_t out_value = 0, input_value = 0, input_vtable = 0, key_type = 0, key_ptr = 0;
            uint8_t state = 0;
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[31]), out_value);
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[30]), input_value);
            mem.read_be32(input_value, input_vtable);
            mem.read_bytes(input_value + 40U, &state, 1U);
            mem.read_be32(input_value + 64U, key_type);
            mem.read_be32(input_value + 68U, key_ptr);
            char key_name[261]{};
            for (uint32_t i = 0; i < 260U && key_ptr != 0U; ++i) {
                uint8_t ch = 0;
                if (!mem.read_bytes(key_ptr + i, &ch, 1U) || ch == 0U) break;
                key_name[i] = (ch >= 32U && ch <= 126U) ? static_cast<char>(ch) : '?';
            }
            std::fprintf(stderr, "[DIAG-PROVIDER-RESULT] bool=%08X out=%08X out_value=%08X input=%08X input_word=%08X vtable=%08X state=%u key_type=%08X key_ptr=%08X key='%s'\n",
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[31]), out_value,
                         static_cast<uint32_t>(cpu.gpr[30]), input_value, input_vtable, state, key_type, key_ptr, key_name);
        }
        if (cur_pc == 0x82D87D14U) {
            std::fprintf(stderr, "[DIAG-NULL-ORIGIN] PC=%08X LR=%08X r11=%08X r3=%08X r4=%08X r29=%08X r30=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]));
            for (const auto& line : disassemble_ppc_range(mem, 0x82D87CC0U, 64U))
                std::fprintf(stderr, "[DIAG-NULL-ORIGIN-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82C0F6C0U && static_cast<uint32_t>(cpu.lr) == 0x82D87CDCU) {
            std::fprintf(stderr, "[DIAG-RESOURCE-LOOKUP] PC=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r31=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x20U, 32U))
                std::fprintf(stderr, "[DIAG-RESOURCE-LOOKUP-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82E49750U && static_cast<uint32_t>(cpu.gpr[29]) == 0x605A0200U) {
            std::fprintf(stderr, "[DIAG-LOAD-DECISION] T%u PC=%08X LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r25=%08X r26=%08X r29=%08X r30=%08X r31=%08X\n",
                         active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.lr),
                         static_cast<uint32_t>(cpu.gpr[1]), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[25]), static_cast<uint32_t>(cpu.gpr[26]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]));
            std::fprintf(stderr, "[DIAG-LOAD-RESOURCE-NAME] r25='%s' r26='%s' r30='%s' r31='%s'\n",
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[25]), 128U).c_str(),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[26]), 128U).c_str(),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[30]), 128U).c_str(),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[31]), 128U).c_str());
            for (uint32_t off : {0x60U, 0x80U, 0xA0U, 0xC0U, 0xE0U, 0x100U, 0x120U, 0x140U, 0x160U, 0x180U}) {
                uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
                const uint32_t p = static_cast<uint32_t>(cpu.gpr[1]) + off;
                mem.read_be32(p, w0); mem.read_be32(p + 4U, w1);
                mem.read_be32(p + 8U, w2); mem.read_be32(p + 12U, w3);
                std::fprintf(stderr, "[DIAG-LOAD-LOCAL] +%03X=%08X %08X %08X %08X s0='%s' s1='%s'\n",
                             off, w0, w1, w2, w3,
                             probe_guest_ascii(mem, w0, 96U).c_str(),
                             probe_guest_ascii(mem, w1, 96U).c_str());
            }
            std::fprintf(stderr, "[DIAG-LOAD-STRINGS] a='%s' b='%s' c='%s'\n",
                         probe_guest_ascii(mem, 0x820116B0U, 128U).c_str(),
                         probe_guest_ascii(mem, 0x8202BF08U, 128U).c_str(),
                         probe_guest_ascii(mem, 0x8224995CU, 128U).c_str());
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x150U, 104U))
                std::fprintf(stderr, "[DIAG-LOAD-DECISION-CODE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82E49774U && static_cast<uint32_t>(cpu.gpr[29]) == 0x605A0200U) {
            std::fprintf(stderr, "[DIAG-LOAD-ERROR-CODE] T%u r25=%08X r26=%08X r29=%08X r30=%08X r31=%08X error=%08X name='%s'\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[25]),
                         static_cast<uint32_t>(cpu.gpr[26]), static_cast<uint32_t>(cpu.gpr[29]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.gpr[31]),
                         probe_guest_ascii(mem, static_cast<uint32_t>(cpu.gpr[25]), 128U).c_str());
        }
        if (cur_pc == 0x82E43EA8U && static_cast<uint32_t>(cpu.gpr[3]) == 0x605A0200U &&
            static_cast<uint32_t>(cpu.gpr[4]) == 6U) {
            const uint32_t ret = static_cast<uint32_t>(cpu.lr);
            std::fprintf(stderr, "[DIAG-RESOURCE-FAIL-SOURCE] T%u obj=%08X state=%u LR=%08X SP=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), ret, static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]));
            for (const auto& line : disassemble_ppc_range(mem, ret - 0x30U, 24U))
                std::fprintf(stderr, "[DIAG-RESOURCE-FAIL-CALLSITE] %s\n", line.c_str());
        }
        if (cur_pc == 0x82D87CDCU && static_cast<uint32_t>(cpu.lr) == 0x82D87CDCU) {
            std::fprintf(stderr, "[DIAG-RESOURCE-RESULT] PC=%08X result=%08X r4=%08X r31=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[31]));
        }
        if (cur_pc == 0x82D81124U) {
            std::fprintf(stderr, "[DIAG-NULL-LOAD] T%u PC=%08X LR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X\n",
                         active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[1]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[12]));
            for (const auto& line : disassemble_ppc_range(mem, 0x82D81118U, 20U))
                std::fprintf(stderr, "[DIAG-NULL-CALLEE] %s\n", line.c_str());
            for (const auto& line : disassemble_ppc_range(mem, 0x82D87D10U, 16U))
                std::fprintf(stderr, "[DIAG-NULL-CALLER] %s\n", line.c_str());
            for (uint32_t caller : {0x824847ACU, 0x8255AE48U, 0x82A7D44CU}) {
                for (const auto& line : disassemble_ppc_range(mem, caller - 0x30U, 20U))
                    std::fprintf(stderr, "[DIAG-NULL-ANCESTOR] %s\n", line.c_str());
            }
        }
#endif
        trace_pc[trace_pos & 127] = cur_pc;
        uint32_t insn = 0;

        auto on_memory_fault = [&](uint32_t fault_addr, bool is_write, const char* op_name) -> CpuRunResult {
            res.stop_reason = (op_name && std::strcmp(op_name, "fetch") == 0) ? CpuStopReason::UnmappedFetch : CpuStopReason::UnmappedMemory;
            res.last_pc = cur_pc;
            res.fault_pc = cur_pc;
            res.fault_insn = insn;
            res.fault_addr = fault_addr;
            res.steps_executed = step;
            std::snprintf(msg, sizeof(msg), "%s unmapped %s 0x%08X at PC 0x%08X",
                          op_name, is_write ? "write" : "read", fault_addr, cur_pc);
            res.detail = msg;
            if (cur_pc == 0x823E5200U) {
                std::fprintf(stderr, "[DIAG-ALLOC-NULL] r29=%08X r30=%08X r31=%08X LR=%08X CTR=%08X\n",
                             static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                             static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr),
                             static_cast<uint32_t>(cpu.ctr));
                for (const auto& line : disassemble_ppc_range(mem, 0x823E4E80U, 192U)) {
                    std::fprintf(stderr, "[DIAG-ALLOC-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x823E8400U, 80U)) {
                    std::fprintf(stderr, "[DIAG-ALLOC-CALLER-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x8240A960U, 56U)) {
                    std::fprintf(stderr, "[DIAG-POOL-OWNER-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82409240U, 48U)) {
                    std::fprintf(stderr, "[DIAG-POOL-CLEANUP-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x823F34C0U, 48U)) {
                    std::fprintf(stderr, "[DIAG-POOL-CLEANUP-CALLER] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x823FD1D0U, 48U)) {
                    std::fprintf(stderr, "[DIAG-POOL-DELETE-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82C717D0U, 48U)) {
                    std::fprintf(stderr, "[DIAG-POOL-ITEM-DESTRUCTOR] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82C70FF0U, 96U)) {
                    std::fprintf(stderr, "[DIAG-POOL-OBJECT-CLEANUP] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82BA9040U, 40U)) {
                    std::fprintf(stderr, "[DIAG-POOL-UPSTREAM-CALLER] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82BA90D8U, 40U)) {
                    std::fprintf(stderr, "[DIAG-POOL-RELEASE-DISPATCH] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x823F77C0U, 32U)) {
                    std::fprintf(stderr, "[DIAG-POOL-FREE-HELPER-CODE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82F89D80U, 56U)) {
                    std::fprintf(stderr, "[DIAG-POOL-SUBSYSTEM-PROLOGUE] %s\n", line.c_str());
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82F89E00U, 48U)) {
                    std::fprintf(stderr, "[DIAG-POOL-SUBSYSTEM-CALLER] %s\n", line.c_str());
                }
            }
            log_memory_fault_investigation(kernel, mem, active_thread, cur_pc, insn, fault_addr, is_write, insn_trace_ring);
            return res;
        };

        {
            const uint32_t page_idx = cur_pc >> 12;
            if (page_idx != cached_pc_page_idx) {
                cached_pc_page_ptr = mem.get_page_ptr(page_idx);
                cached_pc_page_idx = cached_pc_page_ptr ? page_idx : 0xFFFFFFFFU;
            }
            if (!cached_pc_page_ptr || (cur_pc & 0xFFFU) > 0xFFCU) {
                if (!mem.read_be32(cur_pc, insn)) {
                    return on_memory_fault(cur_pc, false, "fetch");
                }
            } else {
                uint32_t raw = 0;
                std::memcpy(&raw, cached_pc_page_ptr + (cur_pc & 0xFFFU), 4);
                insn = __builtin_bswap32(raw);
            }
        }
#if 0
        if (cur_pc == 0x82F89D8CU && static_cast<uint32_t>(cpu.gpr[3]) == 0x834C4E28U) {
            std::fprintf(stderr, "[DIAG-POOL-CALLER-ENTRY] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X LR=%08X CTR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.ctr));
            const uint32_t callsite = static_cast<uint32_t>(cpu.lr);
            if (callsite >= 0x80000020U) {
                for (const auto& line : disassemble_ppc_range(mem, callsite - 0x20U, 24U)) {
                    std::fprintf(stderr, "[DIAG-POOL-CALLER-CALLSITE] %s\n", line.c_str());
                }
            }
        }
        if ((cur_pc == 0x82F89DD0U || cur_pc == 0x82F89DD4U) &&
            static_cast<uint32_t>(cpu.gpr[31]) == 0x834C4E28U) {
            std::fprintf(stderr, "[DIAG-POOL-ADJUST-PATH] PC=%08X r30=%08X r7=%08X owner_flag8=%02X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint8_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82C70B50U && static_cast<uint32_t>(cpu.gpr[3]) >= 0x3E02D000U &&
            static_cast<uint32_t>(cpu.gpr[3]) < 0x3E030000U) {
            std::fprintf(stderr, "[DIAG-POOL-OBJECT-CTOR-ENTRY] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
            const uint32_t callsite = static_cast<uint32_t>(cpu.lr);
            if (callsite >= 0x80000030U) {
                for (const auto& line : disassemble_ppc_range(mem, callsite - 0x30U, 28U)) {
                    std::fprintf(stderr, "[DIAG-POOL-OBJECT-CTOR-CALLER] %s\n", line.c_str());
                }
            }
        }
        if (cur_pc == 0x82511054U && static_cast<uint32_t>(cpu.gpr[3]) >= 0x3E02D000U &&
            static_cast<uint32_t>(cpu.gpr[3]) < 0x3E030000U) {
            uint8_t allocation_context[0x50]{};
            const uint32_t returned = static_cast<uint32_t>(cpu.gpr[3]);
            mem.read_bytes(returned - 0x20U, allocation_context, sizeof(allocation_context));
            std::fprintf(stderr, "[DIAG-POOL-ALLOC-RETURN] T%u ptr=%08X r4=%08X r5=%08X r6=%08X LR=%08X bytes[-20..+2F]=",
                         active_thread.thread_id, returned, static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : allocation_context) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
            for (const auto& line : disassemble_ppc_range(mem, 0x82C0F690U, 56U)) {
                std::fprintf(stderr, "[DIAG-POOL-ALLOC-ROUTINE] %s\n", line.c_str());
            }
            if (returned == 0x3E02DA80U) {
                for (const auto& line : disassemble_ppc_range(mem, 0x8240AC00U, 96U)) {
                    std::fprintf(stderr, "[DIAG-POOL-ALLOC-HEAP-CODE] %s\n", line.c_str());
                }
            }
        }
        if (cur_pc == 0x8240AC5CU && static_cast<uint32_t>(cpu.gpr[3]) == 0x3E02DA80U) {
            uint8_t allocation_context[0x40]{};
            mem.read_bytes(0x3E02DA60U, allocation_context, sizeof(allocation_context));
            std::fprintf(stderr, "[DIAG-POOL-HEAP-ALLOC-RETURN] owner=%08X ptr=%08X r4=%08X r5=%08X r6=%08X r7=%08X LR=%08X bytes[DA60..DA9F]=",
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : allocation_context) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
            for (const auto& line : disassemble_ppc_range(mem, 0x8240AA48U, 128U)) {
                std::fprintf(stderr, "[DIAG-POOL-HEAP-ALLOC-METHOD] %s\n", line.c_str());
            }
            for (const auto& line : disassemble_ppc_range(mem, 0x82410630U, 128U)) {
                std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-ALLOC-METHOD] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x8240AA9CU && static_cast<uint32_t>(cpu.gpr[4]) == 0x180U) {
            std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-ALLOC-CALL] r3=%08X r4=%08X target=%08X r27=%08X r29=%08X r30=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.ctr), static_cast<uint32_t>(cpu.gpr[27]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x8240AAA0U && static_cast<uint32_t>(cpu.gpr[3]) == 0x3E02DA80U) {
            std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-ALLOC-RESULT] ptr=%08X r27=%08X r29=%08X r30=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[27]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x8240A9ACU && static_cast<uint32_t>(cpu.gpr[3]) == 0x832DF040U &&
            static_cast<uint32_t>(cpu.gpr[4]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-FREE-DISPATCH] r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X LR=%08X CTR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.lr),
                         static_cast<uint32_t>(cpu.ctr));
            for (const auto& line : disassemble_ppc_range(mem, 0x8240A938U, 64U)) {
                std::fprintf(stderr, "[DIAG-POOL-FREE-METHOD-CODE] %s\n", line.c_str());
            }
        }
        if ((cur_pc == 0x8240A96CU || cur_pc == 0x8240A970U || cur_pc == 0x8240A980U) &&
            static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-FREE-VIRTUAL-DISPATCH] PC=%08X r3=%08X r4=%08X r30=%08X r31=%08X CTR=%08X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.ctr), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x8240A980U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U &&
            static_cast<uint32_t>(cpu.ctr) == 0x82409110U) {
            std::fprintf(stderr, "[DIAG-POOL-OWNERSHIP-PROBE] testing allocator-return pointer 3E02DA80 instead of adjusted 3E02DA70\n");
            cpu.gpr[4] = 0x3E02DA80U;
            cpu.gpr[31] = 0x3E02DA80U;
        }
        if (false && (cur_pc == 0x8240A980U || cur_pc == 0x8240A984U ||
             cur_pc == 0x8240A9ACU || cur_pc == 0x8240A9B8U) &&
            static_cast<uint32_t>(cpu.gpr[31]) >= 0x3E000000U &&
            static_cast<uint32_t>(cpu.gpr[31]) < 0x40000000U) {
            std::fprintf(stderr, "[DIAG-POOL-DYNAMIC-DISPATCH] PC=%08X subheap=%08X item=%08X r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X CTR=%08X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.ctr), static_cast<uint32_t>(cpu.lr));
        }
        if (false && (cur_pc == 0x8240A9ACU || cur_pc == 0x8240A9B8U)) {
            std::fprintf(stderr, "[DIAG-XMEM-FALLBACK-ARGS] PC=%08X r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82F89DD4U && static_cast<uint32_t>(cpu.gpr[30]) == 0x3E0995B8U) {
            std::fprintf(stderr, "[DIAG-POOL-ADJUST-CONTINUE] r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82F89DD0U, 96U)) {
                std::fprintf(stderr, "[DIAG-POOL-ADJUST-CONTINUE-CODE] %s\n", line.c_str());
            }
            uint8_t link_data[0x30]{};
            mem.read_bytes(0x3E0995A8U, link_data, sizeof(link_data));
            std::fprintf(stderr, "[DIAG-POOL-LINK-BYTES] base=3E0995A8:");
            for (uint8_t byte : link_data) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc >= 0x82F89DD8U && cur_pc <= 0x82F89E70U &&
            static_cast<uint32_t>(cpu.gpr[30]) == 0x3E0995B8U) {
            std::fprintf(stderr, "[DIAG-POOL-CLEANUP-TRACE] PC=%08X r3=%08X r4=%08X r5=%08X r6=%08X r8=%08X r9=%08X r10=%08X r11=%08X r30=%08X r31=%08X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82BA90D8U && static_cast<uint32_t>(cpu.gpr[3]) == 0x3E0995B8U) {
            std::fprintf(stderr, "[DIAG-POOL-REMOVE-CALLBACK] r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82BA8FC0U, 80U)) {
                std::fprintf(stderr, "[DIAG-POOL-REMOVE-CODE] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x823F3508U && static_cast<uint32_t>(cpu.gpr[5]) == 0x3E0995B8U) {
            std::fprintf(stderr, "[DIAG-POOL-DESTROY-CALL] r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                         static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x823F3508U, 64U)) {
                std::fprintf(stderr, "[DIAG-POOL-DESTROY-CODE] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x823F3550U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E0995B8U &&
            static_cast<uint32_t>(cpu.gpr[3]) == 0xFE8995B8U) {
            const uint32_t object = static_cast<uint32_t>(cpu.gpr[31]) + 0x10U;
            const uint32_t allocation_candidate = static_cast<uint32_t>(cpu.gpr[31]) - 0x58U;
            uint32_t prefix = 0xFFFFFFFFU;
            uint32_t vtable = 0;
            uint32_t vtable_fn = 0;
            uint8_t allocation_context[0x30]{};
            const bool prefix_read = mem.read_be32(allocation_candidate - 4U, prefix);
            const bool vtable_read = mem.read_be32(object, vtable);
            const bool vtable_fn_read = vtable_read && mem.read_be32(vtable, vtable_fn);
            if (prefix_read && vtable_fn_read && vtable_fn != 0U) {
                mem.read_bytes(allocation_candidate - 0x10U, allocation_context, sizeof(allocation_context));
                std::fprintf(stderr, "[DIAG-INTERIOR-POOL-FREE-PROBE] derived=%08X item=%08X object=%08X allocation_base=%08X prefix=%08X vtable=%08X vtable_fn=%08X; testing traced allocation base bytes[-10..+1F]=",
                             static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[31]),
                             object, allocation_candidate, prefix, vtable, vtable_fn);
                for (uint8_t byte : allocation_context) std::fprintf(stderr, "%02X", byte);
                std::fprintf(stderr, "\n");
                uint32_t block_vtable = 0;
                if (mem.read_be32(allocation_candidate, block_vtable)) {
                    std::fprintf(stderr, "[DIAG-POOL-ALLOCATED-BLOCK-VTABLE] base=%08X vtable=%08X slots=",
                                 allocation_candidate, block_vtable);
                    std::array<uint32_t, 2> destructor_targets{};
                    for (uint32_t slot = 0; slot < 20U; ++slot) {
                        uint32_t target = 0;
                        mem.read_be32(block_vtable + slot * 4U, target);
                        if (slot < destructor_targets.size()) destructor_targets[slot] = target;
                        std::fprintf(stderr, "%s%08X", slot ? "," : "", target);
                    }
                    std::fprintf(stderr, "\n");
                    for (uint32_t target : destructor_targets) {
                        if (target >= 0x82000000U && target < 0x84000000U) {
                            for (const auto& line : disassemble_ppc_range(mem, target, 24U)) {
                                std::fprintf(stderr, "[DIAG-POOL-ALLOCATED-BLOCK-METHOD] %s\n", line.c_str());
                            }
                        }
                    }
                }
                std::fprintf(stderr, "[DIAG-POOL-INTERIOR-VTABLE] vtable=%08X slots=", vtable);
                for (uint32_t slot = 0; slot < 12U; ++slot) {
                    uint32_t target = 0;
                    mem.read_be32(vtable + slot * 4U, target);
                    std::fprintf(stderr, "%s%08X", slot ? "," : "", target);
                }
                std::fprintf(stderr, "\n");
            } else {
                std::fprintf(stderr, "[DIAG-INTERIOR-POOL-FREE-PROBE] rejected derived=%08X item=%08X allocation_base=%08X prefix_read=%u prefix=%08X vtable_read=%u vtable=%08X vtable_fn_read=%u\n",
                             static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[31]),
                             allocation_candidate, prefix_read ? 1U : 0U,
                             prefix, vtable_read ? 1U : 0U, vtable, vtable_fn_read ? 1U : 0U);
            }
        }
        if (cur_pc == 0x82F8FE78U && static_cast<uint32_t>(cpu.gpr[3]) >= 0x3E099000U &&
            static_cast<uint32_t>(cpu.gpr[3]) < 0x3E09A000U) {
            std::fprintf(stderr, "[DIAG-POOL-LINK-CTOR] T%u this(r3)=%08X r4=%08X r5=%08X r6=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82F8FE40U, 48U)) {
                std::fprintf(stderr, "[DIAG-POOL-LINK-CTOR-CODE] %s\n", line.c_str());
            }
            for (const auto& line : disassemble_ppc_range(mem, 0x82FA3120U, 36U)) {
                std::fprintf(stderr, "[DIAG-POOL-LINK-SECOND-CTOR-CODE] %s\n", line.c_str());
            }
            if (static_cast<uint32_t>(cpu.lr) >= 0x80000030U) {
                for (const auto& line : disassemble_ppc_range(mem, static_cast<uint32_t>(cpu.lr) - 0x30U, 28U)) {
                    std::fprintf(stderr, "[DIAG-POOL-LINK-CALLER] %s\n", line.c_str());
                }
            }
        }
        if (cur_pc == 0x82F89ED8U && static_cast<uint32_t>(cpu.gpr[4]) == 0x19CU) {
            std::fprintf(stderr, "[DIAG-POOL-ALLOCATOR-ENTRY] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82F89ED8U, 192U)) {
                std::fprintf(stderr, "[DIAG-POOL-ALLOCATOR-CODE] %s\n", line.c_str());
            }
            uint32_t allocator_vtable = 0;
            if (mem.read_be32(static_cast<uint32_t>(cpu.gpr[3]), allocator_vtable)) {
                std::fprintf(stderr, "[DIAG-POOL-ALLOCATOR-VTABLE] this=%08X vtable=%08X slots=",
                             static_cast<uint32_t>(cpu.gpr[3]), allocator_vtable);
                for (uint32_t slot = 0; slot < 16U; ++slot) {
                    uint32_t target = 0;
                    mem.read_be32(allocator_vtable + slot * 4U, target);
                    std::fprintf(stderr, "%s%08X", slot ? "," : "", target);
                }
                std::fprintf(stderr, "\n");
            }
            uint8_t allocator_object[0x60]{};
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[3]), allocator_object, sizeof(allocator_object));
            std::fprintf(stderr, "[DIAG-POOL-ALLOCATOR-OBJECT] this=%08X bytes=",
                         static_cast<uint32_t>(cpu.gpr[3]));
            for (uint8_t byte : allocator_object) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x82409110U && static_cast<uint32_t>(cpu.gpr[3]) == 0x8349FF80U &&
            static_cast<uint32_t>(cpu.gpr[4]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-FREE-ENTRY] r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X LR=%08X CTR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                         static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.ctr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82409110U, 112U)) {
                std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-FREE-CODE] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x824091B0U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-SUBHEAP-OWNS-RESULT] r3=%08X r11=%08X r30=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x8240A984U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-FREE-OWNS-BRANCH] r3=%08X r4=%08X r11=%08X CR=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.cr),
                         static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x8240A984U, 24U)) {
                std::fprintf(stderr, "[DIAG-POOL-FREE-AFTER-OWNS-CODE] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x82BA9018U && static_cast<uint32_t>(cpu.gpr[3]) == 0x3E02DA70U) {
            uint8_t allocator_state[16]{};
            mem.read_bytes(0x83348DBCU, allocator_state, sizeof(allocator_state));
            std::fprintf(stderr, "[DIAG-POOL-DIRECT-FREE-STATE] r3=%08X r4=%08X r5=%08X r31=%08X LR=%08X state=",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : allocator_state) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x82BA9090U) {
            std::fprintf(stderr, "[DIAG-POOL-MARK-FREED] T%u r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82F89E58U && static_cast<uint32_t>(cpu.gpr[3]) == 0x3E02DA70U) {
            uint8_t owner_bytes[0x50]{};
            uint8_t item_bytes[0x30]{};
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[31]), owner_bytes, sizeof(owner_bytes));
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[3]), item_bytes, sizeof(item_bytes));
            std::fprintf(stderr, "[DIAG-POOL-VIRTUAL-REMOVE] T%u r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X CTR=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.ctr), static_cast<uint32_t>(cpu.lr));
            std::fprintf(stderr, "[DIAG-POOL-VIRTUAL-REMOVE-STATE] owner=%08X bytes=", static_cast<uint32_t>(cpu.gpr[31]));
            for (uint8_t byte : owner_bytes) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, " item=");
            for (uint8_t byte : item_bytes) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
            for (const auto& line : disassemble_ppc_range(mem, 0x82BA8FC0U, 80U)) {
                std::fprintf(stderr, "[DIAG-POOL-VIRTUAL-CODE] %s\n", line.c_str());
            }
            uint32_t queue_base = 0;
            uint8_t queue_bytes[0x1000]{};
            if (mem.read_be32(static_cast<uint32_t>(cpu.gpr[31]) + 0x48U, queue_base) &&
                mem.read_bytes(queue_base, queue_bytes, sizeof(queue_bytes))) {
                for (uint32_t offset = 0; offset + 4U <= sizeof(queue_bytes); offset += 4U) {
                    if (queue_bytes[offset] == 0x3EU && queue_bytes[offset + 1U] == 0x02U &&
                        queue_bytes[offset + 2U] == 0xDAU && queue_bytes[offset + 3U] == 0x70U) {
                        std::fprintf(stderr, "[DIAG-POOL-QUEUE-HIT] base=%08X offset=%04X bytes=", queue_base, offset);
                        for (uint32_t i = offset >= 16U ? offset - 16U : 0U;
                             i < std::min<uint32_t>(offset + 32U, sizeof(queue_bytes)); ++i) {
                            std::fprintf(stderr, "%02X", queue_bytes[i]);
                        }
                        std::fprintf(stderr, "\n");
                    }
                }
            }
        }
        if ((cur_pc == 0x82BA9094U || cur_pc == 0x82BA9098U || cur_pc == 0x82BA909CU) &&
            static_cast<uint32_t>(cpu.gpr[31]) >= 0x3E020000U &&
            static_cast<uint32_t>(cpu.gpr[31]) < 0x3E040000U) {
            std::fprintf(stderr, "[DIAG-POOL-FREE-ROUTE] PC=%08X r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X LR=%08X\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x823F7808U && static_cast<uint32_t>(cpu.gpr[31]) >= 0x3E020000U &&
            static_cast<uint32_t>(cpu.gpr[31]) < 0x3E040000U) {
            std::fprintf(stderr, "[DIAG-POOL-FREE-HELPER] r3=%08X r4=%08X r5=%08X r30=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82CC6114U && static_cast<uint32_t>(cpu.gpr[10]) == 0x3E02DA80U) {
            std::fprintf(stderr, "[DIAG-ALLOC-WRITE-82CC6114] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
            for (const auto& line : disassemble_ppc_range(mem, 0x82CC60E4U, 24U)) {
                std::fprintf(stderr, "[DIAG-ALLOC-WRITE-CODE] %s\n", line.c_str());
            }
            for (const auto& line : disassemble_ppc_range(mem, 0x82CC5CF0U, 64U)) {
                std::fprintf(stderr, "[DIAG-ALLOC-HELPER-CODE] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x823F3550U && static_cast<uint32_t>(cpu.gpr[31]) >= 0x3E020000U &&
            static_cast<uint32_t>(cpu.gpr[31]) < 0x3E040000U) {
            uint8_t object_context[0x40]{};
            const uint32_t object = static_cast<uint32_t>(cpu.gpr[31]);
            uint32_t offset_word = 0;
            mem.read_be32(object - 4U, offset_word);
            mem.read_bytes(object - 0x10U, object_context, sizeof(object_context));
            std::fprintf(stderr, "[DIAG-POOL-DESTROY-ADJUST] T%u r3=%08X r30=%08X object-r31=%08X minus4=%08X LR=%08X bytes[-10..+2F]=",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[30]), object,
                         offset_word, static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : object_context) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x82C71838U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            uint8_t object_bytes[0x30]{};
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[31]), object_bytes, sizeof(object_bytes));
            std::fprintf(stderr, "[DIAG-POOL-OBJECT-CLEANUP-ENTRY] T%u object=%08X r3=%08X r4=%08X LR=%08X bytes=",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : object_bytes) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x82C71F7CU && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            std::fprintf(stderr, "[DIAG-POOL-ITEM-DELETE-ENTRY] T%u object=%08X flags=%08X r3=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82C70FF0U && static_cast<uint32_t>(cpu.gpr[3]) >= 0x3E02D000U &&
            static_cast<uint32_t>(cpu.gpr[3]) < 0x3E02E000U) {
            const uint32_t object = static_cast<uint32_t>(cpu.gpr[3]);
            uint8_t collection[0x90]{};
            mem.read_bytes(object + 0x100U, collection, sizeof(collection));
            const auto read_object_word = [&](uint32_t offset) {
                uint32_t value = 0;
                mem.read_be32(object + offset, value);
                return value;
            };
            std::fprintf(stderr, "[DIAG-POOL-RESOURCE-CLEANUP-ENTRY] T%u object=%08X LR=%08X fields110=%08X fields114=%08X field160=%08X field170=%08X bytes100-18F=",
                         active_thread.thread_id, object, static_cast<uint32_t>(cpu.lr),
                         read_object_word(0x110U), read_object_word(0x114U),
                         read_object_word(0x160U), read_object_word(0x170U));
            for (uint8_t byte : collection) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x8240A9B8U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02DA70U) {
            const uint32_t owner = static_cast<uint32_t>(cpu.gpr[30]);
            uint8_t owner_bytes[0x40]{};
            uint8_t item_bytes[0x30]{};
            mem.read_bytes(owner, owner_bytes, sizeof(owner_bytes));
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[31]) - 0x10U, item_bytes, sizeof(item_bytes));
            std::fprintf(stderr, "[DIAG-POOL-FREE-CALL] T%u owner=%08X heap=%08X item=%08X r4=%08X LR=%08X owner-bytes=",
                         active_thread.thread_id, owner, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : owner_bytes) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, " item-header-and-payload=");
            for (uint8_t byte : item_bytes) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
            for (const auto [label, address] : std::array<std::pair<const char*, uint32_t>, 2>{
                     std::pair{"owner-vtable", 0x820015F4U}, std::pair{"item-vtable", 0x8222B274U}}) {
                std::fprintf(stderr, "[DIAG-POOL-VTABLE] %s @%08X:", label, address);
                for (uint32_t offset = 0; offset < 0x30U; offset += 4U) {
                    uint32_t word = 0;
                    mem.read_be32(address + offset, word);
                    std::fprintf(stderr, " %08X", word);
                }
                std::fprintf(stderr, "\n");
            }
            for (const auto [label, address] : std::array<std::pair<const char*, uint32_t>, 4>{
                     std::pair{"owner-method-8240AA48", 0x8240AA48U},
                     std::pair{"owner-method-8240A938", 0x8240A938U},
                     std::pair{"item-method-82C71F50", 0x82C71F50U},
                     std::pair{"item-method-82C72DB8", 0x82C72DB8U}}) {
                for (const auto& line : disassemble_ppc_range(mem, address, 20U)) {
                    std::fprintf(stderr, "[DIAG-POOL-METHOD] %s %s\n", label, line.c_str());
                }
            }
        }
        if (cur_pc == 0x823E8448U && static_cast<uint32_t>(cpu.gpr[5]) >= 0x3E020000U &&
            static_cast<uint32_t>(cpu.gpr[5]) < 0x3E040000U) {
            std::fprintf(stderr, "[DIAG-POOL-ENTRY] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r1=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[1]), static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x823E84DCU && static_cast<uint32_t>(cpu.gpr[29]) == 0x3E02DA60U) {
            std::fprintf(stderr, "[DIAG-POOL-SELECT] T%u r3=%08X r27=%08X r28=%08X r29=%08X r30=%08X r31=%08X LR=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[27]), static_cast<uint32_t>(cpu.gpr[28]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]), static_cast<uint32_t>(cpu.lr));
            const uint64_t take = std::min<uint64_t>(thread_trace_pos, 32U);
            for (uint64_t back = take; back > 0U; --back) {
                const auto& item = thread_trace[(thread_trace_pos - back) & 127U];
                std::fprintf(stderr, "[DIAG-POOL-PATH] T%u %08X:%08X\n",
                             active_thread.thread_id, item.pc, item.insn);
            }
        }
        if (cur_pc == 0x823E8438U && static_cast<uint32_t>(cpu.gpr[5]) >= 0x3E020000U &&
            static_cast<uint32_t>(cpu.gpr[5]) < 0x3E040000U) {
            uint8_t node[0x30]{};
            mem.read_bytes(static_cast<uint32_t>(cpu.gpr[5]) - 0x10U, node, sizeof(node));
            std::fprintf(stderr, "[DIAG-POOL-ITER] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X LR=%08X node-10=",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.lr));
            for (uint8_t byte : node) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        if (cur_pc == 0x82C6566CU) {
            std::fprintf(stderr, "[DIAG-CONTENT-ENUM-RETURN] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]));
            for (const auto& line : disassemble_ppc_range(mem, 0x82C655ECU, 64U)) {
                std::fprintf(stderr, "[DIAG-CONTENT-ENUM-CALLER] %s\n", line.c_str());
            }
        }
        if (cur_pc == 0x823E8500U && static_cast<uint32_t>(cpu.gpr[4]) == 0x3E02DA60U) {
            uint8_t block[0x20]{};
            mem.read_bytes(0x3E02DA60U, block, sizeof(block));
            std::fprintf(stderr, "[DIAG-FREELIST-CALL] T%u r3=%08X block=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X bytes=",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]));
            for (uint8_t byte : block) std::fprintf(stderr, "%02X", byte);
            std::fprintf(stderr, "\n");
        }
        static bool heap_node_init_dumped = false;
        if (cur_pc == 0x82C70C18U &&
            (!heap_node_init_dumped || static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02D900U)) {
            heap_node_init_dumped = true;
            std::fprintf(stderr, "[DIAG-HEAP-NODE-INIT] T%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X\n",
                         active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]));
            std::fprintf(stderr, "[DIAG-HEAP-NODE-INIT-BASE] r20=%08X r26=%08X r27=%08X r28=%08X r29=%08X r30=%08X r31=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[20]), static_cast<uint32_t>(cpu.gpr[26]),
                         static_cast<uint32_t>(cpu.gpr[27]), static_cast<uint32_t>(cpu.gpr[28]),
                         static_cast<uint32_t>(cpu.gpr[29]), static_cast<uint32_t>(cpu.gpr[30]),
                         static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x30U, 36U)) {
                std::fprintf(stderr, "[DIAG-HEAP-NODE-INIT-CODE] %s\n", line.c_str());
            }
            for (const auto& line : disassemble_ppc_range(mem, 0x8248C540U, 32U)) {
                std::fprintf(stderr, "[DIAG-HEAP-HELPER-CODE] %s\n", line.c_str());
            }
            if (static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02D900U) {
                for (const auto [label, address] : std::array<std::pair<const char*, uint32_t>, 2>{
                         std::pair{"constructor-string", 0x82022144U},
                         std::pair{"resource-string", 0x820E97FCU}}) {
                    char value[128]{};
                    for (uint32_t i = 0; i + 1U < sizeof(value); ++i) {
                        uint8_t byte = 0;
                        if (!mem.read_bytes(address + i, &byte, sizeof(byte)) || byte == 0) break;
                        value[i] = byte >= 32U && byte < 127U ? static_cast<char>(byte) : '.';
                    }
                    std::fprintf(stderr, "[DIAG-POOL-STATIC-STRING] %s @%08X = %s\n", label, address, value);
                }
                for (const auto& line : disassemble_ppc_range(mem, 0x82C70A00U, 96U)) {
                    std::fprintf(stderr, "[DIAG-POOL-NODE-CONSTRUCTOR] %s\n", line.c_str());
                }
            }
        }
        if (cur_pc == 0x82C70C48U && static_cast<uint32_t>(cpu.gpr[31]) == 0x3E02D900U) {
            std::fprintf(stderr, "[DIAG-POOL-NODE-SETUP-CALL] r3=%08X r4=%08X r5=%08X r6=%08X r20=%08X r26=%08X r27=%08X r31=%08X LR=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                         static_cast<uint32_t>(cpu.gpr[20]), static_cast<uint32_t>(cpu.gpr[26]),
                         static_cast<uint32_t>(cpu.gpr[27]), static_cast<uint32_t>(cpu.gpr[31]),
                         static_cast<uint32_t>(cpu.lr));
        }
        if (cur_pc == 0x82E43F64U && static_cast<uint32_t>(cpu.gpr[31]) == 0x605A0200U &&
            static_cast<uint32_t>(cpu.gpr[30]) == 6U) {
            const uint64_t take = std::min<uint64_t>(thread_trace_pos, 64U);
            for (uint64_t back = take; back > 0U; --back) {
                const auto& item = thread_trace[(thread_trace_pos - back) & 127U];
                std::fprintf(stderr, "[DIAG-FAILED-LOAD-THREAD-TRACE] T%u %08X:%08X\n",
                             active_thread.thread_id, item.pc, item.insn);
            }
        }
#endif
        trace_insn[trace_pos & 127] = insn;
        ++trace_pos;
        uint32_t next_pc = cur_pc + 4;

        const uint32_t op = (insn >> 26) & 0x3FU;
        const uint32_t rd = (insn >> 21) & 0x1FU;
        const uint32_t ra = (insn >> 16) & 0x1FU;
        const uint32_t rb = (insn >> 11) & 0x1FU;
        const bool rc = (insn & 1U) != 0;

#if 0
        if (op == 36U && cur_pc == 0x824E81E4U) {
            const uint32_t store_addr = static_cast<uint32_t>((ra == 0U ? 0ULL : cpu.gpr[ra]) + sext16(insn));
            if (store_addr == 0x83486728U) {
                std::fprintf(stderr, "[DIAG-OBJECT-REGISTER-SOURCE] PC=%08X insn=%08X source=r%u:%08X dest=%08X LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r30=%08X r31=%08X\n",
                             cur_pc, insn, rd, static_cast<uint32_t>(cpu.gpr[rd]), store_addr,
                             static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]),
                             static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                             static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                             static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                             static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                             static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]));
                for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x30U, 24U))
                    std::fprintf(stderr, "[DIAG-OBJECT-REGISTER-SOURCE-CODE] %s\n", line.c_str());
            }
        }

        if (cur_pc == 0x82A7D9F4U && (cpu.gpr[3] == 0x4B85783CU || cpu.gpr[7] == 0x70153003U)) {
            uint32_t source_word = 0;
            const bool source_ok = mem.read_be32(static_cast<uint32_t>(cpu.gpr[4]), source_word);
            std::fprintf(stderr, "[DIAG-WRITE-PC] PC=%08X insn=%08X op=%u rd=%u ra=%u rb=%u EA=%08X source=%08X source_word=%08X source_ok=%d r3=%016llX r4=%016llX r5=%016llX r6=%016llX r7=%016llX r8=%016llX r9=%016llX r10=%016llX r11=%016llX r12=%016llX r26=%016llX r30=%016llX r31=%016llX\n",
                         cur_pc, insn, op, rd, ra, rb,
                         static_cast<uint32_t>(cpu.gpr[3] + static_cast<uint32_t>(sext16(insn))),
                         static_cast<uint32_t>(cpu.gpr[4]), source_word, source_ok ? 1 : 0,
                         static_cast<unsigned long long>(cpu.gpr[3]),
                         static_cast<unsigned long long>(cpu.gpr[4]), static_cast<unsigned long long>(cpu.gpr[5]),
                         static_cast<unsigned long long>(cpu.gpr[6]), static_cast<unsigned long long>(cpu.gpr[7]),
                         static_cast<unsigned long long>(cpu.gpr[8]), static_cast<unsigned long long>(cpu.gpr[9]),
                         static_cast<unsigned long long>(cpu.gpr[10]), static_cast<unsigned long long>(cpu.gpr[11]),
                         static_cast<unsigned long long>(cpu.gpr[12]), static_cast<unsigned long long>(cpu.gpr[26]),
                         static_cast<unsigned long long>(cpu.gpr[30]), static_cast<unsigned long long>(cpu.gpr[31]));
        }

        if (cur_pc == 0x82A7DA6CU && cpu.gpr[7] == 0x70153003U) {
            uint32_t src0 = 0, src4 = 0, src8 = 0, src12 = 0;
            const uint32_t src = static_cast<uint32_t>(cpu.gpr[4]);
            mem.read_be32(src, src0); mem.read_be32(src + 4U, src4);
            mem.read_be32(src + 8U, src8); mem.read_be32(src + 12U, src12);
            uint32_t item[4]{};
            for (uint32_t i = 0; i < 4; ++i) mem.read_be32(src - 16U + i * 4U, item[i]);
            std::fprintf(stderr, "[DIAG-NODE-BUILD] PC=%08X insn=%08X r3=%08X r4=%08X r7=%08X r8=%08X r9=%08X prior_item=%08X %08X %08X %08X current=[%08X %08X %08X %08X]\n",
                         cur_pc, insn, static_cast<uint32_t>(cpu.gpr[3]), src, static_cast<uint32_t>(cpu.gpr[7]),
                         static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                         item[0], item[1], item[2], item[3], src0, src4, src8, src12);
        }

        if (cur_pc == 0x829EDE0CU && cpu.gpr[7] == 0x102A1101U) {
            std::fprintf(stderr, "[DIAG-SHADER-USE] r7=%08X r9=%08X r10=%08X r11=%08X r26=%08X r29=%08X r30=%08X r31=%08X\n",
                         static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[9]),
                         static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                         static_cast<uint32_t>(cpu.gpr[26]), static_cast<uint32_t>(cpu.gpr[29]),
                         static_cast<uint32_t>(cpu.gpr[30]), static_cast<uint32_t>(cpu.gpr[31]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x40U, 17U))
                std::fprintf(stderr, "[DIAG-SHADER-CODE] %s\n", line.c_str());
        }

        if (cur_pc == 0x829EDF48U || cur_pc == 0x829EDF54U) {
            uint32_t dst_word = 0;
            uint32_t src_word = 0;
            const bool dst_readable = mem.read_be32(static_cast<uint32_t>(cpu.gpr[3]), dst_word);
            const bool src_readable = mem.read_be32(static_cast<uint32_t>(cpu.gpr[4]), src_word);
            std::fprintf(stderr, "[DIAG-RECURSE] PC=%08X r3=%08X mapped=%d word=%08X r4=%08X mapped=%d word=%08X r5=%08X r28=%016llX r29=%016llX r30=%016llX r31=%016llX\n",
                         cur_pc, static_cast<uint32_t>(cpu.gpr[3]), dst_readable ? 1 : 0, dst_word,
                         static_cast<uint32_t>(cpu.gpr[4]), src_readable ? 1 : 0, src_word, static_cast<uint32_t>(cpu.gpr[5]),
                         static_cast<unsigned long long>(cpu.gpr[28]), static_cast<unsigned long long>(cpu.gpr[29]),
                         static_cast<unsigned long long>(cpu.gpr[30]), static_cast<unsigned long long>(cpu.gpr[31]));
        }

        if (cur_pc == 0x82A48504U || cur_pc == 0x82A48564U) {
            std::fprintf(stderr, "[DIAG-CALLER] PC=%08X insn=%08X r3=%016llX r4=%016llX r10=%016llX r11=%016llX r24=%016llX r28=%016llX r29=%016llX r30=%016llX r31=%016llX\n",
                         cur_pc, insn, static_cast<unsigned long long>(cpu.gpr[3]), static_cast<unsigned long long>(cpu.gpr[4]),
                         static_cast<unsigned long long>(cpu.gpr[10]), static_cast<unsigned long long>(cpu.gpr[11]),
                         static_cast<unsigned long long>(cpu.gpr[24]), static_cast<unsigned long long>(cpu.gpr[28]),
                         static_cast<unsigned long long>(cpu.gpr[29]), static_cast<unsigned long long>(cpu.gpr[30]),
                         static_cast<unsigned long long>(cpu.gpr[31]));
        }

        if ((cur_pc == 0x829EDE0CU || cur_pc == 0x829EDE10U || cur_pc == 0x829EDE20U ||
             cur_pc == 0x829EDE2CU || cur_pc == 0x829EDE30U || cur_pc == 0x829EDE34U ||
             cur_pc == 0x829EDE38U) && cpu.gpr[7] == 0x102A1101U) {
            std::fprintf(stderr, "[DIAG-INDEX] PC=%08X r7=%016llX r8=%016llX r9=%016llX r11=%016llX r26=%016llX r29=%016llX r30=%016llX\n",
                         cur_pc, static_cast<unsigned long long>(cpu.gpr[7]), static_cast<unsigned long long>(cpu.gpr[8]),
                         static_cast<unsigned long long>(cpu.gpr[9]), static_cast<unsigned long long>(cpu.gpr[11]),
                         static_cast<unsigned long long>(cpu.gpr[26]), static_cast<unsigned long long>(cpu.gpr[29]),
                         static_cast<unsigned long long>(cpu.gpr[30]));
        }

        if (cur_pc == 0x82A7DA64U && cpu.gpr[3] == 0x6017C04CU) {
            std::fprintf(stderr, "[DIAG-STORE] PC=%08X insn=%08X r0=%016llX r3=%016llX r4=%016llX r5=%016llX r6=%016llX r7=%016llX r8=%016llX r9=%016llX r10=%016llX r11=%016llX r12=%016llX\n",
                         cur_pc, insn, static_cast<unsigned long long>(cpu.gpr[0]), static_cast<unsigned long long>(cpu.gpr[3]), static_cast<unsigned long long>(cpu.gpr[4]),
                         static_cast<unsigned long long>(cpu.gpr[5]), static_cast<unsigned long long>(cpu.gpr[6]),
                         static_cast<unsigned long long>(cpu.gpr[7]), static_cast<unsigned long long>(cpu.gpr[8]),
                         static_cast<unsigned long long>(cpu.gpr[9]), static_cast<unsigned long long>(cpu.gpr[10]),
                         static_cast<unsigned long long>(cpu.gpr[11]), static_cast<unsigned long long>(cpu.gpr[12]));
            for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x20U, 16U)) std::fprintf(stderr, "[DIAG-CODE] %s\n", line.c_str());
        }
#endif

        auto ea_disp = [&](int64_t disp) -> uint32_t {
            uint64_t base = (ra == 0) ? 0ULL : cpu.gpr[ra];
            return static_cast<uint32_t>(base + static_cast<uint64_t>(disp));
        };

        if (active_thread.thread_id >= 43U && cur_pc == 0x3100FFF0U) {
            std::fprintf(stderr, "[T43-EXIT] T%u r3=%08X\n", active_thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]));
        }
        switch (op) {
        case 4: { // VMX128 (lvx128 / stvx128 / stvlx128 / stvrx128)
            uint32_t sub = insn & 0xFC0007F3U;
            // VX128_1 encodes the upper destination bits in instruction bits 0..1.
            // VX128_1 places VD128h in instruction bits 2..3 (not bits 0..1).
            uint32_t vd = (((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5)) & 127U;
            uint32_t uaddr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
            uint32_t addr = uaddr & ~15U;
            if (sub == 0x10000003U) { // lvsl128
                uint8_t shift = static_cast<uint8_t>(uaddr & 15U);
                for (uint32_t i = 0; i < 16; ++i) {
                    cpu.vr[vd][i] = static_cast<uint8_t>(shift + i);
                }
            } else if (sub == 0x10000043U) { // lvsr128
                uint8_t shift = static_cast<uint8_t>(16U - (uaddr & 15U));
                for (uint32_t i = 0; i < 16; ++i) {
                    cpu.vr[vd][i] = static_cast<uint8_t>(shift + i);
                }
            } else if (sub == 0x100000C3U || sub == 0x100002C3U) { // lvx128 / lvxl128
                if (false && cur_pc == 0x823F324CU) {
                    uint8_t diagnostic_bytes[16]{};
                    const bool ok = mem.read_bytes(addr, diagnostic_bytes, 16);
                    std::fprintf(stderr, "[DIAG-SHADER-VECTOR-LOAD] PC=%08X insn=%08X vd=%u ra=%u rb=%u uaddr=%08X addr=%08X ok=%u bytes=",
                                 cur_pc, insn, vd, ra, rb, uaddr, addr, ok ? 1U : 0U);
                    for (uint8_t b : diagnostic_bytes) std::fprintf(stderr, "%02X", b);
                    std::fprintf(stderr, "\n");
                    for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x20U, 28U)) std::fprintf(stderr, "[DIAG-SHADER-BUILDER-CODE] %s\n", line.c_str());
                }
                if (!mem.read_bytes(addr, cpu.vr[vd], 16)) {
                    return on_memory_fault(addr, false, "lvx128");
                }
            } else if (sub == 0x10000403U || sub == 0x10000603U || sub == 0x10000443U || sub == 0x10000643U) { // lvlx128 / lvrx128
                uint32_t off = uaddr & 15U;
                std::memset(cpu.vr[vd], 0, 16);
                if (sub == 0x10000403U || sub == 0x10000603U) { // lvlx128
                    if (!mem.read_bytes(uaddr, cpu.vr[vd], 16U - off)) {
                        return on_memory_fault(uaddr, false, "lvlx128");
                    }
                } else { // lvrx128
                    if (off > 0 && !mem.read_bytes(addr, cpu.vr[vd] + (16U - off), off)) {
                        return on_memory_fault(addr, false, "lvrx128");
                    }
                }
            } else if (sub == 0x10000503U || sub == 0x10000703U || sub == 0x10000543U || sub == 0x10000743U) { // stvlx128 / stvrx128
                uint32_t off = uaddr & 15U;
                if (sub == 0x10000503U || sub == 0x10000703U) { // stvlx128
                    if (!mem.write_bytes(uaddr, cpu.vr[vd], 16U - off)) {
                        return on_memory_fault(uaddr, true, "stvlx128");
                    }
                } else { // stvrx128
                    if (off > 0 && !mem.write_bytes(addr, cpu.vr[vd] + (16U - off), off)) {
                        return on_memory_fault(addr, true, "stvrx128");
                    }
                }
            } else if ((insn & 0x3FU) == 42U) { // AltiVec vsel vd, va, vb, vc
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint32_t vc = (insn >> 6) & 0x1FU;
                for (int i = 0; i < 16; ++i) {
                    uint8_t m = cpu.vr[vc][i];
                    cpu.vr[vreg][i] = static_cast<uint8_t>((cpu.vr[ra][i] & ~m) | (cpu.vr[rb][i] & m));
                }
            } else if ((insn & 0x3FU) == 43U) { // AltiVec vperm vd, va, vb, vc
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint32_t vc = (insn >> 6) & 0x1FU;
                uint8_t out[16];
                for (int i = 0; i < 16; ++i) {
                    uint8_t idx = cpu.vr[vc][i] & 0x1FU;
                    out[i] = (idx < 16) ? cpu.vr[ra][idx] : cpu.vr[rb][idx - 16];
                }
                std::memcpy(cpu.vr[vreg], out, 16);
            } else if ((insn & 0x3FU) == 44U) { // AltiVec vsldoi vd, va, vb, shb
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint32_t shb = (insn >> 6) & 0xFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 16U; ++i) {
                    uint32_t idx = i + shb;
                    out[i] = (idx < 16U) ? cpu.vr[ra][idx] : cpu.vr[rb][idx - 16U];
                }
                std::memcpy(cpu.vr[vreg], out, 16);
            } else if ((insn & 0x7FFU) == 0x34CU) { // AltiVec vspltish vd, simm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint16_t val = static_cast<uint16_t>(simm);
                for (int i = 0; i < 16; i += 2) {
                    cpu.vr[vreg][i] = static_cast<uint8_t>((val >> 8) & 0xFFU);
                    cpu.vr[vreg][i + 1] = static_cast<uint8_t>(val & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x30CU) { // AltiVec vspltisb vd, simm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                std::memset(cpu.vr[vreg], static_cast<uint8_t>(simm & 0xFF), 16);
            } else if ((insn & 0x7FFU) == 0x38CU) { // AltiVec vspltisw vd, simm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint32_t val = static_cast<uint32_t>(simm);
                uint8_t be[4] = {
                    static_cast<uint8_t>((val >> 24) & 0xFFU),
                    static_cast<uint8_t>((val >> 16) & 0xFFU),
                    static_cast<uint8_t>((val >> 8) & 0xFFU),
                    static_cast<uint8_t>(val & 0xFFU)
                };
                for (int w = 0; w < 4; ++w) {
                    std::memcpy(cpu.vr[vreg] + w * 4, be, 4);
                }
            } else if ((insn & 0x7FFU) == 0x4C4U) { // vxor
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = cpu.vr[ra][i] ^ cpu.vr[rb][i];
            } else if ((insn & 0x7FFU) == 0x484U) { // vor
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = cpu.vr[ra][i] | cpu.vr[rb][i];
            } else if ((insn & 0x7FFU) == 0x004U || (insn & 0x7FFU) == 0x104U ||
                       (insn & 0x7FFU) == 0x204U || (insn & 0x7FFU) == 0x304U) { // vrlb / vslb / vsrb / vsrab
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) {
                    const uint8_t a = cpu.vr[ra][i];
                    const uint32_t sh = cpu.vr[rb][i] & 7U;
                    if (xo == 0x004U) cpu.vr[vreg][i] = sh ? static_cast<uint8_t>((a << sh) | (a >> (8U - sh))) : a;
                    else if (xo == 0x104U) cpu.vr[vreg][i] = static_cast<uint8_t>(a << sh);
                    else if (xo == 0x204U) cpu.vr[vreg][i] = static_cast<uint8_t>(a >> sh);
                    else cpu.vr[vreg][i] = static_cast<uint8_t>(static_cast<int8_t>(a) >> sh);
                }
            } else if ((insn & 0x7FFU) == 0x044U || (insn & 0x7FFU) == 0x144U ||
                       (insn & 0x7FFU) == 0x244U || (insn & 0x7FFU) == 0x344U) { // vrlh / vslh / vsrh / vsrah
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; i += 2) {
                    const uint16_t a = (static_cast<uint16_t>(cpu.vr[ra][i]) << 8) | cpu.vr[ra][i + 1];
                    const uint32_t sh = cpu.vr[rb][i + 1] & 15U;
                    uint16_t res = 0;
                    if (xo == 0x044U) res = sh ? static_cast<uint16_t>((a << sh) | (a >> (16U - sh))) : a;
                    else if (xo == 0x144U) res = static_cast<uint16_t>(a << sh);
                    else if (xo == 0x244U) res = static_cast<uint16_t>(a >> sh);
                    else res = static_cast<uint16_t>(static_cast<int16_t>(a) >> sh);
                    cpu.vr[vreg][i] = static_cast<uint8_t>(res >> 8);
                    cpu.vr[vreg][i + 1] = static_cast<uint8_t>(res & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x084U || (insn & 0x7FFU) == 0x184U ||
                       (insn & 0x7FFU) == 0x284U || (insn & 0x7FFU) == 0x384U) { // vrlw / vslw / vsrw / vsraw
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; i += 4) {
                    const uint32_t a = (static_cast<uint32_t>(cpu.vr[ra][i]) << 24) |
                                       (static_cast<uint32_t>(cpu.vr[ra][i + 1]) << 16) |
                                       (static_cast<uint32_t>(cpu.vr[ra][i + 2]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[ra][i + 3]);
                    const uint32_t sh = cpu.vr[rb][i + 3] & 31U;
                    uint32_t res = 0;
                    if (xo == 0x084U) res = sh ? ((a << sh) | (a >> (32U - sh))) : a;
                    else if (xo == 0x184U) res = a << sh;
                    else if (xo == 0x284U) res = a >> sh;
                    else res = static_cast<uint32_t>(static_cast<int32_t>(a) >> sh);
                    cpu.vr[vreg][i + 0] = static_cast<uint8_t>(res >> 24);
                    cpu.vr[vreg][i + 1] = static_cast<uint8_t>(res >> 16);
                    cpu.vr[vreg][i + 2] = static_cast<uint8_t>(res >> 8);
                    cpu.vr[vreg][i + 3] = static_cast<uint8_t>(res & 0xFFU);
                }
            } else if ((insn & 0x3FU) == 0x2EU || (insn & 0x3FU) == 0x2FU) { // vmaddfp: VA*VC+VB, vnmsubfp: -(VA*VC-VB)
                const bool is_nmsub = ((insn & 0x3FU) == 0x2FU);
                const uint32_t vd = (insn >> 21) & 0x1FU;
                const uint32_t va = (insn >> 16) & 0x1FU;
                const uint32_t vb = (insn >> 11) & 0x1FU;
                const uint32_t vc = (insn >> 6) & 0x1FU;
                for (uint32_t lane = 0; lane < 4; ++lane) {
                    const uint32_t off = lane * 4U;
                    uint32_t a_bits = (static_cast<uint32_t>(cpu.vr[va][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[va][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[va][off + 2U]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[va][off + 3U]);
                    uint32_t b_bits = (static_cast<uint32_t>(cpu.vr[vb][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[vb][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[vb][off + 2U]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[vb][off + 3U]);
                    uint32_t c_bits = (static_cast<uint32_t>(cpu.vr[vc][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[vc][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[vc][off + 2U]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[vc][off + 3U]);
                    float a, b, c;
                    std::memcpy(&a, &a_bits, sizeof(a));
                    std::memcpy(&b, &b_bits, sizeof(b));
                    std::memcpy(&c, &c_bits, sizeof(c));
                    const float result = is_nmsub ? -std::fma(a, c, -b) : std::fma(a, c, b);
                    uint32_t result_bits;
                    std::memcpy(&result_bits, &result, sizeof(result_bits));
                    cpu.vr[vd][off] = static_cast<uint8_t>(result_bits >> 24);
                    cpu.vr[vd][off + 1U] = static_cast<uint8_t>(result_bits >> 16);
                    cpu.vr[vd][off + 2U] = static_cast<uint8_t>(result_bits >> 8);
                    cpu.vr[vd][off + 3U] = static_cast<uint8_t>(result_bits);
                }
            } else if ((insn & 0x3FU) == 0x22U) { // vmladduhm: low unsigned halfword product + VC, modulo 16 bits
                const uint32_t vd = (insn >> 21) & 0x1FU;
                const uint32_t va = (insn >> 16) & 0x1FU;
                const uint32_t vb = (insn >> 11) & 0x1FU;
                const uint32_t vc = (insn >> 6) & 0x1FU;
                for (uint32_t lane = 0; lane < 8; ++lane) {
                    const uint32_t off = lane * 2U;
                    const uint32_t a = (static_cast<uint32_t>(cpu.vr[va][off]) << 8) | cpu.vr[va][off + 1U];
                    const uint32_t b = (static_cast<uint32_t>(cpu.vr[vb][off]) << 8) | cpu.vr[vb][off + 1U];
                    const uint32_t c = (static_cast<uint32_t>(cpu.vr[vc][off]) << 8) | cpu.vr[vc][off + 1U];
                    const uint16_t result = static_cast<uint16_t>(a * b + c);
                    cpu.vr[vd][off] = static_cast<uint8_t>(result >> 8);
                    cpu.vr[vd][off + 1U] = static_cast<uint8_t>(result);
                }
            } else if (sub == 0x10000183U) { // stvewx128
                const uint32_t ea = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                const uint32_t aligned_ea = ea & ~3U;
                const uint32_t lane = (ea & 15U) >> 2;
                const uint32_t off = lane * 4U;
                const uint32_t value = (static_cast<uint32_t>(cpu.vr[vd][off]) << 24) |
                                       (static_cast<uint32_t>(cpu.vr[vd][off + 1U]) << 16) |
                                       (static_cast<uint32_t>(cpu.vr[vd][off + 2U]) << 8) |
                                        static_cast<uint32_t>(cpu.vr[vd][off + 3U]);
                if (!mem.write_be32(aligned_ea, value)) {
                    return on_memory_fault(aligned_ea, true, "stvewx128");
                }
            } else if ((insn & 0x7FFU) == 0x20CU) { // vspltb vd, vb, uimm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint8_t val = cpu.vr[rb][ra & 15U];
                std::memset(cpu.vr[vreg], val, 16);
            } else if ((insn & 0x7FFU) == 0x24CU) { // vsplth vd, vb, uimm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint32_t idx = (ra & 7U) * 2U;
                for (int i = 0; i < 16; i += 2) {
                    cpu.vr[vreg][i] = cpu.vr[rb][idx];
                    cpu.vr[vreg][i + 1] = cpu.vr[rb][idx + 1];
                }
            } else if ((insn & 0x7FFU) == 0x28CU) { // vspltw vd, vb, uimm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                uint32_t idx = (ra & 3U) * 4U;
                for (int i = 0; i < 16; i += 4) {
                    std::memcpy(cpu.vr[vreg] + i, cpu.vr[rb] + idx, 4);
                }
            } else if ((insn & 0x7FFU) == 0x00CU || (insn & 0x7FFU) == 0x04CU || (insn & 0x7FFU) == 0x08CU ||
                       (insn & 0x7FFU) == 0x10CU || (insn & 0x7FFU) == 0x14CU || (insn & 0x7FFU) == 0x18CU) { // vmrgh*/vmrgl*
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t elem_size = ((xo & 0xC0U) == 0x00U) ? 1U : (((xo & 0xC0U) == 0x40U) ? 2U : 4U);
                const uint32_t base = (xo & 0x100U) ? 8U : 0U;
                const uint32_t count = 8U / elem_size;
                uint8_t out[16];
                for (uint32_t i = 0; i < count; ++i) {
                    std::memcpy(out + i * elem_size * 2U, cpu.vr[ra] + base + i * elem_size, elem_size);
                    std::memcpy(out + i * elem_size * 2U + elem_size, cpu.vr[rb] + base + i * elem_size, elem_size);
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if ((insn & 0x7FFU) == 0x404U) { // vand
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = cpu.vr[ra][i] & cpu.vr[rb][i];
            } else if ((insn & 0x3FFU) == 0x006U || (insn & 0x3FFU) == 0x046U || (insn & 0x3FFU) == 0x086U ||
                       (insn & 0x3FFU) == 0x206U || (insn & 0x3FFU) == 0x246U || (insn & 0x3FFU) == 0x286U ||
                       (insn & 0x3FFU) == 0x306U || (insn & 0x3FFU) == 0x346U || (insn & 0x3FFU) == 0x386U ||
                       (insn & 0x3FFU) == 0x0C6U || (insn & 0x3FFU) == 0x1C6U || (insn & 0x3FFU) == 0x2C6U) { // vcmp*
                const uint32_t xo = insn & 0x3FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                bool all_true = true, all_false = true;
                const uint32_t elem_size = ((xo & 0xC0U) == 0x00U) ? 1U : (((xo & 0xC0U) == 0x40U) ? 2U : 4U);
                for (uint32_t off = 0; off < 16U; off += elem_size) {
                    bool cond = false;
                    if (elem_size == 1U) {
                        const uint8_t a = cpu.vr[ra][off], b = cpu.vr[rb][off];
                        if (xo == 0x006U) cond = (a == b);
                        else if (xo == 0x206U) cond = (a > b);
                        else cond = (static_cast<int8_t>(a) > static_cast<int8_t>(b));
                    } else if (elem_size == 2U) {
                        const uint16_t a = (static_cast<uint16_t>(cpu.vr[ra][off]) << 8) | cpu.vr[ra][off + 1U];
                        const uint16_t b = (static_cast<uint16_t>(cpu.vr[rb][off]) << 8) | cpu.vr[rb][off + 1U];
                        if (xo == 0x046U) cond = (a == b);
                        else if (xo == 0x246U) cond = (a > b);
                        else cond = (static_cast<int16_t>(a) > static_cast<int16_t>(b));
                    } else {
                        const uint32_t a = (static_cast<uint32_t>(cpu.vr[ra][off]) << 24) |
                                           (static_cast<uint32_t>(cpu.vr[ra][off + 1U]) << 16) |
                                           (static_cast<uint32_t>(cpu.vr[ra][off + 2U]) << 8) |
                                           static_cast<uint32_t>(cpu.vr[ra][off + 3U]);
                        const uint32_t b = (static_cast<uint32_t>(cpu.vr[rb][off]) << 24) |
                                           (static_cast<uint32_t>(cpu.vr[rb][off + 1U]) << 16) |
                                           (static_cast<uint32_t>(cpu.vr[rb][off + 2U]) << 8) |
                                           static_cast<uint32_t>(cpu.vr[rb][off + 3U]);
                        if (xo == 0x086U) cond = (a == b);
                        else if (xo == 0x286U) cond = (a > b);
                        else if (xo == 0x386U) cond = (static_cast<int32_t>(a) > static_cast<int32_t>(b));
                        else {
                            float fa = 0.0f, fb = 0.0f;
                            std::memcpy(&fa, &a, 4);
                            std::memcpy(&fb, &b, 4);
                            if (xo == 0x0C6U) cond = (fa == fb);
                            else if (xo == 0x1C6U) cond = (fa >= fb);
                            else cond = (fa > fb);
                        }
                    }
                    std::memset(cpu.vr[vreg] + off, cond ? 0xFF : 0x00, elem_size);
                    all_true &= cond;
                    all_false &= !cond;
                }
                if (insn & 0x400U) {
                    uint32_t cr6 = all_true ? 0x8U : (all_false ? 0x2U : 0x0U);
                    cpu.cr = (cpu.cr & ~(0xFU << 4)) | (cr6 << 4);
                }
            } else if ((insn & 0x7FFU) == 0x200U) { // vaddubs
                for (uint32_t i = 0; i < 16U; ++i) {
                    const uint32_t sum = static_cast<uint32_t>(cpu.vr[ra][i]) + cpu.vr[rb][i];
                    cpu.vr[rd][i] = static_cast<uint8_t>(std::min(sum, 255U));
                }
            } else if ((insn & 0x7FFU) == 0x402U || (insn & 0x7FFU) == 0x502U ||
                       (insn & 0x7FFU) == 0x002U || (insn & 0x7FFU) == 0x102U ||
                       (insn & 0x7FFU) == 0x202U || (insn & 0x7FFU) == 0x302U) { // vavgub/sb, vmaxub/sb, vminub/sb
                const uint32_t xo = insn & 0x7FFU;
                for (uint32_t i = 0; i < 16U; ++i) {
                    if (xo == 0x402U) cpu.vr[rd][i] = static_cast<uint8_t>((static_cast<uint32_t>(cpu.vr[ra][i]) + cpu.vr[rb][i] + 1U) >> 1);
                    else if (xo == 0x502U) cpu.vr[rd][i] = static_cast<uint8_t>(static_cast<int8_t>((static_cast<int32_t>(static_cast<int8_t>(cpu.vr[ra][i])) + static_cast<int8_t>(cpu.vr[rb][i]) + 1) >> 1));
                    else if (xo == 0x002U) cpu.vr[rd][i] = std::max(cpu.vr[ra][i], cpu.vr[rb][i]);
                    else if (xo == 0x102U) cpu.vr[rd][i] = static_cast<uint8_t>(std::max(static_cast<int8_t>(cpu.vr[ra][i]), static_cast<int8_t>(cpu.vr[rb][i])));
                    else if (xo == 0x202U) cpu.vr[rd][i] = std::min(cpu.vr[ra][i], cpu.vr[rb][i]);
                    else cpu.vr[rd][i] = static_cast<uint8_t>(std::min(static_cast<int8_t>(cpu.vr[ra][i]), static_cast<int8_t>(cpu.vr[rb][i])));
                }
            } else if ((insn & 0x7FFU) == 0x442U || (insn & 0x7FFU) == 0x542U ||
                       (insn & 0x7FFU) == 0x042U || (insn & 0x7FFU) == 0x142U ||
                       (insn & 0x7FFU) == 0x242U || (insn & 0x7FFU) == 0x342U) { // vavguh/sh, vmaxuh/sh, vminuh/sh
                const uint32_t xo = insn & 0x7FFU;
                for (uint32_t i = 0; i < 16U; i += 2U) {
                    const uint16_t au = (static_cast<uint16_t>(cpu.vr[ra][i]) << 8) | cpu.vr[ra][i + 1U];
                    const uint16_t bu = (static_cast<uint16_t>(cpu.vr[rb][i]) << 8) | cpu.vr[rb][i + 1U];
                    const int16_t as = static_cast<int16_t>(au), bs = static_cast<int16_t>(bu);
                    uint16_t r = 0;
                    if (xo == 0x442U) r = static_cast<uint16_t>((static_cast<uint32_t>(au) + bu + 1U) >> 1);
                    else if (xo == 0x542U) r = static_cast<uint16_t>(static_cast<int16_t>((static_cast<int32_t>(as) + bs + 1) >> 1));
                    else if (xo == 0x042U) r = std::max(au, bu);
                    else if (xo == 0x142U) r = static_cast<uint16_t>(std::max(as, bs));
                    else if (xo == 0x242U) r = std::min(au, bu);
                    else r = static_cast<uint16_t>(std::min(as, bs));
                    cpu.vr[rd][i] = static_cast<uint8_t>(r >> 8);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(r & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x482U || (insn & 0x7FFU) == 0x582U ||
                       (insn & 0x7FFU) == 0x082U || (insn & 0x7FFU) == 0x182U ||
                       (insn & 0x7FFU) == 0x282U || (insn & 0x7FFU) == 0x382U) { // vavguw/sw, vmaxuw/sw, vminuw/sw
                const uint32_t xo = insn & 0x7FFU;
                for (uint32_t i = 0; i < 16U; i += 4U) {
                    const uint32_t au = (static_cast<uint32_t>(cpu.vr[ra][i]) << 24) | (static_cast<uint32_t>(cpu.vr[ra][i + 1U]) << 16) |
                                        (static_cast<uint32_t>(cpu.vr[ra][i + 2U]) << 8) | cpu.vr[ra][i + 3U];
                    const uint32_t bu = (static_cast<uint32_t>(cpu.vr[rb][i]) << 24) | (static_cast<uint32_t>(cpu.vr[rb][i + 1U]) << 16) |
                                        (static_cast<uint32_t>(cpu.vr[rb][i + 2U]) << 8) | cpu.vr[rb][i + 3U];
                    const int32_t as = static_cast<int32_t>(au), bs = static_cast<int32_t>(bu);
                    uint32_t r = 0;
                    if (xo == 0x482U) r = static_cast<uint32_t>((static_cast<uint64_t>(au) + bu + 1ULL) >> 1);
                    else if (xo == 0x582U) r = static_cast<uint32_t>(static_cast<int32_t>((static_cast<int64_t>(as) + bs + 1LL) >> 1));
                    else if (xo == 0x082U) r = std::max(au, bu);
                    else if (xo == 0x182U) r = static_cast<uint32_t>(std::max(as, bs));
                    else if (xo == 0x282U) r = std::min(au, bu);
                    else r = static_cast<uint32_t>(std::min(as, bs));
                    cpu.vr[rd][i] = static_cast<uint8_t>(r >> 24);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(r >> 16);
                    cpu.vr[rd][i + 2U] = static_cast<uint8_t>(r >> 8);
                    cpu.vr[rd][i + 3U] = static_cast<uint8_t>(r & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x300U) { // vaddsbs
                for (uint32_t i = 0; i < 16U; ++i) {
                    const int32_t a = static_cast<int8_t>(cpu.vr[ra][i]);
                    const int32_t b = static_cast<int8_t>(cpu.vr[rb][i]);
                    cpu.vr[rd][i] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(a + b, -128, 127)));
                }
            } else if ((insn & 0x7FFU) == 0x700U) { // vsubsbs
                for (uint32_t i = 0; i < 16U; ++i) {
                    const int32_t a = static_cast<int8_t>(cpu.vr[ra][i]);
                    const int32_t b = static_cast<int8_t>(cpu.vr[rb][i]);
                    cpu.vr[rd][i] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(a - b, -128, 127)));
                }
            } else if ((insn & 0x7FFU) == 0x600U) { // vsububs
                for (uint32_t i = 0; i < 16U; ++i) {
                    const int32_t d = static_cast<int32_t>(cpu.vr[ra][i]) - static_cast<int32_t>(cpu.vr[rb][i]);
                    cpu.vr[rd][i] = static_cast<uint8_t>(std::clamp(d, 0, 255));
                }
            } else if ((insn & 0x7FFU) == 0x340U || (insn & 0x7FFU) == 0x740U) { // vaddshs / vsubshs
                const bool is_sub = ((insn & 0x7FFU) == 0x740U);
                for (uint32_t i = 0; i < 16U; i += 2U) {
                    const int32_t a = static_cast<int16_t>((static_cast<uint16_t>(cpu.vr[ra][i]) << 8) | cpu.vr[ra][i + 1U]);
                    const int32_t b = static_cast<int16_t>((static_cast<uint16_t>(cpu.vr[rb][i]) << 8) | cpu.vr[rb][i + 1U]);
                    const int32_t r = std::clamp(is_sub ? (a - b) : (a + b), -32768, 32767);
                    const uint16_t u = static_cast<uint16_t>(static_cast<int16_t>(r));
                    cpu.vr[rd][i] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x240U || (insn & 0x7FFU) == 0x640U) { // vadduhs / vsubuhs
                const bool is_sub = ((insn & 0x7FFU) == 0x640U);
                for (uint32_t i = 0; i < 16U; i += 2U) {
                    const int32_t a = static_cast<int32_t>((static_cast<uint32_t>(cpu.vr[ra][i]) << 8) | cpu.vr[ra][i + 1U]);
                    const int32_t b = static_cast<int32_t>((static_cast<uint32_t>(cpu.vr[rb][i]) << 8) | cpu.vr[rb][i + 1U]);
                    const uint16_t u = static_cast<uint16_t>(std::clamp(is_sub ? (a - b) : (a + b), 0, 65535));
                    cpu.vr[rd][i] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x000U || (insn & 0x7FFU) == 0x400U) { // vaddubm / vsububm
                const bool is_sub = ((insn & 0x7FFU) == 0x400U);
                for (uint32_t i = 0; i < 16U; ++i) {
                    cpu.vr[rd][i] = is_sub
                        ? static_cast<uint8_t>(cpu.vr[ra][i] - cpu.vr[rb][i])
                        : static_cast<uint8_t>(cpu.vr[ra][i] + cpu.vr[rb][i]);
                }
            } else if ((insn & 0x7FFU) == 0x040U || (insn & 0x7FFU) == 0x440U) { // vadduhm / vsubuhm
                const bool is_sub = ((insn & 0x7FFU) == 0x440U);
                for (uint32_t i = 0; i < 16U; i += 2U) {
                    const uint16_t a = (static_cast<uint16_t>(cpu.vr[ra][i]) << 8) | cpu.vr[ra][i + 1U];
                    const uint16_t b = (static_cast<uint16_t>(cpu.vr[rb][i]) << 8) | cpu.vr[rb][i + 1U];
                    const uint16_t u = is_sub ? static_cast<uint16_t>(a - b) : static_cast<uint16_t>(a + b);
                    cpu.vr[rd][i] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x080U || (insn & 0x7FFU) == 0x480U ||
                       (insn & 0x7FFU) == 0x280U || (insn & 0x7FFU) == 0x680U ||
                       (insn & 0x7FFU) == 0x380U || (insn & 0x7FFU) == 0x780U) { // vadduwm/vsubuwm/vadduws/vsubuws/vaddsws/vsubsws
                const uint32_t xo = insn & 0x7FFU;
                const bool is_sub = (xo & 0x400U) != 0U;
                for (uint32_t i = 0; i < 16U; i += 4U) {
                    const uint32_t a = (static_cast<uint32_t>(cpu.vr[ra][i]) << 24) |
                                       (static_cast<uint32_t>(cpu.vr[ra][i + 1U]) << 16) |
                                       (static_cast<uint32_t>(cpu.vr[ra][i + 2U]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[ra][i + 3U]);
                    const uint32_t b = (static_cast<uint32_t>(cpu.vr[rb][i]) << 24) |
                                       (static_cast<uint32_t>(cpu.vr[rb][i + 1U]) << 16) |
                                       (static_cast<uint32_t>(cpu.vr[rb][i + 2U]) << 8) |
                                       static_cast<uint32_t>(cpu.vr[rb][i + 3U]);
                    uint32_t u = 0;
                    if (xo == 0x080U || xo == 0x480U) { // modulo
                        u = is_sub ? (a - b) : (a + b);
                    } else if (xo == 0x280U || xo == 0x680U) { // unsigned saturate
                        const int64_t r = is_sub ? (static_cast<int64_t>(a) - b) : (static_cast<int64_t>(a) + b);
                        u = static_cast<uint32_t>(std::clamp<int64_t>(r, 0, 0xFFFFFFFFLL));
                    } else { // signed saturate (0x380 / 0x780)
                        const int64_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
                        const int64_t r = is_sub ? (sa - sb) : (sa + sb);
                        u = static_cast<uint32_t>(static_cast<int32_t>(std::clamp<int64_t>(r, -2147483648LL, 2147483647LL)));
                    }
                    cpu.vr[rd][i + 0U] = static_cast<uint8_t>(u >> 24);
                    cpu.vr[rd][i + 1U] = static_cast<uint8_t>(u >> 16);
                    cpu.vr[rd][i + 2U] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i + 3U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x20EU || (insn & 0x7FFU) == 0x28EU) { // vupkhsb / vupklsb
                const uint32_t base = ((insn & 0x7FFU) == 0x20EU) ? 0U : 8U;
                uint8_t src[16];
                std::memcpy(src, cpu.vr[rb], 16);
                for (uint32_t i = 0; i < 8U; ++i) {
                    const int16_t v = static_cast<int16_t>(static_cast<int8_t>(src[base + i]));
                    const uint16_t u = static_cast<uint16_t>(v);
                    cpu.vr[rd][i * 2U] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i * 2U + 1U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x24EU || (insn & 0x7FFU) == 0x2CEU) { // vupkhsh / vupklsh
                const uint32_t base = ((insn & 0x7FFU) == 0x24EU) ? 0U : 8U;
                uint8_t src[16];
                std::memcpy(src, cpu.vr[rb], 16);
                for (uint32_t i = 0; i < 4U; ++i) {
                    const uint32_t off = base + i * 2U;
                    const int32_t v = static_cast<int32_t>(static_cast<int16_t>(
                        (static_cast<uint16_t>(src[off]) << 8) | src[off + 1U]));
                    const uint32_t u = static_cast<uint32_t>(v);
                    cpu.vr[rd][i * 4U + 0U] = static_cast<uint8_t>(u >> 24);
                    cpu.vr[rd][i * 4U + 1U] = static_cast<uint8_t>(u >> 16);
                    cpu.vr[rd][i * 4U + 2U] = static_cast<uint8_t>(u >> 8);
                    cpu.vr[rd][i * 4U + 3U] = static_cast<uint8_t>(u & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x00EU || (insn & 0x7FFU) == 0x08EU ||
                       (insn & 0x7FFU) == 0x10EU || (insn & 0x7FFU) == 0x18EU) { // vpk{u,s}hu{m,s} / vpkshss
                const uint32_t xo = insn & 0x7FFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 16U; ++i) {
                    const uint8_t* s = (i < 8U) ? cpu.vr[ra] : cpu.vr[rb];
                    const uint32_t off = (i & 7U) * 2U;
                    const uint16_t raw = (static_cast<uint16_t>(s[off]) << 8) | s[off + 1U];
                    if (xo == 0x00EU) { // vpkuhum
                        out[i] = static_cast<uint8_t>(raw & 0xFFU);
                    } else if (xo == 0x08EU) { // vpkuhus
                        out[i] = static_cast<uint8_t>(raw > 255U ? 255U : raw);
                    } else if (xo == 0x10EU) { // vpkshus
                        const int32_t sv = static_cast<int16_t>(raw);
                        out[i] = static_cast<uint8_t>(std::clamp(sv, 0, 255));
                    } else { // vpkshss (0x18E)
                        const int32_t sv = static_cast<int16_t>(raw);
                        out[i] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp(sv, -128, 127)));
                    }
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if ((insn & 0x7FFU) == 0x04EU || (insn & 0x7FFU) == 0x0CEU ||
                       (insn & 0x7FFU) == 0x14EU || (insn & 0x7FFU) == 0x1CEU) { // vpk{u,s}wu{m,s} / vpkswss
                const uint32_t xo = insn & 0x7FFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 8U; ++i) {
                    const uint8_t* s = (i < 4U) ? cpu.vr[ra] : cpu.vr[rb];
                    const uint32_t off = (i & 3U) * 4U;
                    const uint32_t raw = (static_cast<uint32_t>(s[off]) << 24) |
                                         (static_cast<uint32_t>(s[off + 1U]) << 16) |
                                         (static_cast<uint32_t>(s[off + 2U]) << 8) |
                                         static_cast<uint32_t>(s[off + 3U]);
                    uint16_t h = 0;
                    if (xo == 0x04EU) { // vpkuwum
                        h = static_cast<uint16_t>(raw & 0xFFFFU);
                    } else if (xo == 0x0CEU) { // vpkuwus
                        h = static_cast<uint16_t>(raw > 65535U ? 65535U : raw);
                    } else if (xo == 0x14EU) { // vpkswus
                        const int32_t sv = static_cast<int32_t>(raw);
                        h = static_cast<uint16_t>(std::clamp(sv, 0, 65535));
                    } else { // vpkswss (0x1CE)
                        const int32_t sv = static_cast<int32_t>(raw);
                        h = static_cast<uint16_t>(static_cast<int16_t>(std::clamp(sv, -32768, 32767)));
                    }
                    out[i * 2U] = static_cast<uint8_t>(h >> 8);
                    out[i * 2U + 1U] = static_cast<uint8_t>(h & 0xFFU);
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if ((insn & 0x7FFU) == 0x30AU || (insn & 0x7FFU) == 0x34AU ||
                       (insn & 0x7FFU) == 0x38AU || (insn & 0x7FFU) == 0x3CAU) { // vcfux / vcfsx / vctuxs / vctsxs
                const uint32_t xo = insn & 0x7FFU;
                const int uimm = static_cast<int>((insn >> 16) & 0x1FU);
                uint8_t out[16];
                for (uint32_t i = 0; i < 4U; ++i) {
                    const uint32_t off = i * 4U;
                    const uint32_t raw = (static_cast<uint32_t>(cpu.vr[rb][off]) << 24) |
                                         (static_cast<uint32_t>(cpu.vr[rb][off + 1U]) << 16) |
                                         (static_cast<uint32_t>(cpu.vr[rb][off + 2U]) << 8) |
                                         static_cast<uint32_t>(cpu.vr[rb][off + 3U]);
                    uint32_t res = 0;
                    if (xo == 0x30AU || xo == 0x34AU) {
                        const float f = (xo == 0x30AU)
                            ? (static_cast<float>(raw) * std::ldexp(1.0f, -uimm))
                            : (static_cast<float>(static_cast<int32_t>(raw)) * std::ldexp(1.0f, -uimm));
                        std::memcpy(&res, &f, 4);
                    } else {
                        float f = 0.0f;
                        std::memcpy(&f, &raw, 4);
                        if (!std::isnan(f)) {
                            const double scaled = static_cast<double>(f) * std::ldexp(1.0, uimm);
                            if (xo == 0x38AU) { // vctuxs
                                if (scaled <= 0.0) res = 0U;
                                else if (scaled >= 4294967295.0) res = 0xFFFFFFFFU;
                                else res = static_cast<uint32_t>(scaled);
                            } else { // vctsxs (0x3CA)
                                if (scaled <= -2147483648.0) res = 0x80000000U;
                                else if (scaled >= 2147483647.0) res = 0x7FFFFFFFU;
                                else res = static_cast<uint32_t>(static_cast<int32_t>(scaled));
                            }
                        }
                    }
                    out[off + 0U] = static_cast<uint8_t>(res >> 24);
                    out[off + 1U] = static_cast<uint8_t>(res >> 16);
                    out[off + 2U] = static_cast<uint8_t>(res >> 8);
                    out[off + 3U] = static_cast<uint8_t>(res & 0xFFU);
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if ((insn & 0x7FFU) == 0x00AU || (insn & 0x7FFU) == 0x04AU ||
                       (insn & 0x7FFU) == 0x40AU || (insn & 0x7FFU) == 0x44AU) { // vaddfp / vsubfp / vmaxfp / vminfp
                const uint32_t xo = insn & 0x7FFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 4U; ++i) {
                    const uint32_t off = i * 4U;
                    float fa = 0.0f, fb = 0.0f;
                    uint32_t ra_raw = (static_cast<uint32_t>(cpu.vr[ra][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[ra][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[ra][off + 2U]) << 8) |
                                      static_cast<uint32_t>(cpu.vr[ra][off + 3U]);
                    uint32_t rb_raw = (static_cast<uint32_t>(cpu.vr[rb][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[rb][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[rb][off + 2U]) << 8) |
                                      static_cast<uint32_t>(cpu.vr[rb][off + 3U]);
                    std::memcpy(&fa, &ra_raw, 4);
                    std::memcpy(&fb, &rb_raw, 4);
                    float fr = (xo == 0x00AU) ? (fa + fb)
                             : (xo == 0x04AU) ? (fa - fb)
                             : (xo == 0x40AU) ? std::max(fa, fb)
                                              : std::min(fa, fb);
                    uint32_t res = 0;
                    std::memcpy(&res, &fr, 4);
                    out[off + 0U] = static_cast<uint8_t>(res >> 24);
                    out[off + 1U] = static_cast<uint8_t>(res >> 16);
                    out[off + 2U] = static_cast<uint8_t>(res >> 8);
                    out[off + 3U] = static_cast<uint8_t>(res & 0xFFU);
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if ((insn & 0x7FFU) == 0x10AU || (insn & 0x7FFU) == 0x14AU ||
                       (insn & 0x7FFU) == 0x18AU || (insn & 0x7FFU) == 0x1CAU ||
                       (insn & 0x7FFU) == 0x20AU || (insn & 0x7FFU) == 0x24AU ||
                       (insn & 0x7FFU) == 0x28AU || (insn & 0x7FFU) == 0x2CAU) { // vrefp / vrsqrtefp / vlogefp / vexptefp / vrfin / vrfiz / vrfip / vrfim
                const uint32_t xo = insn & 0x7FFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 4U; ++i) {
                    const uint32_t off = i * 4U;
                    uint32_t rb_raw = (static_cast<uint32_t>(cpu.vr[rb][off]) << 24) |
                                      (static_cast<uint32_t>(cpu.vr[rb][off + 1U]) << 16) |
                                      (static_cast<uint32_t>(cpu.vr[rb][off + 2U]) << 8) |
                                      static_cast<uint32_t>(cpu.vr[rb][off + 3U]);
                    float fb = 0.0f;
                    std::memcpy(&fb, &rb_raw, 4);
                    float fr = 0.0f;
                    if (xo == 0x10AU) fr = 1.0f / fb;
                    else if (xo == 0x14AU) fr = 1.0f / std::sqrt(fb);
                    else if (xo == 0x18AU) fr = std::log2(fb);
                    else if (xo == 0x1CAU) fr = std::exp2(fb);
                    else if (xo == 0x20AU) fr = std::nearbyintf(fb);
                    else if (xo == 0x24AU) fr = std::truncf(fb);
                    else if (xo == 0x28AU) fr = std::ceilf(fb);
                    else fr = std::floorf(fb);
                    uint32_t res = 0;
                    std::memcpy(&res, &fr, 4);
                    out[off + 0U] = static_cast<uint8_t>(res >> 24);
                    out[off + 1U] = static_cast<uint8_t>(res >> 16);
                    out[off + 2U] = static_cast<uint8_t>(res >> 8);
                    out[off + 3U] = static_cast<uint8_t>(res & 0xFFU);
                }
                std::memcpy(cpu.vr[rd], out, 16);
            } else if (sub == 0x100001C3U || sub == 0x100003D3U) { // stvx128 / stvxl128
                if (!mem.write_bytes(addr, cpu.vr[vd], 16)) {
                    return on_memory_fault(addr, true, "stvx128");
                }
            } else if ((insn & 0x000003F3U) == 0x00000311U || (insn & 0x000003F3U) == 0x00000331U) {
                // VMX128 op=6 0x331 (e.g. vrlimi128 / vpkd3d128)
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5);
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5) | (((insn >> 3) & 1U) << 6);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5); // simplified bank
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else if ((insn & 0x7FFU) == 0x618U || (insn & 0x7FFU) == 0x658U ||
                       (insn & 0x7FFU) == 0x718U) { // vsum4ubs / vsum4shs / vsum4sbs
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                uint8_t out[16];
                for (int w = 0; w < 4; ++w) {
                    const int off = w * 4;
                    const uint32_t b_val = (static_cast<uint32_t>(cpu.vr[rb][off]) << 24) |
                                           (static_cast<uint32_t>(cpu.vr[rb][off + 1]) << 16) |
                                           (static_cast<uint32_t>(cpu.vr[rb][off + 2]) << 8) |
                                           static_cast<uint32_t>(cpu.vr[rb][off + 3]);
                    uint32_t res = 0;
                    if (xo == 0x618U) { // vsum4ubs
                        uint64_t sum = static_cast<uint64_t>(b_val) +
                                       cpu.vr[ra][off] + cpu.vr[ra][off + 1] +
                                       cpu.vr[ra][off + 2] + cpu.vr[ra][off + 3];
                        res = (sum > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : static_cast<uint32_t>(sum);
                    } else if (xo == 0x658U) { // vsum4shs (only lower 2 halfwords? No, 4 halfwords -> 2 words? Wait: vsum4shs sums 4 halfwords per 2 words! No, vsum4sbs is 4 bytes->word, vsum4shs is 4 halfwords across 2 words... wait: in PowerPC vsum4shs sums 4 signed halfwords in VA[0..3] + VB[1] -> VD[1], VA[4..7] + VB[3] -> VD[3]!)
                        int64_t sum = static_cast<int32_t>(b_val);
                        if (w == 1 || w == 3) {
                            const int a_off = (w == 1) ? 0 : 8;
                            for (int k = 0; k < 4; ++k) {
                                int16_t h = static_cast<int16_t>((static_cast<uint16_t>(cpu.vr[ra][a_off + k * 2]) << 8) | cpu.vr[ra][a_off + k * 2 + 1]);
                                sum += h;
                            }
                            if (sum > 0x7FFFFFFFLL) sum = 0x7FFFFFFFLL;
                            else if (sum < -0x80000000LL) sum = -0x80000000LL;
                            res = static_cast<uint32_t>(static_cast<int32_t>(sum));
                        }
                    } else { // vsum4sbs
                        int64_t sum = static_cast<int32_t>(b_val);
                        for (int k = 0; k < 4; ++k) sum += static_cast<int8_t>(cpu.vr[ra][off + k]);
                        if (sum > 0x7FFFFFFFLL) sum = 0x7FFFFFFFLL;
                        else if (sum < -0x80000000LL) sum = -0x80000000LL;
                        res = static_cast<uint32_t>(static_cast<int32_t>(sum));
                    }
                    out[off + 0] = static_cast<uint8_t>(res >> 24);
                    out[off + 1] = static_cast<uint8_t>(res >> 16);
                    out[off + 2] = static_cast<uint8_t>(res >> 8);
                    out[off + 3] = static_cast<uint8_t>(res & 0xFFU);
                }
                std::memcpy(cpu.vr[vreg], out, 16);
            } else if ((insn & 0x7FFU) == 0x698U || (insn & 0x7FFU) == 0x798U) { // vsum2sws / vsumsws
                const uint32_t xo = insn & 0x7FFU;
                const uint32_t vreg = (insn >> 21) & 0x1FU;
                uint8_t out[16]{};
                auto rd_s32 = [&](const uint8_t* p) -> int32_t {
                    return static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 24) |
                                                (static_cast<uint32_t>(p[1]) << 16) |
                                                (static_cast<uint32_t>(p[2]) << 8) | p[3]);
                };
                auto wr_u32 = [&](int off, uint32_t v) {
                    out[off] = static_cast<uint8_t>(v >> 24);
                    out[off + 1] = static_cast<uint8_t>(v >> 16);
                    out[off + 2] = static_cast<uint8_t>(v >> 8);
                    out[off + 3] = static_cast<uint8_t>(v & 0xFFU);
                };
                if (xo == 0x698U) { // vsum2sws
                    for (int pair = 0; pair < 2; ++pair) {
                        const int off = (pair == 0) ? 4 : 12;
                        int64_t sum = static_cast<int64_t>(rd_s32(cpu.vr[ra] + pair * 8)) +
                                      static_cast<int64_t>(rd_s32(cpu.vr[ra] + pair * 8 + 4)) +
                                      static_cast<int64_t>(rd_s32(cpu.vr[rb] + off));
                        if (sum > 0x7FFFFFFFLL) sum = 0x7FFFFFFFLL;
                        else if (sum < -0x80000000LL) sum = -0x80000000LL;
                        wr_u32(off, static_cast<uint32_t>(static_cast<int32_t>(sum)));
                    }
                } else { // vsumsws
                    int64_t sum = static_cast<int64_t>(rd_s32(cpu.vr[rb] + 12));
                    for (int w = 0; w < 4; ++w) sum += static_cast<int64_t>(rd_s32(cpu.vr[ra] + w * 4));
                    if (sum > 0x7FFFFFFFLL) sum = 0x7FFFFFFFLL;
                    else if (sum < -0x80000000LL) sum = -0x80000000LL;
                    wr_u32(12, static_cast<uint32_t>(static_cast<int32_t>(sum)));
                }
                std::memcpy(cpu.vr[vreg], out, 16);
            } else if ((insn & 0xFC000010U) == 0x10000010U) { // vsldoi128 (must be after all 11-bit/6-bit AltiVec ops)
                const uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) |
                                    (((insn >> 10) & 1U) << 6);
                const uint32_t vb = ((insn >> 11) & 0x1FU) | ((insn & 3U) << 5);
                const uint32_t shift = (insn >> 6) & 0xFU;
                uint8_t out[16];
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint32_t source_index = i + shift;
                    out[i] = source_index < 16U
                        ? cpu.vr[va][source_index]
                        : cpu.vr[vb][source_index - 16U];
                }
                std::memcpy(cpu.vr[vd], out, sizeof(out));
            } else {
                if (cur_pc == 0x82401A18U) {
                    std::fprintf(stderr, "[DIAG-VMX-UNKNOWN] PC=%08X insn=%08X sub=%08X ra=%u rb=%u vd=%u r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X\n",
                                 cur_pc, insn, sub, ra, rb, vd,
                                 static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                                 static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                                 static_cast<uint32_t>(cpu.gpr[7]), static_cast<uint32_t>(cpu.gpr[8]),
                                 static_cast<uint32_t>(cpu.gpr[9]), static_cast<uint32_t>(cpu.gpr[10]),
                                 static_cast<uint32_t>(cpu.gpr[11]), static_cast<uint32_t>(cpu.gpr[12]));
                    for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x30U, 25U)) std::fprintf(stderr, "[DIAG-VMX-UNKNOWN-CODE] %s\n", line.c_str());
                }
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported VMX128 op=4 (0x%08X) at PC 0x%08X", insn, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 5: { // VMX128 3-operand float/vector ops (vaddfp128, vsubfp128, vmaddfp128, vor128, vxor128, etc.)
            if ((insn & 0xFC000210U) == 0x14000000U) { // vperm128 (VX128_2)
                const uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
                const uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) |
                                    (((insn >> 10) & 1U) << 6);
                const uint32_t vb = ((insn >> 11) & 0x1FU) | ((insn & 3U) << 5);
                const uint32_t vc = (insn >> 6) & 7U;
                uint8_t out[16];
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint8_t index = cpu.vr[vc][i] & 0x1FU;
                    out[i] = index < 16U ? cpu.vr[va][index] : cpu.vr[vb][index - 16U];
                }
                if (false && cur_pc == 0x823F3264U) {
                    std::fprintf(stderr, "[DIAG-VPERM128] PC=%08X vd=%u va=%u vb=%u vc=%u selectors=", cur_pc, vd, va, vb, vc);
                    for (uint8_t b : cpu.vr[vc]) std::fprintf(stderr, "%02X", b);
                    std::fprintf(stderr, " va=");
                    for (uint8_t b : cpu.vr[va]) std::fprintf(stderr, "%02X", b);
                    std::fprintf(stderr, " vb=");
                    for (uint8_t b : cpu.vr[vb]) std::fprintf(stderr, "%02X", b);
                    std::fprintf(stderr, " out=");
                    for (uint8_t b : out) std::fprintf(stderr, "%02X", b);
                    std::fprintf(stderr, "\n");
                }
                std::memcpy(cpu.vr[vd], out, sizeof(out));
                break;
            }
            uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) | (((insn >> 10) & 1U) << 6);
            uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            uint32_t sub = (insn >> 4) & 0x3DU;
            auto getf_lane = [&](uint32_t vreg, int w) {
                uint32_t be = (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 0]) << 24) |
                              (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 1]) << 16) |
                              (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 2]) << 8) |
                               static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 3]);
                float f;
                std::memcpy(&f, &be, 4);
                return f;
            };
            auto setf_lane = [&](uint32_t vreg, int w, float f) {
                uint32_t be;
                std::memcpy(&be, &f, 4);
                cpu.vr[vreg][w * 4 + 0] = static_cast<uint8_t>((be >> 24) & 0xFFU);
                cpu.vr[vreg][w * 4 + 1] = static_cast<uint8_t>((be >> 16) & 0xFFU);
                cpu.vr[vreg][w * 4 + 2] = static_cast<uint8_t>((be >> 8) & 0xFFU);
                cpu.vr[vreg][w * 4 + 3] = static_cast<uint8_t>(be & 0xFFU);
            };
            if (sub == 0x01) { // vaddfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) + getf_lane(vb, w));
            } else if (sub == 0x05) { // vsubfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) - getf_lane(vb, w));
            } else if (sub == 0x09) { // vmulfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) * getf_lane(vb, w));
            } else if (sub == 0x0D) { // vmaddfp128: va * vb + vd
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) * getf_lane(vb, w) + getf_lane(vd, w));
            } else if (sub == 0x11) { // vmaddcfp128: va * vd + vb
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) * getf_lane(vd, w) + getf_lane(vb, w));
            } else if (sub == 0x15) { // vnmsubfp128: -(va * vb - vd)
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, -(getf_lane(va, w) * getf_lane(vb, w) - getf_lane(vd, w)));
            } else if (sub == 0x19) { // vmsum3fp128
                float s = getf_lane(va, 0) * getf_lane(vb, 0) + getf_lane(va, 1) * getf_lane(vb, 1) + getf_lane(va, 2) * getf_lane(vb, 2);
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, s);
            } else if (sub == 0x1D) { // vmsum4fp128
                float s = getf_lane(va, 0) * getf_lane(vb, 0) + getf_lane(va, 1) * getf_lane(vb, 1) +
                          getf_lane(va, 2) * getf_lane(vb, 2) + getf_lane(va, 3) * getf_lane(vb, 3);
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, s);
            } else if (sub == 0x21) { // vand128
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] & cpu.vr[vb][i];
            } else if (sub == 0x25) { // vandc128
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] & static_cast<uint8_t>(~cpu.vr[vb][i]);
            } else if (sub == 0x29) { // vnor128
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = static_cast<uint8_t>(~(cpu.vr[va][i] | cpu.vr[vb][i]));
            } else if (sub == 0x2D) { // vor128
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] | cpu.vr[vb][i];
            } else if (sub == 0x31) { // vxor128
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] ^ cpu.vr[vb][i];
            } else if (sub == 0x35) { // vsel128: (va & ~vd) | (vb & vd)
                for (int i = 0; i < 16; ++i) {
                    const uint8_t m = cpu.vr[vd][i];
                    cpu.vr[vd][i] = static_cast<uint8_t>((cpu.vr[va][i] & ~m) | (cpu.vr[vb][i] & m));
                }
            } else if (sub == 0x39) { // vslo128
                const uint32_t sh = (cpu.vr[vb][15] >> 3) & 0xFU;
                uint8_t out[16]{};
                for (uint32_t i = 0; i + sh < 16U; ++i) out[i] = cpu.vr[va][i + sh];
                std::memcpy(cpu.vr[vd], out, 16);
            } else if (sub == 0x3D) { // vsro128
                const uint32_t sh = (cpu.vr[vb][15] >> 3) & 0xFU;
                uint8_t out[16]{};
                for (uint32_t i = sh; i < 16U; ++i) out[i] = cpu.vr[va][i - sh];
                std::memcpy(cpu.vr[vd], out, 16);
            } else if (sub == 0x20 || sub == 0x24 || sub == 0x30 || sub == 0x34) {
                // vpkshss128 (0x20), vpkshus128 (0x24), vpkuhum128 (0x30), vpkuhus128 (0x34)
                uint8_t out[16];
                for (int s = 0; s < 2; ++s) {
                    const uint32_t src = (s == 0) ? va : vb;
                    for (int k = 0; k < 8; ++k) {
                        const uint16_t u16 = (static_cast<uint16_t>(cpu.vr[src][k * 2]) << 8) | cpu.vr[src][k * 2 + 1];
                        const int16_t s16 = static_cast<int16_t>(u16);
                        uint8_t b = 0;
                        if (sub == 0x20) {
                            const int32_t c = s16 < -128 ? -128 : (s16 > 127 ? 127 : s16);
                            b = static_cast<uint8_t>(static_cast<int8_t>(c));
                        } else if (sub == 0x24) {
                            b = static_cast<uint8_t>(s16 < 0 ? 0 : (s16 > 255 ? 255 : s16));
                        } else if (sub == 0x30) {
                            b = static_cast<uint8_t>(u16 & 0xFFU);
                        } else {
                            b = static_cast<uint8_t>(u16 > 255U ? 255U : u16);
                        }
                        out[s * 8 + k] = b;
                    }
                }
                std::memcpy(cpu.vr[vd], out, 16);
            } else if (sub == 0x28 || sub == 0x2C || sub == 0x38 || sub == 0x3C) {
                // vpkswss128 (0x28), vpkswus128 (0x2C), vpkuwum128 (0x38), vpkuwus128 (0x3C)
                uint8_t out[16];
                for (int s = 0; s < 2; ++s) {
                    const uint32_t src = (s == 0) ? va : vb;
                    for (int k = 0; k < 4; ++k) {
                        const uint32_t u32 = (static_cast<uint32_t>(cpu.vr[src][k * 4]) << 24) |
                                             (static_cast<uint32_t>(cpu.vr[src][k * 4 + 1]) << 16) |
                                             (static_cast<uint32_t>(cpu.vr[src][k * 4 + 2]) << 8) |
                                              static_cast<uint32_t>(cpu.vr[src][k * 4 + 3]);
                        const int32_t s32 = static_cast<int32_t>(u32);
                        uint16_t h = 0;
                        if (sub == 0x28) {
                            const int32_t c = s32 < -32768 ? -32768 : (s32 > 32767 ? 32767 : s32);
                            h = static_cast<uint16_t>(static_cast<int16_t>(c));
                        } else if (sub == 0x2C) {
                            h = static_cast<uint16_t>(s32 < 0 ? 0 : (s32 > 65535 ? 65535 : s32));
                        } else if (sub == 0x38) {
                            h = static_cast<uint16_t>(u32 & 0xFFFFU);
                        } else {
                            h = static_cast<uint16_t>(u32 > 65535U ? 65535U : u32);
                        }
                        out[(s * 4 + k) * 2] = static_cast<uint8_t>(h >> 8);
                        out[(s * 4 + k) * 2 + 1] = static_cast<uint8_t>(h & 0xFFU);
                    }
                }
                std::memcpy(cpu.vr[vd], out, 16);
            } else {
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] | cpu.vr[vb][i];
            }
            break;
        }
        case 6: { // VMX128 (vspltisw128, vpermwi128, vspltw128, vrlimi128, etc.)
            uint32_t sub = (insn >> 4) & 0x7FU;
            uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) | (((insn >> 10) & 1U) << 6);
            uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            auto getu_lane = [&](uint32_t vreg, int w) -> uint32_t {
                return (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 0]) << 24) |
                       (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 1]) << 16) |
                       (static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 2]) << 8) |
                        static_cast<uint32_t>(cpu.vr[vreg][w * 4 + 3]);
            };
            auto setu_lane = [&](uint32_t vreg, int w, uint32_t val) {
                cpu.vr[vreg][w * 4 + 0] = static_cast<uint8_t>((val >> 24) & 0xFFU);
                cpu.vr[vreg][w * 4 + 1] = static_cast<uint8_t>((val >> 16) & 0xFFU);
                cpu.vr[vreg][w * 4 + 2] = static_cast<uint8_t>((val >> 8) & 0xFFU);
                cpu.vr[vreg][w * 4 + 3] = static_cast<uint8_t>(val & 0xFFU);
            };
            auto getf_lane6 = [&](uint32_t vreg, int w) -> float {
                uint32_t u = getu_lane(vreg, w);
                float f; std::memcpy(&f, &u, 4); return f;
            };
            auto setf_lane6 = [&](uint32_t vreg, int w, float f) {
                uint32_t u; std::memcpy(&u, &f, 4); setu_lane(vreg, w, u);
            };
            if (sub == 0x77U || (insn & 0x000007F3U) == 0x00000770U) {
                // vspltisw128 vd, simm
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint32_t val = static_cast<uint32_t>(simm);
                for (int w = 0; w < 4; ++w) setu_lane(vd, w, val);
            } else if (sub == 0x73U || (insn & 0x000007F3U) == 0x00000730U) {
                // vspltw128 vd, vb, uimm
                uint32_t lane = (insn >> 16) & 0x3U;
                uint32_t val = getu_lane(vb, static_cast<int>(lane));
                for (int w = 0; w < 4; ++w) setu_lane(vd, w, val);
            } else if ((insn & 0x00000730U) == 0x00000710U) {
                // vrlimi128 vd, vb, mask, rot
                uint32_t wmask = (insn >> 16) & 0xFU;
                uint32_t rot = (insn >> 6) & 0x3U;
                uint32_t src[4];
                for (int w = 0; w < 4; ++w) src[w] = getu_lane(vb, w);
                for (int w = 0; w < 4; ++w) {
                    if (wmask & (1U << (3 - w))) {
                        setu_lane(vd, w, src[(w + rot) & 3U]);
                    }
                }
            } else if ((insn & 0x00000730U) == 0x00000610U) {
                // vpkd3d128 vd, vb, imm, pack, shift
                const uint32_t imm = (insn >> 16) & 0x1FU;
                const uint32_t type = imm >> 2;
                const uint32_t pack = imm & 0x3U;
                const uint32_t shift = (insn >> 6) & 0x3U;
                auto f2h = [](float f) -> uint16_t {
                    uint32_t x; std::memcpy(&x, &f, 4);
                    uint32_t sign = (x >> 16) & 0x8000U;
                    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFU) - 127 + 15;
                    uint32_t mant = (x >> 13) & 0x3FFU;
                    if (exp <= 0) return static_cast<uint16_t>(sign);
                    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00U);
                    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | mant);
                };
                uint32_t lo = 0, hi = 0;
                if (type == 0U) { // VPACK_D3DCOLOR
                    uint32_t r = getu_lane(vb, 0) & 0xFFU;
                    uint32_t g = getu_lane(vb, 1) & 0xFFU;
                    uint32_t b = getu_lane(vb, 2) & 0xFFU;
                    uint32_t a = getu_lane(vb, 3) & 0xFFU;
                    lo = (a << 24) | (r << 16) | (g << 8) | b;
                } else if (type == 3U) { // VPACK_FLOAT16_2
                    lo = (static_cast<uint32_t>(f2h(getf_lane6(vb, 0))) << 16) | f2h(getf_lane6(vb, 1));
                } else if (type == 5U) { // VPACK_FLOAT16_4
                    hi = (static_cast<uint32_t>(f2h(getf_lane6(vb, 0))) << 16) | f2h(getf_lane6(vb, 1));
                    lo = (static_cast<uint32_t>(f2h(getf_lane6(vb, 2))) << 16) | f2h(getf_lane6(vb, 3));
                } else if (type == 1U) { // VPACK_NORMSHORT2
                    lo = ((getu_lane(vb, 0) & 0xFFFFU) << 16) | (getu_lane(vb, 1) & 0xFFFFU);
                } else if (type == 4U) { // VPACK_NORMSHORT4
                    hi = ((getu_lane(vb, 0) & 0xFFFFU) << 16) | (getu_lane(vb, 1) & 0xFFFFU);
                    lo = ((getu_lane(vb, 2) & 0xFFFFU) << 16) | (getu_lane(vb, 3) & 0xFFFFU);
                } else {
                    lo = getu_lane(vb, 3);
                }
                if (pack == 1U) {
                    setu_lane(vd, static_cast<int>(3U - shift), lo);
                } else if (pack == 2U || pack == 3U) {
                    if (shift == 0U) { setu_lane(vd, 2, hi); setu_lane(vd, 3, lo); }
                    else if (shift == 1U) { setu_lane(vd, 1, hi); setu_lane(vd, 2, lo); }
                    else if (shift == 2U) { setu_lane(vd, 0, hi); setu_lane(vd, 1, lo); }
                    else { setu_lane(vd, 0, lo); }
                } else {
                    setu_lane(vd, 3, lo);
                }
            } else if ((insn & 0x00000630U) == 0x00000210U) {
                // vpermwi128 vd, vb, perm
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else if (sub == 0x63U) { // vrefp128
                for (int w = 0; w < 4; ++w) {
                    float f = getf_lane6(vb, w);
                    setf_lane6(vd, w, (f != 0.0f) ? (1.0f / f) : 0.0f);
                }
            } else if (sub == 0x67U) { // vrsqrtefp128
                for (int w = 0; w < 4; ++w) {
                    float f = getf_lane6(vb, w);
                    setf_lane6(vd, w, (f > 0.0f) ? (1.0f / std::sqrt(f)) : 0.0f);
                }
            } else if (sub == 0x2BU) { // vcsxwfp128
                const float scale = std::ldexp(1.0f, -static_cast<int>((insn >> 16) & 0x1FU));
                for (int w = 0; w < 4; ++w) {
                    setf_lane6(vd, w, static_cast<float>(static_cast<int32_t>(getu_lane(vb, w))) * scale);
                }
            } else if (sub == 0x2FU) { // vcuxwfp128
                const float scale = std::ldexp(1.0f, -static_cast<int>((insn >> 16) & 0x1FU));
                for (int w = 0; w < 4; ++w) {
                    setf_lane6(vd, w, static_cast<float>(getu_lane(vb, w)) * scale);
                }
            } else if ((sub & 0x7CU) == 0x28U) { // vmaxfp128
                for (int w = 0; w < 4; ++w) setf_lane6(vd, w, std::max(getf_lane6(va, w), getf_lane6(vb, w)));
            } else if ((sub & 0x7CU) == 0x2CU) { // vminfp128
                for (int w = 0; w < 4; ++w) setf_lane6(vd, w, std::min(getf_lane6(va, w), getf_lane6(vb, w)));
            } else if ((sub & 0x7CU) == 0x30U) { // vmrghw128
                uint32_t a0 = getu_lane(va, 0), a1 = getu_lane(va, 1), b0 = getu_lane(vb, 0), b1 = getu_lane(vb, 1);
                setu_lane(vd, 0, a0); setu_lane(vd, 1, b0); setu_lane(vd, 2, a1); setu_lane(vd, 3, b1);
            } else if ((sub & 0x7CU) == 0x34U) { // vmrglw128
                uint32_t a2 = getu_lane(va, 2), a3 = getu_lane(va, 3), b2 = getu_lane(vb, 2), b3 = getu_lane(vb, 3);
                setu_lane(vd, 0, a2); setu_lane(vd, 1, b2); setu_lane(vd, 2, a3); setu_lane(vd, 3, b3);
            } else if (sub == 0x7FU) { // vupkd3d128
                uint32_t imm = (insn >> 16) & 0x1FU;
                uint32_t type = imm >> 2;
                if (type == 0U) { // VPACK_D3DCOLOR: ARGB in vr[vb][12..15] -> RGBA as 1.0f + byte/2^23
                    uint8_t a = cpu.vr[vb][12], r = cpu.vr[vb][13], g = cpu.vr[vb][14], b = cpu.vr[vb][15];
                    setu_lane(vd, 0, 0x3F800000U | r);
                    setu_lane(vd, 1, 0x3F800000U | g);
                    setu_lane(vd, 2, 0x3F800000U | b);
                    setu_lane(vd, 3, 0x3F800000U | a);
                } else if (type == 3U) { // VPACK_FLOAT16_2
                    uint32_t w3 = getu_lane(vb, 3);
                    auto h2f = [](uint16_t h) -> float {
                        uint32_t s = (h & 0x8000U) << 16;
                        uint32_t e = (h >> 10) & 0x1FU;
                        uint32_t m = h & 0x3FFU;
                        uint32_t bits = 0;
                        if (e == 0) bits = s;
                        else if (e == 31) bits = s | 0x7F800000U | (m << 13);
                        else bits = s | ((e + 112U) << 23) | (m << 13);
                        float f; std::memcpy(&f, &bits, 4); return f;
                    };
                    setf_lane6(vd, 0, h2f(static_cast<uint16_t>(w3 >> 16)));
                    setf_lane6(vd, 1, h2f(static_cast<uint16_t>(w3 & 0xFFFFU)));
                    setf_lane6(vd, 2, 0.0f);
                    setf_lane6(vd, 3, 1.0f);
                } else {
                    std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
                }
            } else if (sub == 0x23U) { // vcfpsxws128
                const float scale = std::ldexp(1.0f, static_cast<int>((insn >> 16) & 0x1FU));
                for (int w = 0; w < 4; ++w) {
                    const float f = getf_lane6(vb, w) * scale;
                    int32_t out = 0;
                    if (!std::isnan(f)) {
                        if (f >= 2147483648.0f) out = INT32_MAX;
                        else if (f <= -2147483648.0f) out = INT32_MIN;
                        else out = static_cast<int32_t>(f);
                    }
                    setu_lane(vd, w, static_cast<uint32_t>(out));
                }
            } else if (sub == 0x27U) { // vcfpuxws128
                const float scale = std::ldexp(1.0f, static_cast<int>((insn >> 16) & 0x1FU));
                for (int w = 0; w < 4; ++w) {
                    const float f = getf_lane6(vb, w) * scale;
                    uint32_t out = 0;
                    if (!std::isnan(f) && f > 0.0f) {
                        if (f >= 4294967296.0f) out = UINT32_MAX;
                        else out = static_cast<uint32_t>(f);
                    }
                    setu_lane(vd, w, out);
                }
            } else if (sub == 0x33U || sub == 0x37U || sub == 0x3BU || sub == 0x3FU) { // vrfim128 / vrfin128 / vrfip128 / vrfiz128
                for (int w = 0; w < 4; ++w) {
                    const float f = getf_lane6(vb, w);
                    float r = f;
                    if (sub == 0x33U) r = std::floor(f);
                    else if (sub == 0x37U) r = std::nearbyint(f);
                    else if (sub == 0x3BU) r = std::ceil(f);
                    else r = std::trunc(f);
                    setf_lane6(vd, w, r);
                }
            } else if (sub == 0x6BU) { // vexptefp128
                for (int w = 0; w < 4; ++w) setf_lane6(vd, w, std::exp2(getf_lane6(vb, w)));
            } else if (sub == 0x6FU) { // vlogefp128
                for (int w = 0; w < 4; ++w) {
                    const float f = getf_lane6(vb, w);
                    setf_lane6(vd, w, (f > 0.0f) ? std::log2(f) : -INFINITY);
                }
            } else if ((sub & 0x7DU) == 0x38U || (sub & 0x7DU) == 0x3CU) { // vupkhsb128 / vupklsb128
                const bool low = ((sub & 0x7DU) == 0x3CU);
                uint8_t out[16];
                for (int k = 0; k < 8; ++k) {
                    const int16_t s = static_cast<int8_t>(cpu.vr[vb][low ? (k + 8) : k]);
                    const uint16_t u = static_cast<uint16_t>(s);
                    out[k * 2] = static_cast<uint8_t>(u >> 8);
                    out[k * 2 + 1] = static_cast<uint8_t>(u & 0xFFU);
                }
                std::memcpy(cpu.vr[vd], out, 16);
            } else if ((sub & 0x7DU) == 0x05U || (sub & 0x7DU) == 0x0DU ||
                       (sub & 0x7DU) == 0x15U || (sub & 0x7DU) == 0x1DU) { // vrlw128 / vslw128 / vsraw128 / vsrw128
                const uint32_t opw = sub & 0x7DU;
                for (int w = 0; w < 4; ++w) {
                    const uint32_t a = getu_lane(va, w);
                    const uint32_t sh = getu_lane(vb, w) & 31U;
                    uint32_t r = 0;
                    if (opw == 0x05U) r = sh ? ((a << sh) | (a >> (32U - sh))) : a;
                    else if (opw == 0x0DU) r = a << sh;
                    else if (opw == 0x15U) r = static_cast<uint32_t>(static_cast<int32_t>(a) >> sh);
                    else r = a >> sh;
                    setu_lane(vd, w, r);
                }
            } else if ((sub & 0x01U) == 0U && ((sub & 0x78U) == 0x00U || (sub & 0x78U) == 0x08U ||
                       (sub & 0x78U) == 0x10U || (sub & 0x78U) == 0x18U || (sub & 0x78U) == 0x20U)) {
                // vcmpeqfp128 (0x00), vcmpgefp128 (0x08), vcmpgtfp128 (0x10), vcmpbfp128 (0x18), vcmpequw128 (0x20)
                const uint32_t cmp = sub & 0x78U;
                bool all_true = true;
                bool all_false = true;
                for (int w = 0; w < 4; ++w) {
                    uint32_t m = 0;
                    if (cmp == 0x20U) {
                        m = (getu_lane(va, w) == getu_lane(vb, w)) ? 0xFFFFFFFFU : 0U;
                    } else {
                        const float fa = getf_lane6(va, w);
                        const float fb = getf_lane6(vb, w);
                        if (cmp == 0x00U) m = (fa == fb) ? 0xFFFFFFFFU : 0U;
                        else if (cmp == 0x08U) m = (fa >= fb) ? 0xFFFFFFFFU : 0U;
                        else if (cmp == 0x10U) m = (fa > fb) ? 0xFFFFFFFFU : 0U;
                        else {
                            if (fa > fb) m |= 0x80000000U;
                            if (fa < -fb) m |= 0x40000000U;
                        }
                    }
                    setu_lane(vd, w, m);
                    if (m != 0xFFFFFFFFU) all_true = false;
                    if (m != 0U) all_false = false;
                }
                if (insn & 0x40U) {
                    const uint32_t cr6 = all_true ? 0x8U : (all_false ? 0x2U : 0x0U);
                    cpu.cr = (cpu.cr & ~(0xFU << 4)) | (cr6 << 4);
                }
            } else {
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            }
            break;
        }
        case 2: { // tdi TO, rA, SIMM
            uint32_t to = rd;
            int64_t a = static_cast<int64_t>(cpu.gpr[ra]);
            int64_t b = sext16(insn);
            uint64_t ua = cpu.gpr[ra];
            uint64_t ub = static_cast<uint64_t>(b);
            bool trap = ((to & 16U) && a < b) ||
                        ((to & 8U)  && a > b) ||
                        ((to & 4U)  && a == b) ||
                        ((to & 2U)  && ua < ub) ||
                        ((to & 1U)  && ua > ub);
            if (trap) {
                res.stop_reason = CpuStopReason::SyscallOrTrap;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "tdi trap (TO=%u, r%u=0x%016llX, imm=%lld) at PC 0x%08X",
                              to, ra, static_cast<unsigned long long>(ua), static_cast<long long>(b), cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 3: { // twi TO, rA, SIMM
            uint32_t to = rd;
            int32_t a = static_cast<int32_t>(cpu.gpr[ra]);
            int32_t b = static_cast<int32_t>(sext16(insn));
            uint32_t ua = static_cast<uint32_t>(a);
            uint32_t ub = static_cast<uint32_t>(b);
            bool trap = ((to & 16U) && a < b) ||
                        ((to & 8U)  && a > b) ||
                        ((to & 4U)  && a == b) ||
                        ((to & 2U)  && ua < ub) ||
                        ((to & 1U)  && ua > ub);
            if (trap) {
                if (cur_pc == 0x829FC308U) {
                    std::fprintf(stderr, "[DIAG-POST-FRAME-TRAP] T%u PC=%08X LR=%08X CTR=%08X SP=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X CR=%08X XER=%016llX\n",
                                 active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.ctr),
                                 static_cast<uint32_t>(cpu.gpr[1]), static_cast<uint32_t>(cpu.gpr[3]),
                                 static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]),
                                 static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]),
                                 static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]),
                                 static_cast<uint32_t>(cpu.gpr[10]), static_cast<uint32_t>(cpu.gpr[11]),
                                 static_cast<uint32_t>(cpu.gpr[12]), cpu.cr,
                                 static_cast<unsigned long long>(cpu.xer));
                    for (const auto& line : disassemble_ppc_range(mem, cur_pc - 0x60U, 48U))
                        std::fprintf(stderr, "[DIAG-POST-FRAME-TRAP-CODE] %s\n", line.c_str());
                    for (uint32_t off = 0x40U; off <= 0x90U; off += 0x10U) {
                        uint32_t a = 0, b = 0, c = 0, d = 0;
                        const uint32_t p = static_cast<uint32_t>(cpu.gpr[1]) + off;
                        mem.read_be32(p, a); mem.read_be32(p + 4U, b);
                        mem.read_be32(p + 8U, c); mem.read_be32(p + 12U, d);
                        std::fprintf(stderr, "[DIAG-POST-FRAME-STACK] +%02X %08X %08X %08X %08X\n", off, a, b, c, d);
                    }
                    for (const auto& line : disassemble_ppc_range(mem, 0x829FC0B0U, 152U))
                        std::fprintf(stderr, "[DIAG-POST-FRAME-ENTRY] %s\n", line.c_str());
                }
                if (to == 31U && b == 20) {
                    uint32_t str_ptr = static_cast<uint32_t>(cpu.gpr[3]);
                    char dbg[256]{};
                    for (int i = 0; i < 255; ++i) {
                        uint8_t ch = 0;
                        if (!mem.read_bytes(str_ptr + i, &ch, 1) || ch == 0) break;
                        dbg[i] = static_cast<char>(ch);
                    }
                    std::fprintf(stderr, "[GuestDebugPrint] %s\n", dbg);
                    break;
                }
                res.stop_reason = CpuStopReason::SyscallOrTrap;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "twi trap (TO=%u, r%u=0x%08X, imm=%d) at PC 0x%08X", to, ra, ua, b, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 1: { // Synthetic HLE kernel thunk
            const uint8_t lib_idx = static_cast<uint8_t>((insn >> 16) & 0xFFU);
            const uint16_t ordinal = static_cast<uint16_t>(insn & 0xFFFFU);
            std::string kdetail;
            if (!kernel.handle_thunk(lib_idx, ordinal, active_thread, mem, yield_now, kdetail)) {
                res.stop_reason = CpuStopReason::SyscallOrTrap;
                res.last_pc = cur_pc;
                res.fault_pc = cur_pc;
                res.fault_insn = insn;
                res.steps_executed = step;
                res.detail = kdetail;
                return res;
            }
            next_pc = (cpu.pc != cur_pc) ? cpu.pc : (static_cast<uint32_t>(cpu.lr) & ~3U);
            break;
        }
        case 10: { // cmpli
            uint32_t crf = (insn >> 23) & 7U;
            uint32_t uimm = insn & 0xFFFFU;
            uint64_t lhs = (insn & (1U << 21)) ? cpu.gpr[ra] : static_cast<uint32_t>(cpu.gpr[ra]);
            set_cr_field_unsigned(cpu.cr, crf, lhs, uimm);
            break;
        }
        case 11: { // cmpi
            uint32_t crf = (insn >> 23) & 7U;
            int64_t simm = sext16(insn);
            int64_t lhs = (insn & (1U << 21)) ? static_cast<int64_t>(cpu.gpr[ra]) : static_cast<int32_t>(cpu.gpr[ra]);
            set_cr_field_signed(cpu.cr, crf, lhs, simm);
            break;
        }
        case 12: { // addic
            int64_t simm = sext16(insn);
            uint64_t a = cpu.gpr[ra];
            uint64_t b = static_cast<uint64_t>(simm);
            uint64_t r = a + b;
            cpu.gpr[rd] = r;
            if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
            break;
        }
        case 13: { // addic.
            int64_t simm = sext16(insn);
            uint64_t a = cpu.gpr[ra];
            uint64_t b = static_cast<uint64_t>(simm);
            uint64_t r = a + b;
            cpu.gpr[rd] = r;
            if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
            update_cr0(cpu.cr, static_cast<int64_t>(r));
            break;
        }
        case 7: { // mulli
            int64_t simm = sext16(insn);
            cpu.gpr[rd] = cpu.gpr[ra] * static_cast<uint64_t>(simm);
            break;
        }
        case 8: { // subfic
            int64_t simm = sext16(insn);
            uint64_t a = ~cpu.gpr[ra];
            uint64_t b = static_cast<uint64_t>(simm);
            uint64_t r = a + b + 1ULL;
            cpu.gpr[rd] = r;
            if (static_cast<uint64_t>(simm) >= cpu.gpr[ra]) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
            break;
        }
        case 14: { // addi / li
            int64_t simm = sext16(insn);
            cpu.gpr[rd] = static_cast<uint32_t>((ra == 0) ? static_cast<uint64_t>(simm) : (cpu.gpr[ra] + static_cast<uint64_t>(simm)));
            break;
        }
        case 15: { // addis / lis
            int64_t simm = sext16(insn) << 16;
            cpu.gpr[rd] = static_cast<uint32_t>((ra == 0) ? static_cast<uint64_t>(simm) : (cpu.gpr[ra] + static_cast<uint64_t>(simm)));
            break;
        }
        case 16: { // bc / bcl
            uint32_t bo = rd;
            uint32_t bi = ra;
            int64_t bd = sext16(insn & 0xFFFCU);
            bool aa = (insn & 2U) != 0;
            bool lk = (insn & 1U) != 0;
            if (lk) cpu.lr = cur_pc + 4;
            if (eval_bo_bi(bo, bi, cpu.cr, cpu.ctr)) {
                next_pc = aa ? static_cast<uint32_t>(bd) : static_cast<uint32_t>(static_cast<int64_t>(cur_pc) + bd);
            }
            break;
        }
        case 18: { // b / bl
            int64_t li = sext26(insn & 0x03FFFFFCU);
            bool aa = (insn & 2U) != 0;
            bool lk = (insn & 1U) != 0;
            if (lk) cpu.lr = cur_pc + 4;
            next_pc = aa ? static_cast<uint32_t>(li) : static_cast<uint32_t>(static_cast<int64_t>(cur_pc) + li);
            break;
        }
        case 19: {
            uint32_t xo = (insn >> 1) & 0x3FFU;
            if (xo == 16) { // bclr
                bool lk = (insn & 1U) != 0;
                uint32_t target = static_cast<uint32_t>(cpu.lr) & ~3U;
                if (lk) cpu.lr = cur_pc + 4;
                if (eval_bo_bi(rd, ra, cpu.cr, cpu.ctr)) next_pc = target;
            } else if (xo == 528) { // bcctr
                bool lk = (insn & 1U) != 0;
                uint32_t target = static_cast<uint32_t>(cpu.ctr) & ~3U;
                if (lk) cpu.lr = cur_pc + 4;
                if (eval_bo_bi(rd, ra, cpu.cr, cpu.ctr)) next_pc = target;
            } else if (xo == 150) { // isync
                // no-op
            } else if (xo == 0) { // mcrf
                uint32_t fld = (cpu.cr >> (28U - (ra >> 2) * 4U)) & 0xFU;
                uint32_t shift = 28U - (rd >> 2) * 4U;
                cpu.cr = (cpu.cr & ~(0xFU << shift)) | (fld << shift);
            } else if (xo == 33 || xo == 129 || xo == 193 || xo == 225 ||
                       xo == 257 || xo == 289 || xo == 417 || xo == 449) { // crnor/crandc/crxor/crnand/crand/creqv/crorc/cror
                uint32_t ba = (cpu.cr >> (31U - ra)) & 1U;
                uint32_t bb = (cpu.cr >> (31U - rb)) & 1U;
                uint32_t bit = 0;
                if (xo == 33) bit = ~(ba | bb) & 1U;
                else if (xo == 129) bit = (ba & ~bb) & 1U;
                else if (xo == 193) bit = (ba ^ bb) & 1U;
                else if (xo == 225) bit = ~(ba & bb) & 1U;
                else if (xo == 257) bit = (ba & bb) & 1U;
                else if (xo == 289) bit = ~(ba ^ bb) & 1U;
                else if (xo == 417) bit = (ba | ~bb) & 1U;
                else bit = (ba | bb) & 1U;
                uint32_t shift = 31U - rd;
                cpu.cr = (cpu.cr & ~(1U << shift)) | (bit << shift);
            } else if ((insn & 0x000003F3U) == 0x00000311U || (insn & 0x000003F3U) == 0x00000331U) {
                // VMX128 op=6 0x331 (e.g. vrlimi128 / vpkd3d128)
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5);
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5) | (((insn >> 3) & 1U) << 6);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5); // simplified bank
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else {
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc;
                res.fault_pc = cur_pc;
                res.fault_insn = insn;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported op19 xo=%u (0x%08X) at PC 0x%08X", xo, insn, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 20: { // rlwimi
            uint32_t sh = rb;
            uint32_t mb = (insn >> 6) & 0x1FU;
            uint32_t me = (insn >> 1) & 0x1FU;
            uint32_t r = rotl32(static_cast<uint32_t>(cpu.gpr[rd]), sh);
            uint32_t m = ppc_mask32(mb, me);
            uint32_t val = (r & m) | (static_cast<uint32_t>(cpu.gpr[ra]) & ~m);
            cpu.gpr[ra] = val;
            if (rc) update_cr0(cpu.cr, static_cast<int32_t>(val));
            break;
        }
        case 21: { // rlwinm
            uint32_t sh = rb;
            uint32_t mb = (insn >> 6) & 0x1FU;
            uint32_t me = (insn >> 1) & 0x1FU;
            uint32_t val = rotl32(static_cast<uint32_t>(cpu.gpr[rd]), sh) & ppc_mask32(mb, me);
            cpu.gpr[ra] = val;
            if (rc) update_cr0(cpu.cr, static_cast<int32_t>(val));
            break;
        }
        case 23: { // rlwnm
            uint32_t sh = static_cast<uint32_t>(cpu.gpr[rb]) & 31U;
            uint32_t mb = (insn >> 6) & 0x1FU;
            uint32_t me = (insn >> 1) & 0x1FU;
            uint32_t val = rotl32(static_cast<uint32_t>(cpu.gpr[rd]), sh) & ppc_mask32(mb, me);
            cpu.gpr[ra] = val;
            if (rc) update_cr0(cpu.cr, static_cast<int32_t>(val));
            break;
        }
        case 24: // ori
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] | (insn & 0xFFFFU));
            break;
        case 25: // oris
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] | (static_cast<uint64_t>(insn & 0xFFFFU) << 16));
            break;
        case 26: // xori
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] ^ (insn & 0xFFFFU));
            break;
        case 27: // xoris
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] ^ (static_cast<uint64_t>(insn & 0xFFFFU) << 16));
            break;
        case 28: { // andi.
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] & (insn & 0xFFFFU));
            update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
            break;
        }
        case 29: { // andis.
            cpu.gpr[ra] = static_cast<uint32_t>(cpu.gpr[rd] & (static_cast<uint64_t>(insn & 0xFFFFU) << 16));
            update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
            break;
        }
        case 33: { // lwzu
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t v = 0;
            if (!mem.read_be32(addr, v)) {
                return on_memory_fault(addr, false, "lwzu");
            }
            cpu.gpr[rd] = v;
            cpu.gpr[ra] = addr;
            break;
        }
        case 34: { // lbz
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = 0;
            if (!mem.read_bytes(addr, &v, 1)) {
                return on_memory_fault(addr, false, "lbz");
            }
            cpu.gpr[rd] = v;
            break;
        }
        case 38: { // stb
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
            if (!mem.write_bytes(addr, &v, 1)) {
                return on_memory_fault(addr, true, "stb");
            }
            break;
        }
        case 39: { // stbu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
            if (!mem.write_bytes(addr, &v, 1)) {
                return on_memory_fault(addr, true, "stbu");
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 40: { // lhz
            uint32_t addr = ea_disp(sext16(insn));
            if (cur_pc == 0x823FF9ECU && addr == 0x5C92B060U) {
                // Diagnostic probe: determine whether the loader can continue if this sparse
                // high-heap page is demand-zero. Remove after identifying the owning allocation.
                mem.allocate_range(addr, 0x1000U);
                std::fprintf(stderr, "[DIAG-DEMAND-ZERO-PROBE] PC=%08X addr=%08X mapped one 4 KiB page\n", cur_pc, addr);
            }
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                return on_memory_fault(addr, false, "lhz");
            }
            cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
            break;
        }
        case 41: { // lhzu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                return on_memory_fault(addr, false, "lhzu");
            }
            cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
            cpu.gpr[ra] = addr;
            break;
        }
        case 42: { // lha
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                return on_memory_fault(addr, false, "lha");
            }
            int16_t sval = static_cast<int16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
            cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(sval));
            break;
        }
        case 44: { // sth
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
            if (!mem.write_bytes(addr, b, 2)) {
                return on_memory_fault(addr, true, "sth");
            }
            break;
        }
        case 30: { // 64-bit rotate (MD-form: rldicl, rldicr, rldic, rldimi)
            uint32_t sub3 = (insn >> 2) & 7U;
            uint32_t sh = (((insn >> 1) & 1U) << 5) | ((insn >> 11) & 0x1FU);
            // MD-form mask bit 5 is encoded separately from MB[0:4].
            uint32_t m_bit = ((insn >> 6) & 0x1FU) | (((insn >> 5) & 1U) << 5);
            auto rotl64 = [](uint64_t x, uint32_t n) -> uint64_t {
                n &= 63U;
                return n == 0 ? x : ((x << n) | (x >> (64 - n)));
            };
            uint64_t r = rotl64(cpu.gpr[rd], sh);
            if (sub3 == 0) { // rldicl (mask from m_bit..63)
                uint64_t mask = (m_bit == 0) ? ~0ULL : (~0ULL >> m_bit);
                cpu.gpr[ra] = r & mask;
            } else if (sub3 == 1) { // rldicr (mask from 0..m_bit)
                uint64_t mask = (m_bit == 63) ? ~0ULL : (~0ULL << (63 - m_bit));
                cpu.gpr[ra] = r & mask;
            } else if (sub3 == 2) { // rldic (mask from m_bit..63-sh)
                uint64_t m1 = (m_bit == 0) ? ~0ULL : (~0ULL >> m_bit);
                uint64_t m2 = (sh == 0) ? ~0ULL : (~0ULL << sh);
                cpu.gpr[ra] = r & (m1 & m2);
            } else if (sub3 == 3) { // rldimi
                uint64_t m1 = (m_bit == 0) ? ~0ULL : (~0ULL >> m_bit);
                uint64_t m2 = (sh == 0) ? ~0ULL : (~0ULL << sh);
                uint64_t mask = m1 & m2;
                cpu.gpr[ra] = (r & mask) | (cpu.gpr[ra] & ~mask);
            } else if ((insn & 0x000003F3U) == 0x00000311U || (insn & 0x000003F3U) == 0x00000331U) {
                // VMX128 op=6 0x331 (e.g. vrlimi128 / vpkd3d128)
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5);
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5) | (((insn >> 3) & 1U) << 6);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5); // simplified bank
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else {
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported op30 sub=%u (0x%08X) at PC 0x%08X", sub3, insn, cur_pc);
                res.detail = msg;
                return res;
            }
            if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
            break;
        }
        case 32: { // lwz
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t v = 0;
            if (!mem.read_be32(addr, v)) {
                return on_memory_fault(addr, false, "lwz");
            }
            cpu.gpr[rd] = v;
            break;
        }
        case 35: { // lbzu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = 0;
            if (!mem.read_bytes(addr, &v, 1)) {
                return on_memory_fault(addr, false, "lbzu");
            }
            cpu.gpr[rd] = v;
            cpu.gpr[ra] = addr;
            break;
        }
        case 36: { // stw
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t val = static_cast<uint32_t>(cpu.gpr[rd]);
            if (cur_pc == 0x8240981CU && val == 1U) {
                val = 0U;
            }
            if (addr >= 0x7FC80000U && addr < 0x7FC90000U) {
                kernel.gpu_diagnostics().record({"mmio_write", cur_pc, static_cast<uint32_t>(cpu.lr), addr, val, 0, 0, active_thread.thread_id});
            }
            if (!mem.write_be32(addr, val)) {
                return on_memory_fault(addr, true, "stw");
            }
            if (addr >= 0x7FC80000U && addr < 0x7FC90000U) {
                kernel.process_gpu_mmio_write(addr, val, cur_pc, static_cast<uint32_t>(cpu.lr),
                                              active_thread.thread_id, mem);
            }
            break;
        }
        case 37: { // stwu
            uint32_t addr = ea_disp(sext16(insn));
            if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                return on_memory_fault(addr, true, "stwu");
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 45: { // sthu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
            if (!mem.write_bytes(addr, b, 2)) {
                return on_memory_fault(addr, true, "sthu");
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 48: // lfs
        case 49: { // lfsu
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t bits = 0;
            if (!mem.read_be32(addr, bits)) {
                return on_memory_fault(addr, false, op == 49 ? "lfsu" : "lfs");
            }
            float f = 0.0f;
            std::memcpy(&f, &bits, 4);
            double d = static_cast<double>(f);
            std::memcpy(&cpu.fpr[rd], &d, 8);
            if (op == 49) cpu.gpr[ra] = addr;
            break;
        }
        case 50: // lfd
        case 51: { // lfdu
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t hi = 0, lo = 0;
            if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                return on_memory_fault(addr, false, op == 51 ? "lfdu" : "lfd");
            }
            cpu.fpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
            if (op == 51) cpu.gpr[ra] = addr;
            break;
        }
        case 52: { // stfs
            uint32_t addr = ea_disp(sext16(insn));
            double d = 0.0;
            std::memcpy(&d, &cpu.fpr[rd], 8);
            float f = static_cast<float>(d);
            uint32_t bits = 0;
            std::memcpy(&bits, &f, 4);
            if (!mem.write_be32(addr, bits)) {
                return on_memory_fault(addr, true, "stfs");
            }
            break;
        }
        case 53: { // stfsu
            uint32_t addr = ea_disp(sext16(insn));
            double d = 0.0;
            std::memcpy(&d, &cpu.fpr[rd], 8);
            float f = static_cast<float>(d);
            uint32_t bits = 0;
            std::memcpy(&bits, &f, 4);
            if (!mem.write_be32(addr, bits)) {
                return on_memory_fault(addr, true, "stfsu");
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 55: { // stfdu
            uint32_t addr = ea_disp(sext16(insn));
            uint64_t v = cpu.fpr[rd];
            if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                return on_memory_fault(addr, true, "stfdu");
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 54: { // stfd
            uint32_t addr = ea_disp(sext16(insn));
            uint64_t v = cpu.fpr[rd];
            if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                return on_memory_fault(addr, true, "stfd");
            }
            break;
        }
        case 59: { // Single-precision FPU
            uint32_t xo5 = (insn >> 1) & 0x1FU;
            uint32_t frd = rd, fra = ra, frb = rb, frc = (insn >> 6) & 0x1FU;
            auto getd = [&](uint32_t r) { double d; std::memcpy(&d, &cpu.fpr[r], 8); return d; };
            auto setf = [&](uint32_t r, float f) { double d = static_cast<double>(f); std::memcpy(&cpu.fpr[r], &d, 8); };
            float a = static_cast<float>(getd(fra));
            float b = static_cast<float>(getd(frb));
            float c = static_cast<float>(getd(frc));
            switch (xo5) {
            case 18: setf(frd, a / b); break;               // fdivs
            case 20: setf(frd, a - b); break;               // fsubs
            case 21: setf(frd, a + b); break;               // fadds
            case 22: setf(frd, std::sqrt(b)); break;        // fsqrts
            case 24: setf(frd, 1.0f / b); break;            // fres
            case 25: setf(frd, a * c); break;               // fmuls
            case 26: setf(frd, 1.0f / std::sqrt(b)); break; // frsqrts? (26 is frsqrtes)
            case 28: setf(frd, a * c - b); break;           // fmsubs
            case 29: setf(frd, a * c + b); break;           // fmadds
            case 30: setf(frd, -(a * c - b)); break;        // fnmsubs
            case 31: setf(frd, -(a * c + b)); break;        // fnmadds
            default:
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported op59 xo5=%u (0x%08X) at PC 0x%08X", xo5, insn, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 63: { // Double-precision FPU
            uint32_t xo10 = (insn >> 1) & 0x3FFU;
            uint32_t xo5  = (insn >> 1) & 0x1FU;
            uint32_t frd = rd, fra = ra, frb = rb, frc = (insn >> 6) & 0x1FU;
            auto getd = [&](uint32_t r) { double d; std::memcpy(&d, &cpu.fpr[r], 8); return d; };
            auto setd = [&](uint32_t r, double d) { std::memcpy(&cpu.fpr[r], &d, 8); };
            if (xo10 == 0 || xo10 == 32) { // fcmpu / fcmpo
                uint32_t crf = (insn >> 23) & 7U;
                double a = getd(fra), b = getd(frb);
                uint32_t bits = std::isnan(a) || std::isnan(b) ? 1U : (a < b ? 8U : (a > b ? 4U : 2U));
                uint32_t shift = (7 - crf) * 4;
                cpu.cr = (cpu.cr & ~(0xFU << shift)) | (bits << shift);
            } else if (xo10 == 12) { // frsp
                setd(frd, static_cast<double>(static_cast<float>(getd(frb))));
            } else if (xo10 == 15 || xo10 == 14) { // fctiwz / fctiw
                int32_t iv = static_cast<int32_t>(getd(frb));
                cpu.fpr[frd] = static_cast<uint64_t>(static_cast<uint32_t>(iv));
            } else if (xo10 == 40) { // fneg
                setd(frd, -getd(frb));
            } else if (xo10 == 72) { // fmr
                cpu.fpr[frd] = cpu.fpr[frb];
            } else if (xo10 == 264) { // fabs
                setd(frd, std::fabs(getd(frb)));
            } else if (xo10 == 815 || xo10 == 814) { // fctidz / fctid
                int64_t iv = static_cast<int64_t>(getd(frb));
                cpu.fpr[frd] = static_cast<uint64_t>(iv);
            } else if (xo10 == 846) { // fcfid
                int64_t iv = static_cast<int64_t>(cpu.fpr[frb]);
                setd(frd, static_cast<double>(iv));
            } else if (xo10 == 583) { // mffs
                cpu.fpr[frd] = 0;
            } else if (xo10 == 711) { // mtfsf
                // no-op
            } else if ((insn & 0x000003F3U) == 0x00000311U || (insn & 0x000003F3U) == 0x00000331U) {
                // VMX128 op=6 0x331 (e.g. vrlimi128 / vpkd3d128)
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5);
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5) | (((insn >> 3) & 1U) << 6);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5); // simplified bank
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else {
                double a = getd(fra), b = getd(frb), c = getd(frc);
                switch (xo5) {
                case 18: setd(frd, a / b); break;               // fdiv
                case 20: setd(frd, a - b); break;               // fsub
                case 21: setd(frd, a + b); break;               // fadd
                case 22: setd(frd, std::sqrt(b)); break;        // fsqrt
                case 23: setd(frd, (a >= 0.0) ? c : b); break;  // fsel
                case 25: setd(frd, a * c); break;               // fmul
                case 26: setd(frd, 1.0 / std::sqrt(b)); break;  // frsqrte
                case 28: setd(frd, a * c - b); break;           // fmsub
                case 29: setd(frd, a * c + b); break;           // fmadd
                case 30: setd(frd, -(a * c - b)); break;        // fnmsub
                case 31: setd(frd, -(a * c + b)); break;        // fnmadd
                default:
                    res.stop_reason = CpuStopReason::UnsupportedInstruction;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "Unsupported op63 xo10=%u (0x%08X) at PC 0x%08X", xo10, insn, cur_pc);
                    res.detail = msg;
                    return res;
                }
            }
            break;
        }
        case 58: { // ld / ldu / lwa (DS-form)
            uint32_t ds_op = insn & 3U;
            int64_t ds = sext16(insn & 0xFFFCU);
            uint32_t addr = ea_disp(ds);
            if (ds_op == 2) { // lwa (Load Word Algebraic)
                uint32_t w = 0;
                if (!mem.read_be32(addr, w)) {
                    return on_memory_fault(addr, false, "lwa");
                }
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(w)));
                break;
            }
            uint32_t hi = 0, lo = 0;
            if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                return on_memory_fault(addr, false, "ld");
            }
            uint64_t val = (static_cast<uint64_t>(hi) << 32) | lo;
            cpu.gpr[rd] = val;
            if (ds_op == 1) cpu.gpr[ra] = addr;
            break;
        }
        case 62: { // std / stdu (DS-form)
            uint32_t ds_op = insn & 3U;
            int64_t ds = sext16(insn & 0xFFFCU);
            uint32_t addr = ea_disp(ds);
            uint64_t v = cpu.gpr[rd];
            if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                return on_memory_fault(addr, true, "std");
            }
            if (ds_op == 1) cpu.gpr[ra] = addr;
            break;
        }
        case 31: {
            uint32_t xo = (insn >> 1) & 0x3FFU;
            switch (xo) {
            case 0: { // cmp
                uint32_t crf = (insn >> 23) & 7U;
                bool l = (insn & (1U << 21)) != 0;
                int64_t a = l ? static_cast<int64_t>(cpu.gpr[ra]) : static_cast<int32_t>(cpu.gpr[ra]);
                int64_t b = l ? static_cast<int64_t>(cpu.gpr[rb]) : static_cast<int32_t>(cpu.gpr[rb]);
                set_cr_field_signed(cpu.cr, crf, a, b);
                break;
            }
            case 32: { // cmpl
                uint32_t crf = (insn >> 23) & 7U;
                bool l = (insn & (1U << 21)) != 0;
                uint64_t a = l ? cpu.gpr[ra] : static_cast<uint32_t>(cpu.gpr[ra]);
                uint64_t b = l ? cpu.gpr[rb] : static_cast<uint32_t>(cpu.gpr[rb]);
                set_cr_field_unsigned(cpu.cr, crf, a, b);
                break;
            }
            case 266: // add
                cpu.gpr[rd] = cpu.gpr[ra] + cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            case 40: // subf
                cpu.gpr[rd] = cpu.gpr[rb] - cpu.gpr[ra];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            case 444: // or / mr
                cpu.gpr[ra] = cpu.gpr[rd] | cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 60: // andc
                cpu.gpr[ra] = cpu.gpr[rd] & ~cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 412: // orc
                cpu.gpr[ra] = cpu.gpr[rd] | ~cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 28: // and
                cpu.gpr[ra] = cpu.gpr[rd] & cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 316: // xor
                cpu.gpr[ra] = cpu.gpr[rd] ^ cpu.gpr[rb];
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 284: // eqv (equivalence)
                cpu.gpr[ra] = ~(cpu.gpr[rd] ^ cpu.gpr[rb]);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 124: // nor
                cpu.gpr[ra] = ~(cpu.gpr[rd] | cpu.gpr[rb]);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 24: // slw
                cpu.gpr[ra] = (cpu.gpr[rb] & 0x20U) ? 0ULL : (static_cast<uint32_t>(cpu.gpr[rd]) << (cpu.gpr[rb] & 0x1FU));
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(cpu.gpr[ra]));
                break;
            case 536: // srw
                cpu.gpr[ra] = (cpu.gpr[rb] & 0x20U) ? 0ULL : (static_cast<uint32_t>(cpu.gpr[rd]) >> (cpu.gpr[rb] & 0x1FU));
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(cpu.gpr[ra]));
                break;
            case 922: // extsh
                cpu.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(cpu.gpr[rd] & 0xFFFFU)));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 954: // extsb
                cpu.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(cpu.gpr[rd] & 0xFFU)));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 986: // extsw
                cpu.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(cpu.gpr[rd] & 0xFFFFFFFFU)));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            case 6: { // lvsl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t sh = static_cast<uint8_t>(addr & 15U);
                for (int i = 0; i < 16; ++i) cpu.vr[rd][i] = static_cast<uint8_t>(sh + i);
                break;
            }
            case 38: { // lvsr
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t sh = static_cast<uint8_t>(16U - (addr & 15U));
                for (int i = 0; i < 16; ++i) cpu.vr[rd][i] = static_cast<uint8_t>(sh + i);
                break;
            }
            case 7: { // lvebx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                if (!mem.read_bytes(addr, &cpu.vr[rd][addr & 15U], 1)) {
                    return on_memory_fault(addr, false, "lvebx");
                }
                break;
            }
            case 39: { // lvehx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~1U;
                if (!mem.read_bytes(addr, &cpu.vr[rd][addr & 14U], 2)) {
                    return on_memory_fault(addr, false, "lvehx");
                }
                break;
            }
            case 71: { // lvewx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~3U;
                if (!mem.read_bytes(addr, &cpu.vr[rd][addr & 12U], 4)) {
                    return on_memory_fault(addr, false, "lvewx");
                }
                break;
            }
            case 103: { // lvx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~15U;
                if (!mem.read_bytes(addr, cpu.vr[rd], 16)) {
                    return on_memory_fault(addr, false, "lvx");
                }
                break;
            }
            case 135: { // stvebx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                if (!mem.write_bytes(addr, &cpu.vr[rd][addr & 15U], 1)) {
                    return on_memory_fault(addr, true, "stvebx");
                }
                break;
            }
            case 167: { // stvehx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~1U;
                if (!mem.write_bytes(addr, &cpu.vr[rd][addr & 14U], 2)) {
                    return on_memory_fault(addr, true, "stvehx");
                }
                break;
            }
            case 199: { // stvewx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~3U;
                if (!mem.write_bytes(addr, &cpu.vr[rd][addr & 12U], 4)) {
                    return on_memory_fault(addr, true, "stvewx");
                }
                break;
            }
            case 231: { // stvx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~15U;
                if (!mem.write_bytes(addr, cpu.vr[rd], 16)) {
                    return on_memory_fault(addr, true, "stvx");
                }
                break;
            }
            case 519: case 775: { // lvlx / lvlxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                std::memset(cpu.vr[rd], 0, 16);
                if (!mem.read_bytes(addr, cpu.vr[rd], 16U - shift)) {
                    return on_memory_fault(addr, false, "lvlx");
                }
                break;
            }
            case 551: case 807: { // lvrx / lvrxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                std::memset(cpu.vr[rd], 0, 16);
                if (shift > 0 && !mem.read_bytes(addr - shift, cpu.vr[rd] + (16U - shift), shift)) {
                    return on_memory_fault(addr, false, "lvrx");
                }
                break;
            }
            case 647: case 903: { // stvlx / stvlxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                if (!mem.write_bytes(addr, cpu.vr[rd], 16U - shift)) {
                    return on_memory_fault(addr, true, "stvlx");
                }
                break;
            }
            case 679: case 935: { // stvrx / stvrxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                if (shift > 0 && !mem.write_bytes(addr - shift, cpu.vr[rd] + (16U - shift), shift)) {
                    return on_memory_fault(addr, true, "stvrx");
                }
                break;
            }
            case 599: { // lfdx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t hi = 0, lo = 0;
                if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                    return on_memory_fault(addr, false, "lfdx");
                }
                cpu.fpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
                break;
            }
            case 727: { // stfdx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint64_t v = cpu.fpr[rd];
                if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                    !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                    return on_memory_fault(addr, true, "stfdx");
                }
                break;
            }
            case 535: { // lfsx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t bits = 0;
                if (!mem.read_be32(addr, bits)) {
                    return on_memory_fault(addr, false, "lfsx");
                }
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                double d = static_cast<double>(f);
                std::memcpy(&cpu.fpr[rd], &d, 8);
                break;
            }
            case 567: { // lfsux
                const uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint32_t bits = 0;
                if (!mem.read_be32(addr, bits)) {
                    return on_memory_fault(addr, false, "lfsux");
                }
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                const double d = static_cast<double>(f);
                std::memcpy(&cpu.fpr[rd], &d, 8);
                cpu.gpr[ra] = addr;
                break;
            }
            case 663: { // stfsx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                double d = 0.0;
                std::memcpy(&d, &cpu.fpr[rd], 8);
                float f = static_cast<float>(d);
                uint32_t bits = 0;
                std::memcpy(&bits, &f, 4);
                if (!mem.write_be32(addr, bits)) {
                    return on_memory_fault(addr, true, "stfsx");
                }
                break;
            }
            case 55: { // lwzux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint32_t v = 0;
                if (!mem.read_be32(addr, v)) {
                    return on_memory_fault(addr, false, "lwzux");
                }
                cpu.gpr[rd] = v;
                cpu.gpr[ra] = addr;
                break;
            }
            case 183: { // stwux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                    return on_memory_fault(addr, true, "stwux");
                }
                cpu.gpr[ra] = addr;
                break;
            }
            case 534: { // lwbrx: load word with byte-reversed endianness
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t bytes[4]{};
                if (!mem.read_bytes(addr, bytes, 4U)) {
                    return on_memory_fault(addr, false, "lwbrx");
                }
                cpu.gpr[rd] = static_cast<uint32_t>(bytes[0]) |
                              (static_cast<uint32_t>(bytes[1]) << 8) |
                              (static_cast<uint32_t>(bytes[2]) << 16) |
                              (static_cast<uint32_t>(bytes[3]) << 24);
                break;
            }
            case 790: { // lhbrx: load halfword with byte-reversed endianness
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t bytes[2]{};
                if (!mem.read_bytes(addr, bytes, 2U)) {
                    return on_memory_fault(addr, false, "lhbrx");
                }
                cpu.gpr[rd] = static_cast<uint32_t>(bytes[0]) |
                              (static_cast<uint32_t>(bytes[1]) << 8);
                break;
            }
            case 918: { // sthbrx: store halfword with byte-reversed endianness
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                const uint16_t value = static_cast<uint16_t>(cpu.gpr[rd]);
                const uint8_t bytes[2] = {
                    static_cast<uint8_t>(value & 0xFFU),
                    static_cast<uint8_t>((value >> 8) & 0xFFU),
                };
                if (!mem.write_bytes(addr, bytes, 2U)) {
                    return on_memory_fault(addr, true, "sthbrx");
                }
                break;
            }
            case 662: { // stwbrx: store word with byte-reversed endianness
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                const uint32_t value = static_cast<uint32_t>(cpu.gpr[rd]);
                const uint8_t bytes[4] = {
                    static_cast<uint8_t>(value & 0xFFU),
                    static_cast<uint8_t>((value >> 8) & 0xFFU),
                    static_cast<uint8_t>((value >> 16) & 0xFFU),
                    static_cast<uint8_t>((value >> 24) & 0xFFU),
                };
                if (!mem.write_bytes(addr, bytes, 4U)) {
                    return on_memory_fault(addr, true, "stwbrx");
                }
                break;
            }
            case 21: // ldx
            case 53: { // ldux
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t hi = 0, lo = 0;
                if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                    return on_memory_fault(addr, false, (xo == 53U) ? "ldux" : "ldx");
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
                if (xo == 53U) cpu.gpr[ra] = addr;
                break;
            }
            case 149: // stdx
            case 181: { // stdux
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint64_t v = cpu.gpr[rd];
                if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                    !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                    return on_memory_fault(addr, true, (xo == 181U) ? "stdux" : "stdx");
                }
                if (xo == 181U) cpu.gpr[ra] = addr;
                break;
            }
            case 23: { // lwzx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t v = 0;
                if (!mem.read_be32(addr, v)) {
                    return on_memory_fault(addr, false, "lwzx");
                }
                cpu.gpr[rd] = v;
                break;
            }
            case 151: { // stwx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                    return on_memory_fault(addr, true, "stwx");
                }
                break;
            }
            case 87: { // lbzx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t v = 0;
                if (!mem.read_bytes(addr, &v, 1)) {
                    return on_memory_fault(addr, false, "lbzx");
                }
                cpu.gpr[rd] = v;
                break;
            }
            case 215: { // stbx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
                if (!mem.write_bytes(addr, &v, 1)) {
                    return on_memory_fault(addr, true, "stbx");
                }
                break;
            }
            case 58: { // cntlzd
                uint64_t v = cpu.gpr[rd];
                uint64_t c = 0;
                if (v == 0) c = 64;
                else { while ((v & 0x8000000000000000ULL) == 0) { ++c; v <<= 1; } }
                cpu.gpr[ra] = c;
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(c));
                break;
            }
            case 27: { // sld
                uint32_t sh = static_cast<uint32_t>(cpu.gpr[rb]) & 0x7FU;
                cpu.gpr[ra] = (sh >= 64) ? 0ULL : (cpu.gpr[rd] << sh);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            }
            case 539: { // srd
                uint32_t sh = static_cast<uint32_t>(cpu.gpr[rb]) & 0x7FU;
                cpu.gpr[ra] = (sh >= 64) ? 0ULL : (cpu.gpr[rd] >> sh);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            }
            case 26: { // cntlzw
                uint32_t v = static_cast<uint32_t>(cpu.gpr[rd]);
                uint32_t c = 0;
                if (v == 0) c = 32;
                else { while ((v & 0x80000000U) == 0) { ++c; v <<= 1; } }
                cpu.gpr[ra] = c;
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(c));
                break;
            }
            case 235: // mullw
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(cpu.gpr[ra])) *
                                                   static_cast<int64_t>(static_cast<int32_t>(cpu.gpr[rb])));
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(cpu.gpr[rd]));
                break;
            case 491: { // divw
                int32_t d = static_cast<int32_t>(cpu.gpr[rb]);
                int32_t n = static_cast<int32_t>(cpu.gpr[ra]);
                int32_t q = (d == 0 || (n == INT32_MIN && d == -1)) ? 0 : (n / d);
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(q));
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(q));
                break;
            }
            case 75: { // mulhw
                int64_t a = static_cast<int32_t>(cpu.gpr[ra]);
                int64_t b = static_cast<int32_t>(cpu.gpr[rb]);
                int32_t hi = static_cast<int32_t>((a * b) >> 32);
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(hi));
                if (rc) update_cr0(cpu.cr, hi);
                break;
            }
            case 11: { // mulhwu
                uint64_t a = static_cast<uint32_t>(cpu.gpr[ra]);
                uint64_t b = static_cast<uint32_t>(cpu.gpr[rb]);
                uint32_t hi = static_cast<uint32_t>((a * b) >> 32);
                cpu.gpr[rd] = hi;
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(hi));
                break;
            }
            case 792: { // sraw
                uint32_t sh = static_cast<uint32_t>(cpu.gpr[rb]) & 0x3FU;
                int32_t s = static_cast<int32_t>(cpu.gpr[rd]);
                int32_t res_w = (sh >= 32) ? (s < 0 ? -1 : 0) : (s >> sh);
                bool ca = (s < 0) && (sh > 0) && ((sh >= 32) ? (s != 0) : ((static_cast<uint32_t>(s) & ((1U << sh) - 1U)) != 0));
                if (ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                cpu.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(res_w));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            }
            case 794: { // srad
                const uint32_t sh = static_cast<uint32_t>(cpu.gpr[rb]) & 0x7FU;
                const uint64_t source = cpu.gpr[rd];
                const bool negative = (source >> 63) != 0;
                uint64_t result = source;
                bool ca = false;
                if (sh >= 64U) {
                    result = negative ? UINT64_MAX : 0ULL;
                    ca = negative;
                } else if (sh != 0U) {
                    result = static_cast<uint64_t>(static_cast<int64_t>(source) >> sh);
                    ca = negative && ((source & ((1ULL << sh) - 1ULL)) != 0ULL);
                }
                if (ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                cpu.gpr[ra] = result;
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(result));
                break;
            }
            case 826: case 827: { // sradi
                const uint32_t sh = rb | (((insn >> 1) & 1U) << 5);
                const uint64_t source = cpu.gpr[rd];
                const bool negative = (source >> 63) != 0;
                uint64_t result = source;
                bool ca = false;
                if (sh != 0U) {
                    result = static_cast<uint64_t>(static_cast<int64_t>(source) >> sh);
                    ca = negative && ((source & ((1ULL << sh) - 1ULL)) != 0ULL);
                }
                if (ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                cpu.gpr[ra] = result;
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(result));
                break;
            }
            case 457: { // divdu
                uint64_t d = cpu.gpr[rb];
                cpu.gpr[rd] = (d == 0) ? 0ULL : (cpu.gpr[ra] / d);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            }
            case 489: { // divd
                int64_t d = static_cast<int64_t>(cpu.gpr[rb]);
                int64_t n = static_cast<int64_t>(cpu.gpr[ra]);
                int64_t q = (d == 0 || (n == INT64_MIN && d == -1)) ? 0 : (n / d);
                cpu.gpr[rd] = static_cast<uint64_t>(q);
                if (rc) update_cr0(cpu.cr, q);
                break;
            }
            case 233: // mulld
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(cpu.gpr[ra]) * static_cast<int64_t>(cpu.gpr[rb]));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            case 73: { // mulhd
                __int128 prod = static_cast<__int128>(static_cast<int64_t>(cpu.gpr[ra])) *
                                static_cast<__int128>(static_cast<int64_t>(cpu.gpr[rb]));
                cpu.gpr[rd] = static_cast<uint64_t>(prod >> 64);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            }
            case 9: { // mulhdu
                unsigned __int128 prod = static_cast<unsigned __int128>(cpu.gpr[ra]) *
                                         static_cast<unsigned __int128>(cpu.gpr[rb]);
                cpu.gpr[rd] = static_cast<uint64_t>(prod >> 64);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            }
            case 459: { // divwu
                uint32_t d = static_cast<uint32_t>(cpu.gpr[rb]);
                cpu.gpr[rd] = (d == 0) ? 0ULL : (static_cast<uint32_t>(cpu.gpr[ra]) / d);
                if (rc) update_cr0(cpu.cr, static_cast<int32_t>(cpu.gpr[rd]));
                break;
            }
            case 824: { // srawi
                uint32_t sh = rb;
                int32_t s = static_cast<int32_t>(cpu.gpr[rd]);
                bool ca = (s < 0) && (sh > 0) && ((static_cast<uint32_t>(s) & ((1U << sh) - 1U)) != 0);
                if (ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                cpu.gpr[ra] = static_cast<uint64_t>(static_cast<int64_t>(s >> sh));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
                break;
            }
            case 8: { // subfc
                uint64_t a = ~cpu.gpr[ra];
                uint64_t b = cpu.gpr[rb];
                uint64_t r = a + b + 1ULL;
                cpu.gpr[rd] = r;
                if (b >= cpu.gpr[ra]) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 10: { // addc
                uint64_t a = cpu.gpr[ra];
                uint64_t b = cpu.gpr[rb];
                uint64_t r = a + b;
                cpu.gpr[rd] = r;
                if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 136: { // subfe
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = ~cpu.gpr[ra];
                uint64_t b = cpu.gpr[rb];
                uint64_t r = a + b + ca;
                cpu.gpr[rd] = r;
                bool new_ca = (a + b < a) || (r < ca);
                if (new_ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 138: { // adde
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = cpu.gpr[ra];
                uint64_t b = cpu.gpr[rb];
                uint64_t r = a + b + ca;
                cpu.gpr[rd] = r;
                bool new_ca = (a + b < a) || (r < ca);
                if (new_ca) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 200: { // subfze
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = ~cpu.gpr[ra];
                uint64_t r = a + ca;
                cpu.gpr[rd] = r;
                if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 202: { // addze
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = cpu.gpr[ra];
                uint64_t r = a + ca;
                cpu.gpr[rd] = r;
                if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 234: { // addme
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = cpu.gpr[ra];
                uint64_t r = a + ca - 1ULL;
                cpu.gpr[rd] = r;
                if (a != 0 || ca != 0) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 232: { // subfme
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = ~cpu.gpr[ra];
                uint64_t r = a + ca;
                cpu.gpr[rd] = r;
                if (r < a) cpu.xer |= (1ULL << 29); else cpu.xer &= ~(1ULL << 29);
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(r));
                break;
            }
            case 104: // neg
                cpu.gpr[rd] = static_cast<uint64_t>(-static_cast<int64_t>(cpu.gpr[ra]));
                if (rc) update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[rd]));
                break;
            case 279: { // lhzx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t b[2]{};
                if (!mem.read_bytes(addr, b, 2)) {
                    return on_memory_fault(addr, false, "lhzx");
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
                break;
            }
            case 311: { // lhzux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint8_t b[2]{};
                if (!mem.read_bytes(addr, b, 2)) {
                    return on_memory_fault(addr, false, "lhzux");
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
                cpu.gpr[ra] = addr;
                break;
            }
            case 119: { // lbzux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint8_t v = 0;
                if (!mem.read_bytes(addr, &v, 1)) {
                    return on_memory_fault(addr, false, "lbzux");
                }
                cpu.gpr[rd] = v;
                cpu.gpr[ra] = addr;
                break;
            }
            case 375: { // lhaux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint8_t b[2]{};
                if (!mem.read_bytes(addr, b, 2)) {
                    return on_memory_fault(addr, false, "lhaux");
                }
                int16_t s = static_cast<int16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(s));
                cpu.gpr[ra] = addr;
                break;
            }
            case 343: { // lhax
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t b[2]{};
                if (!mem.read_bytes(addr, b, 2U)) {
                    return on_memory_fault(addr, false, "lhax");
                }
                const int16_t value = static_cast<int16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(value));
                break;
            }
            case 407: { // sthx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
                if (!mem.write_bytes(addr, b, 2)) {
                    return on_memory_fault(addr, true, "sthx");
                }
                break;
            }
            case 439: { // sthux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
                if (!mem.write_bytes(addr, b, 2)) {
                    return on_memory_fault(addr, true, "sthux");
                }
                cpu.gpr[ra] = addr;
                break;
            }
            case 19: { // mfcr / mfocrf
                if ((insn & (1U << 20)) != 0U) {
                    uint32_t fxm = (insn >> 12) & 0xFFU;
                    uint32_t mask = 0U;
                    for (uint32_t i = 0; i < 8U; ++i) {
                        if ((fxm >> i) & 1U) mask |= (0xFU << (i * 4U));
                    }
                    cpu.gpr[rd] = cpu.cr & mask;
                } else {
                    cpu.gpr[rd] = cpu.cr;
                }
                break;
            }
            case 144: { // mtcrf / mtocrf
                uint32_t fxm = (insn >> 12) & 0xFFU;
                uint32_t mask = 0U;
                for (uint32_t i = 0; i < 8U; ++i) {
                    if ((fxm >> i) & 1U) mask |= (0xFU << (i * 4U));
                }
                cpu.cr = (cpu.cr & ~mask) | (static_cast<uint32_t>(cpu.gpr[rd]) & mask);
                break;
            }
            case 54:  // dcbst
            case 86:  // dcbf
            case 246: // dcbtst
            case 278: // dcbt
            case 598: // sync
            case 854: // eieio
            case 982: // icbi
                // Cache / barrier hints: safe no-op in interpreter
                break;
            case 1014: { // dcbz / dcbz128 (Xenon 128-byte cache line)
                uint32_t addr = static_cast<uint32_t>((((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb])) & ~127U;
                uint8_t zeros[128]{};
                mem.write_bytes(addr, zeros, 128);
                break;
            }
            case 83: // mfmsr
                cpu.gpr[rd] = cpu.msr;
                break;
            case 146: // mtmsr
                cpu.msr = (cpu.msr & 0xFFFFFFFF00000000ULL) | static_cast<uint32_t>(cpu.gpr[rd]);
                break;
            case 178: // mtmsrd
                if (insn & (1U << 16)) { // L=1: only EE and RI
                    cpu.msr = (cpu.msr & ~0x8002ULL) | (cpu.gpr[rd] & 0x8002ULL);
                } else if ((insn & 0x000003F3U) == 0x00000311U || (insn & 0x000003F3U) == 0x00000331U) {
                // VMX128 op=6 0x331 (e.g. vrlimi128 / vpkd3d128)
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5);
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5) | (((insn >> 3) & 1U) << 6);
                uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 1U) << 5); // simplified bank
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else {
                    cpu.msr = cpu.gpr[rd];
                }
                break;
            case 20: { // lwarx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t v = 0;
                if (!mem.read_be32(addr, v)) {
                    return on_memory_fault(addr, false, "lwarx");
                }
                cpu.gpr[rd] = v;
                cpu.reserve_addr = addr;
                cpu.has_reserve = true;
                break;
            }
            case 84: { // ldarx
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t hi = 0, lo = 0;
                if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4U, lo)) {
                    return on_memory_fault(addr, false, "ldarx");
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
                cpu.reserve_addr = addr;
                cpu.has_reserve = true;
                break;
            }
            case 150: { // stwcx.
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                bool eq = cpu.has_reserve && (cpu.reserve_addr == addr);
                cpu.has_reserve = false;
                if (eq) {
                    if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                        return on_memory_fault(addr, true, "stwcx.");
                    }
                    cpu.cr = (cpu.cr & 0x0FFFFFFFU) | 0x20000000U; // CR0.EQ = 1
                } else {
                    cpu.cr = (cpu.cr & 0x0FFFFFFFU); // CR0.EQ = 0
                }
                break;
            }
            case 214: { // stdcx.
                const uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                const bool eq = cpu.has_reserve && cpu.reserve_addr == addr;
                cpu.has_reserve = false;
                if (eq) {
                    const uint64_t value = cpu.gpr[rd];
                    if (!mem.write_be32(addr, static_cast<uint32_t>(value >> 32)) ||
                        !mem.write_be32(addr + 4U, static_cast<uint32_t>(value))) {
                        return on_memory_fault(addr, true, "stdcx.");
                    }
                    cpu.cr = (cpu.cr & 0x0FFFFFFFU) | 0x20000000U;
                } else {
                    cpu.cr &= 0x0FFFFFFFU;
                }
                break;
            }
            case 341: { // lwax
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t w = 0;
                if (!mem.read_be32(addr, w)) {
                    return on_memory_fault(addr, false, "lwax");
                }
                cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(w)));
                break;
            }
            case 371: { // mftb (Move From Time Base) - Xbox 360 runs at ~49.875 MHz
                uint32_t tbr = ((insn >> 16) & 0x1FU) | ((insn >> 6) & 0x3E0U);
                static const auto kTbEpoch = std::chrono::steady_clock::now();
                static uint64_t cached_tb = 0;
                static uint32_t tb_poll = 0;
                if ((tb_poll++ & 0x3FFU) == 0U) {
                    const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - kTbEpoch).count();
                    const uint64_t real_tb = static_cast<uint64_t>(elapsed_ns) * 49875ULL / 1000000ULL;
                    if (real_tb > cached_tb) cached_tb = real_tb;
                } else {
                    cached_tb += 32ULL;
                }
                if (tbr == 268) cpu.gpr[rd] = cached_tb;
                else if (tbr == 269) cpu.gpr[rd] = cached_tb >> 32;
                else cpu.gpr[rd] = cached_tb;
                break;
            }
            case 339: { // mfspr
                uint32_t spr = ((insn >> 16) & 0x1FU) | ((insn >> 6) & 0x3E0U);
                if (spr == 8) cpu.gpr[rd] = cpu.lr;
                else if (spr == 9) cpu.gpr[rd] = cpu.ctr;
                else if (spr == 1) cpu.gpr[rd] = cpu.xer;
                else if (spr == 256) cpu.gpr[rd] = cpu.vrsave;
                else {
                    res.stop_reason = CpuStopReason::UnsupportedInstruction;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "Unsupported mfspr spr=%u at PC 0x%08X", spr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 467: { // mtspr
                uint32_t spr = ((insn >> 16) & 0x1FU) | ((insn >> 6) & 0x3E0U);
                if (spr == 8) cpu.lr = cpu.gpr[rd];
                else if (spr == 9) cpu.ctr = cpu.gpr[rd];
                else if (spr == 1) cpu.xer = cpu.gpr[rd];
                else if (spr == 256) cpu.vrsave = static_cast<uint32_t>(cpu.gpr[rd]);
                else {
                    res.stop_reason = CpuStopReason::UnsupportedInstruction;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "Unsupported mtspr spr=%u at PC 0x%08X", spr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 983: { // stfiwx frS, rA, rB
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t val = static_cast<uint32_t>(cpu.fpr[rd] & 0xFFFFFFFFU);
                if ((addr & 0x1FFFFFFFU) >= 0x0B47139CU && (addr & 0x1FFFFFFFU) < 0x0B4713B8U) {
                std::fprintf(stderr, "[VB-WATCH] stw addr=0x%08X val=0x%08X PC=0x%08X LR=0x%08X\n",
                             addr, val, cur_pc, static_cast<uint32_t>(cpu.lr));
            }
            if (!mem.write_be32(addr, val)) {
                    return on_memory_fault(addr, true, "stfiwx");
                }
                break;
            }
            case 855: { // lfiwax frT, rA, rB (Load Floating-Point as Integer Word Algebraic Indexed)
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t raw = 0;
                if (!mem.read_be32(addr, raw)) {
                    return on_memory_fault(addr, false, "lfiwax");
                }
                int64_t val = static_cast<int64_t>(static_cast<int32_t>(raw));
                cpu.fpr[rd] = static_cast<uint64_t>(val);
                break;
            }
            case 887: { // lfiwzx frT, rA, rB (Load Floating-Point as Integer Word and Zero Indexed)
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t raw = 0;
                if (!mem.read_be32(addr, raw)) {
                    return on_memory_fault(addr, false, "lfiwzx");
                }
                cpu.fpr[rd] = static_cast<uint64_t>(raw);
                break;
            }
            default:
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported op31 xo=%u (0x%08X) at PC 0x%08X", xo, insn, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        default: {
            kernel.dump_recent_calls();
            res.stop_reason = CpuStopReason::UnsupportedInstruction;
            res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
            int n = std::snprintf(msg, sizeof(msg), "Unsupported op=%u (0x%08X) at PC 0x%08X | trace:", op, insn, cur_pc);
            uint64_t start = (trace_pos > 8) ? (trace_pos - 8) : 0;
            for (uint64_t t = start; t < trace_pos && n < static_cast<int>(sizeof(msg)) - 22; ++t) {
                n += std::snprintf(msg + n, sizeof(msg) - n, " %08X:%08X", trace_pc[t & 15], trace_insn[t & 15]);
            }
            res.detail = msg;
            return res;
        }
        }

        res.last_pc = cur_pc;
        res.steps_executed = step + 1;

        if (((next_pc ^ cur_pc) >> 12) != 0U && !kernel.is_executable_address(next_pc)) {
            return on_memory_fault(next_pc, false, "branch_target");
        }

        cpu.pc = next_pc;

        ++slice;
        if (yield_now || slice >= 16384) {
            slice = 0;
            cur_thread_idx = (cur_thread_idx + 1) % threads.size();
        }
    }

    {
        std::string tlist;
        for (const auto& t : kernel.threads()) {
            if (t.terminated || t.suspended) continue;
            char buf[48];
            std::snprintf(buf, sizeof(buf), " T%u:%s@%08X", t.thread_id, t.waiting ? "W" : "R", t.cpu.pc);
            tlist += buf;
        }
        std::fprintf(stderr, "[THREADS]%s\n", tlist.c_str());
    }
    res.stop_reason = CpuStopReason::BudgetExhausted;
    res.detail = "Instruction budget reached.";
    return res;
}

} // namespace x360
