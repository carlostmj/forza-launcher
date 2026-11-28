#include "xenon_cpu.hpp"
#include "xenon_kernel.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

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

inline int64_t sext14(uint32_t v) {
    uint32_t x = v & 0x3FFFU;
    if (x & 0x2000U) x |= 0xFFFFC000U;
    return static_cast<int64_t>(static_cast<int32_t>(x));
}

inline uint32_t rotl32(uint32_t x, uint32_t n) {
    n &= 31U;
    return n == 0 ? x : ((x << n) | (x >> (32 - n)));
}

inline uint32_t ppc_mask32(uint32_t mb, uint32_t me) {
    uint32_t m_start = 0xFFFFFFFFU >> mb;
    uint32_t m_end = 0xFFFFFFFFU << (31 - me);
    return (mb <= me) ? (m_start & m_end) : (m_start | m_end);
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
    set_cr_field_signed(cr, 0, val, 0);
}

bool eval_bo_bi(uint32_t bo, uint32_t bi, uint32_t cr, uint64_t& ctr) {
    if ((bo & 0x04) == 0) {
        --ctr;
        bool ctr_ok = ((bo & 0x02) != 0) ? (ctr == 0) : (ctr != 0);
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

CpuRunResult run_xenon_scheduler(XenonKernel& kernel, GuestMemory& mem, uint64_t max_steps) {
    CpuRunResult res{};
    char msg[512];
    size_t cur_thread_idx = 0;
    uint32_t slice = 0;
    uint32_t trace_pc[128]{};
    uint32_t trace_insn[128]{};
    uint64_t trace_pos = 0;

    for (uint64_t step = 0; step < max_steps; ++step) {
        auto& threads = kernel.threads();
        if (threads.empty()) {
            res.stop_reason = CpuStopReason::AllThreadsTerminated;
            res.detail = "No threads registered.";
            return res;
        }

        // Wake up any threads waiting on a terminated thread, signaled event, or positive semaphore
        auto& events = kernel.events();
        auto& semaphores = kernel.semaphores();
        for (auto& wt : threads) {
            if (wt.waiting && wt.wait_handle != 0) {
                bool woke = false;
                for (const auto& target : threads) {
                    if (target.handle == wt.wait_handle && target.terminated) {
                        wt.waiting = false;
                        wt.wait_handle = 0;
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
                            wt.cpu.gpr[3] = 0; // STATUS_WAIT_0
                            break;
                        }
                    }
                }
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
            for (const auto& t : threads) {
                std::fprintf(stderr, "[SCHED END] T%u handle=0x%X PC=0x%08X LR=0x%08X susp=%d term=%d wait=%d wait_h=0x%X\n",
                             t.thread_id, t.handle, t.cpu.pc, static_cast<uint32_t>(t.cpu.lr),
                             t.suspended ? 1 : 0, t.terminated ? 1 : 0, t.waiting ? 1 : 0, t.wait_handle);
            }
            res.stop_reason = CpuStopReason::AllThreadsTerminated;
            res.steps_executed = step;
            res.detail = "All threads terminated or suspended/waiting.";
            return res;
        }

        GuestThread& active_thread = threads[cur_thread_idx];
        XenonCpuState& cpu = active_thread.cpu;
        bool yield_now = false;
        uint32_t insn = 0;
        if (!mem.read_be32(cpu.pc, insn)) {
            res.stop_reason = CpuStopReason::UnmappedFetch;
            res.fault_pc = cpu.pc;
            res.steps_executed = step;
            std::snprintf(msg, sizeof(msg), "Unmapped instruction fetch at PC 0x%08X", cpu.pc);
            res.detail = msg;
            return res;
        }

        const uint32_t cur_pc = cpu.pc;
        trace_pc[trace_pos & 127] = cur_pc;
        trace_insn[trace_pos & 127] = insn;
        ++trace_pos;
        uint32_t next_pc = cur_pc + 4;

        if (cur_pc == 0x82C01038U || cur_pc == 0x82C0109CU || cur_pc == 0x8255AE10U || cur_pc == 0x8255AE44U || cur_pc == 0x82C00E50U) {
            std::fprintf(stderr, "[DBG BP] T%u PC=0x%08X LR=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X\n",
                         active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.lr),
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         static_cast<uint32_t>(cpu.gpr[5]));
        }

        if (cur_pc == 0x8255AE48U || cur_pc == 0x8255AE50U) {
            std::fprintf(stderr, "[DBG T%u] PC=0x%08X r3=0x%08X\n",
                         active_thread.thread_id, cur_pc, static_cast<uint32_t>(cpu.gpr[3]));
            if (cur_pc == 0x8255AE48U) {
                std::fprintf(stderr, "[DBG] Words 0x823ED888..0x823ED920:\n");
                for (uint32_t a = 0x823ED888U; a <= 0x823ED920U; a += 4) {
                    uint32_t w = 0;
                    mem.read_be32(a, w);
                    std::fprintf(stderr, "  0x%08X: 0x%08X\n", a, w);
                }
            }
        }
        const uint32_t op = (insn >> 26) & 0x3FU;
        const uint32_t rd = (insn >> 21) & 0x1FU;
        const uint32_t ra = (insn >> 16) & 0x1FU;
        const uint32_t rb = (insn >> 11) & 0x1FU;
        const bool rc = (insn & 1U) != 0;

        auto ea_disp = [&](int64_t disp) -> uint32_t {
            uint64_t base = (ra == 0) ? 0ULL : cpu.gpr[ra];
            return static_cast<uint32_t>(base + static_cast<uint64_t>(disp));
        };

        switch (op) {
        case 4: { // VMX128 (lvx128 / stvx128)
            uint32_t sub = insn & 0x000003F3U;
            uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 1U) << 5);
            uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~15U;
            if (sub == 0x00000003U || sub == 0x00000083U || sub == 0x00000103U || sub == 0x00000183U) { // lvx128 / lvxl128
                if (!mem.read_bytes(addr, cpu.vr[vd], 16)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lvx128 unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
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
            } else if ((insn & 0x7FFU) == 0x34CU) { // AltiVec vspltish vd, simm
                uint32_t vreg = (insn >> 21) & 0x1FU;
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint16_t val = static_cast<uint16_t>(simm);
                for (int i = 0; i < 16; i += 2) {
                    cpu.vr[vreg][i] = static_cast<uint8_t>((val >> 8) & 0xFFU);
                    cpu.vr[vreg][i + 1] = static_cast<uint8_t>(val & 0xFFU);
                }
            } else if ((insn & 0x7FFU) == 0x30CU || (insn & 0x7FFU) == 0x38CU) { // AltiVec vspltisb/vspltisw vd, simm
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
            } else if ((insn & 0x7FFU) == 0x104U) { // vslb
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = static_cast<uint8_t>(cpu.vr[ra][i] << (cpu.vr[rb][i] & 7U));
            } else if ((insn & 0x7FFU) == 0x204U) { // vsrb
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = static_cast<uint8_t>(cpu.vr[ra][i] >> (cpu.vr[rb][i] & 7U));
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
            } else if ((insn & 0x7FFU) == 0x404U) { // vand
                uint32_t vreg = (insn >> 21) & 0x1FU;
                for (int i = 0; i < 16; ++i) cpu.vr[vreg][i] = cpu.vr[ra][i] & cpu.vr[rb][i];
            } else if (sub == 0x00000043U || sub == 0x000000C3U || sub == 0x00000143U || sub == 0x000001C3U) { // stvx128 / stvxl128
                if (!mem.write_bytes(addr, cpu.vr[vd], 16)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stvx128 unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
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
            } else {
                res.stop_reason = CpuStopReason::UnsupportedInstruction;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "Unsupported VMX128 op=4 (0x%08X) at PC 0x%08X", insn, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 5: { // VMX128 3-operand float/vector ops (vaddfp128, vsubfp128, vmaddfp128, vor128, vxor128, etc.)
            uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 9) & 1U) << 5) | (((insn >> 4) & 1U) << 6);
            uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            uint32_t sub = (insn >> 4) & 0x3FU;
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
            if (sub == 0x00) { // vaddfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) + getf_lane(vb, w));
            } else if (sub == 0x04) { // vsubfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) - getf_lane(vb, w));
            } else if (sub == 0x08) { // vmulfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) * getf_lane(vb, w));
            } else if (sub == 0x0C) { // vmaddfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, getf_lane(va, w) * getf_lane(vb, w) + getf_lane(vd, w));
            } else if (sub == 0x10) { // vnmsubfp128
                for (int w = 0; w < 4; ++w) setf_lane(vd, w, -(getf_lane(va, w) * getf_lane(vb, w) - getf_lane(vd, w)));
            } else {
                // Other VMX128 op=5 vector ops (logical/compare/min/max)
                for (int i = 0; i < 16; ++i) cpu.vr[vd][i] = cpu.vr[va][i] | cpu.vr[vb][i];
            }
            break;
        }
        case 6: { // VMX128 (vspltisw128, vpermwi128, etc.)
            uint32_t sub = (insn >> 4) & 0x7FU;
            uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            if (sub == 0x77U || (insn & 0x000007F3U) == 0x00000770U) {
                // vspltisw128 vd, simm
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
                    std::memcpy(cpu.vr[vd] + w * 4, be, 4);
                }
            } else if ((insn & 0x000003F3U) == 0x000002B1U) {
                // vpermwi128 vd, vb, perm
                uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                uint8_t src[16];
                std::memcpy(src, cpu.vr[vb], 16);
                for (int w = 0; w < 4; ++w) {
                    uint32_t sel = (perm >> (6 - w * 2)) & 3U;
                    std::memcpy(cpu.vr[vd] + w * 4, src + sel * 4, 4);
                }
            } else {
                // Other VMX128 op=6 ops (vrlimi128, vpkd3d128, vupkd3d128, vcfsx128, etc.)
                std::memcpy(cpu.vr[vd], cpu.vr[vb], 16);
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
            next_pc = static_cast<uint32_t>(cpu.lr) & ~3U;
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
            cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(cpu.gpr[ra]) * simm);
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
            cpu.gpr[rd] = (ra == 0) ? static_cast<uint64_t>(simm) : (cpu.gpr[ra] + static_cast<uint64_t>(simm));
            break;
        }
        case 15: { // addis / lis
            int64_t simm = sext16(insn) << 16;
            cpu.gpr[rd] = (ra == 0) ? static_cast<uint64_t>(simm) : (cpu.gpr[ra] + static_cast<uint64_t>(simm));
            break;
        }
        case 16: { // bc / bcl
            uint32_t bo = rd;
            uint32_t bi = ra;
            int64_t bd = sext14(insn & 0xFFFCU);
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
        case 24: // ori
            cpu.gpr[ra] = cpu.gpr[rd] | (insn & 0xFFFFU);
            break;
        case 25: // oris
            cpu.gpr[ra] = cpu.gpr[rd] | (static_cast<uint64_t>(insn & 0xFFFFU) << 16);
            break;
        case 26: // xori
            cpu.gpr[ra] = cpu.gpr[rd] ^ (insn & 0xFFFFU);
            break;
        case 27: // xoris
            cpu.gpr[ra] = cpu.gpr[rd] ^ (static_cast<uint64_t>(insn & 0xFFFFU) << 16);
            break;
        case 28: { // andi.
            cpu.gpr[ra] = cpu.gpr[rd] & (insn & 0xFFFFU);
            update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
            break;
        }
        case 29: { // andis.
            cpu.gpr[ra] = cpu.gpr[rd] & (static_cast<uint64_t>(insn & 0xFFFFU) << 16);
            update_cr0(cpu.cr, static_cast<int64_t>(cpu.gpr[ra]));
            break;
        }
        case 33: { // lwzu
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t v = 0;
            if (!mem.read_be32(addr, v)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lwzu unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = v;
            cpu.gpr[ra] = addr;
            break;
        }
        case 34: { // lbz
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = 0;
            if (!mem.read_bytes(addr, &v, 1)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lbz unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = v;
            break;
        }
        case 38: { // stb
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
            if (!mem.write_bytes(addr, &v, 1)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stb unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 39: { // stbu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
            if (!mem.write_bytes(addr, &v, 1)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stbu unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 40: { // lhz
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lhz unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
            break;
        }
        case 41: { // lhzu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lhzu unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
            cpu.gpr[ra] = addr;
            break;
        }
        case 42: { // lha
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2]{};
            if (!mem.read_bytes(addr, b, 2)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lha unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            int16_t sval = static_cast<int16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
            cpu.gpr[rd] = static_cast<uint64_t>(static_cast<int64_t>(sval));
            break;
        }
        case 44: { // sth
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
            if (!mem.write_bytes(addr, b, 2)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "sth unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 30: { // 64-bit rotate (MD-form: rldicl, rldicr, rldic, rldimi)
            uint32_t sub3 = (insn >> 2) & 7U;
            uint32_t sh = ((insn >> 11) & 0x1FU) | (((insn >> 1) & 1U) << 5);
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
                uint64_t m2 = ~0ULL << sh;
                cpu.gpr[ra] = r & (m1 & m2);
            } else if (sub3 == 3) { // rldimi
                uint64_t m1 = (m_bit == 0) ? ~0ULL : (~0ULL >> m_bit);
                uint64_t m2 = ~0ULL << sh;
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
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lwz unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = v;
            break;
        }
        case 35: { // lbzu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t v = 0;
            if (!mem.read_bytes(addr, &v, 1)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lbzu unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[rd] = v;
            cpu.gpr[ra] = addr;
            break;
        }
        case 36: { // stw
            uint32_t addr = ea_disp(sext16(insn));
            if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stw unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            break;
        }
        case 37: { // stwu
            uint32_t addr = ea_disp(sext16(insn));
            if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stwu unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 45: { // sthu
            uint32_t addr = ea_disp(sext16(insn));
            uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
            if (!mem.write_bytes(addr, b, 2)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "sthu unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 48: { // lfs
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t bits = 0;
            if (!mem.read_be32(addr, bits)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lfs unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            float f = 0.0f;
            std::memcpy(&f, &bits, 4);
            double d = static_cast<double>(f);
            std::memcpy(&cpu.fpr[rd], &d, 8);
            break;
        }
        case 50: { // lfd
            uint32_t addr = ea_disp(sext16(insn));
            uint32_t hi = 0, lo = 0;
            if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "lfd unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.fpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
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
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stfs unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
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
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stfsu unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 55: { // stfdu
            uint32_t addr = ea_disp(sext16(insn));
            uint64_t v = cpu.fpr[rd];
            if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stfdu unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            cpu.gpr[ra] = addr;
            break;
        }
        case 54: { // stfd
            uint32_t addr = ea_disp(sext16(insn));
            uint64_t v = cpu.fpr[rd];
            if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "stfd unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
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
            uint32_t hi = 0, lo = 0;
            if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "ld unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
            }
            uint64_t val = (static_cast<uint64_t>(hi) << 32) | lo;
            if (ds_op == 2) val = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(lo)));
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
                res.stop_reason = CpuStopReason::UnmappedMemory;
                res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr;
                res.steps_executed = step;
                std::snprintf(msg, sizeof(msg), "std unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                res.detail = msg;
                return res;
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
            case 103: { // lvx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~15U;
                if (!mem.read_bytes(addr, cpu.vr[rd], 16)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lvx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 231: { // stvx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]) & ~15U;
                if (!mem.write_bytes(addr, cpu.vr[rd], 16)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stvx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 519: case 775: { // lvlx / lvlxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                std::memset(cpu.vr[rd], 0, 16);
                if (!mem.read_bytes(addr, cpu.vr[rd], 16U - shift)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lvlx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 551: case 807: { // lvrx / lvrxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                std::memset(cpu.vr[rd], 0, 16);
                if (shift > 0 && !mem.read_bytes(addr - shift, cpu.vr[rd] + (16U - shift), shift)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lvrx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 647: case 903: { // stvlx / stvlxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                if (!mem.write_bytes(addr, cpu.vr[rd], 16U - shift)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stvlx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 679: case 935: { // stvrx / stvrxl
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t shift = addr & 15U;
                if (shift > 0 && !mem.write_bytes(addr - shift, cpu.vr[rd] + (16U - shift), shift)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stvrx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 599: { // lfdx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t hi = 0, lo = 0;
                if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lfdx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.fpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
                break;
            }
            case 727: { // stfdx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint64_t v = cpu.fpr[rd];
                if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                    !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stfdx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 535: { // lfsx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t bits = 0;
                if (!mem.read_be32(addr, bits)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lfsx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                double d = static_cast<double>(f);
                std::memcpy(&cpu.fpr[rd], &d, 8);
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
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stfsx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 55: { // lwzux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                uint32_t v = 0;
                if (!mem.read_be32(addr, v)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lwzux unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = v;
                cpu.gpr[ra] = addr;
                break;
            }
            case 183: { // stwux
                uint32_t addr = static_cast<uint32_t>(cpu.gpr[ra] + cpu.gpr[rb]);
                if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stwux unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[ra] = addr;
                break;
            }
            case 21: { // ldx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t hi = 0, lo = 0;
                if (!mem.read_be32(addr, hi) || !mem.read_be32(addr + 4, lo)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "ldx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(hi) << 32) | lo;
                break;
            }
            case 149: { // stdx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint64_t v = cpu.gpr[rd];
                if (!mem.write_be32(addr, static_cast<uint32_t>(v >> 32)) ||
                    !mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU))) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stdx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 23: { // lwzx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint32_t v = 0;
                if (!mem.read_be32(addr, v)) {
                    kernel.dump_recent_calls();
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    int n = std::snprintf(msg, sizeof(msg), "lwzx unmapped read 0x%08X at PC 0x%08X | trace:", addr, cur_pc);
                    uint64_t start = (trace_pos > 8) ? (trace_pos - 8) : 0;
                    for (uint64_t t = start; t < trace_pos && n < static_cast<int>(sizeof(msg)) - 22; ++t) {
                        n += std::snprintf(msg + n, sizeof(msg) - n, " %08X:%08X", trace_pc[t & 15], trace_insn[t & 15]);
                    }
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = v;
                break;
            }
            case 151: { // stwx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                if (!mem.write_be32(addr, static_cast<uint32_t>(cpu.gpr[rd]))) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stwx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 87: { // lbzx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t v = 0;
                if (!mem.read_bytes(addr, &v, 1)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lbzx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = v;
                break;
            }
            case 215: { // stbx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t v = static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU);
                if (!mem.write_bytes(addr, &v, 1)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "stbx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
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
            case 202: { // addze
                uint64_t ca = (cpu.xer >> 29) & 1ULL;
                uint64_t a = cpu.gpr[ra];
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
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lhzx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = (static_cast<uint64_t>(b[0]) << 8) | b[1];
                break;
            }
            case 407: { // sthx
                uint32_t addr = static_cast<uint32_t>(((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb]);
                uint8_t b[2] = { static_cast<uint8_t>((cpu.gpr[rd] >> 8) & 0xFFU), static_cast<uint8_t>(cpu.gpr[rd] & 0xFFU) };
                if (!mem.write_bytes(addr, b, 2)) {
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "sthx unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                break;
            }
            case 86:  // dcbf
            case 246: // dcbtst
            case 278: // dcbt
            case 598: // sync
            case 854: // eieio
                // Cache / barrier hints: safe no-op in interpreter
                break;
            case 1014: { // dcbz (zero 32-byte cache line)
                uint32_t addr = static_cast<uint32_t>((((ra == 0) ? 0ULL : cpu.gpr[ra]) + cpu.gpr[rb])) & ~31U;
                uint8_t zeros[32]{};
                mem.write_bytes(addr, zeros, 32);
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
                    res.stop_reason = CpuStopReason::UnmappedMemory;
                    res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                    std::snprintf(msg, sizeof(msg), "lwarx unmapped read 0x%08X at PC 0x%08X", addr, cur_pc);
                    res.detail = msg;
                    return res;
                }
                cpu.gpr[rd] = v;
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
                        res.stop_reason = CpuStopReason::UnmappedMemory;
                        res.last_pc = cur_pc; res.fault_pc = cur_pc; res.fault_insn = insn; res.fault_addr = addr; res.steps_executed = step;
                        std::snprintf(msg, sizeof(msg), "stwcx. unmapped write 0x%08X at PC 0x%08X", addr, cur_pc);
                        res.detail = msg;
                        return res;
                    }
                    cpu.cr = (cpu.cr & 0x0FFFFFFFU) | 0x20000000U; // CR0.EQ = 1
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
                    cpu.cr = (cpu.cr & 0x0FFFFFFFU); // CR0.EQ = 0
                }
                break;
            }
            case 371: { // mftb (Move From Time Base)
                uint32_t tbr = ((insn >> 16) & 0x1FU) | ((insn >> 6) & 0x3E0U);
                uint64_t tb = (step + 1ULL) * 16ULL;
                if (tbr == 268) cpu.gpr[rd] = tb;
                else if (tbr == 269) cpu.gpr[rd] = tb >> 32;
                else cpu.gpr[rd] = tb;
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

        const bool in_code = (next_pc >= 0x82000000U && next_pc < 0x84000000U) ||
                             (next_pc >= 0x31000000U && next_pc < 0x31010000U);
        if (!in_code) {
            kernel.dump_recent_calls();
            res.stop_reason = CpuStopReason::UnmappedFetch;
            res.fault_pc = next_pc;
            res.fault_insn = insn;
            int n = std::snprintf(msg, sizeof(msg), "Jump outside code to 0x%08X from PC 0x%08X | trace:", next_pc, cur_pc);
            uint64_t start = (trace_pos > 8) ? (trace_pos - 8) : 0;
            for (uint64_t t = start; t < trace_pos && n < static_cast<int>(sizeof(msg)) - 22; ++t) {
                n += std::snprintf(msg + n, sizeof(msg) - n, " %08X:%08X", trace_pc[t & 15], trace_insn[t & 15]);
            }
            res.detail = msg;
            return res;
        }

        cpu.pc = next_pc;

        ++slice;
        if (yield_now || slice >= 512) {
            slice = 0;
            cur_thread_idx = (cur_thread_idx + 1) % threads.size();
        }
    }

    res.stop_reason = CpuStopReason::BudgetExhausted;
    res.detail = "Instruction budget reached.";
    return res;
}

} // namespace x360
