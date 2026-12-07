#include "xenon_re_lab.hpp"
#include "xenon_kernel.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <set>

namespace x360 {

void ExecTraceRing::push(uint32_t tid, uint32_t pc, uint32_t lr, uint32_t target, const std::string& mod) {
    ring_[write_pos_] = {tid, pc, lr, target, mod};
    write_pos_ = (write_pos_ + 1) % kCapacity;
    if (count_ < kCapacity) {
        ++count_;
    }
}

std::vector<ExecTraceEntry> ExecTraceRing::snapshot() const {
    std::vector<ExecTraceEntry> out;
    out.reserve(count_);
    const size_t start = (count_ == kCapacity) ? write_pos_ : 0;
    for (size_t i = 0; i < count_; ++i) {
        out.push_back(ring_[(start + i) % kCapacity]);
    }
    return out;
}

void ExecTraceRing::clear() {
    write_pos_ = 0;
    count_ = 0;
}

void GpuDiagnostics::record(const GpuDiagnosticEvent& event) {
    ring_[write_pos_] = event;
    ring_[write_pos_].sequence = next_sequence_++;
    write_pos_ = (write_pos_ + 1) % kCapacity;
    if (count_ < kCapacity) ++count_;
}

std::vector<GpuDiagnosticEvent> GpuDiagnostics::snapshot() const {
    std::vector<GpuDiagnosticEvent> out;
    out.reserve(count_);
    const size_t start = count_ == kCapacity ? write_pos_ : 0;
    for (size_t i = 0; i < count_; ++i) out.push_back(ring_[(start + i) % kCapacity]);
    return out;
}

void GpuDiagnostics::clear() { write_pos_ = count_ = 0; next_sequence_ = 1; }

void KnowledgeDb::upsert(const ApiDiscoveryEntry& entry) {
    for (auto& existing : entries_) {
        if (existing.module == entry.module && existing.ordinal == entry.ordinal) {
            // Never overwrite a Confirmed entry with a lower-confidence hypothesis
            if (static_cast<uint8_t>(entry.confidence) < static_cast<uint8_t>(existing.confidence)) {
                return;
            }
            existing = entry;
            return;
        }
    }
    entries_.push_back(entry);
}

const ApiDiscoveryEntry* KnowledgeDb::find(const std::string& module, uint16_t ordinal) const {
    for (const auto& e : entries_) {
        if (e.module == module && e.ordinal == ordinal) {
            return &e;
        }
    }
    return nullptr;
}

bool KnowledgeDb::save_json(const std::string& path_utf8) const {
    std::ofstream ofs(path_utf8, std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    const auto json_escape = [](const std::string& value) {
        std::string escaped;
        escaped.reserve(value.size() + 8);
        for (unsigned char ch : value) {
            switch (ch) {
                case '"': escaped += "\\\""; break;
                case '\\': escaped += "\\\\"; break;
                case '\b': escaped += "\\b"; break;
                case '\f': escaped += "\\f"; break;
                case '\n': escaped += "\\n"; break;
                case '\r': escaped += "\\r"; break;
                case '\t': escaped += "\\t"; break;
                default:
                    if (ch < 0x20) {
                        char code[7];
                        std::snprintf(code, sizeof(code), "\\u%04X", ch);
                        escaped += code;
                    } else {
                        escaped += static_cast<char>(ch);
                    }
            }
        }
        return escaped;
    };
    ofs << "[\n";
    for (size_t i = 0; i < entries_.size(); ++i) {
        const auto& e = entries_[i];
        ofs << "  {\"module\":\"" << json_escape(e.module)
            << "\",\"ordinal\":\"0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << e.ordinal
            << "\",\"name\":\"" << json_escape(e.name)
            << "\",\"signature\":\"" << json_escape(e.signature)
            << "\",\"confidence\":" << std::dec << static_cast<unsigned>(e.confidence)
            << ",\"pc\":\"0x" << std::hex << std::setw(8) << e.sample_pc
            << "\",\"lr\":\"0x" << std::setw(8) << e.sample_lr << "\"";
        for (size_t reg = 0; reg < 4; ++reg) {
            ofs << ",\"r" << std::dec << (reg + 3) << "\":\"0x"
                << std::hex << std::setw(8) << e.sample_gpr[reg] << "\"";
        }
        ofs << ",\"notes\":\"" << json_escape(e.notes) << "\"}"
            << (i + 1 < entries_.size() ? ",\n" : "\n");
    }
    ofs << "]\n";
    return true;
}

bool KnowledgeDb::save_json(const std::string& path_utf8, const ExecTraceRing& trace,
                            const GpuDiagnostics& gpu, const std::vector<std::string>& graphics_imports,
                            const std::vector<GuestThread>& threads) const {
    std::ofstream ofs(path_utf8, std::ios::trunc);
    if (!ofs.is_open()) return false;
    const auto quote = [](const std::string& value) {
        std::ostringstream out;
        out << '"';
        for (unsigned char ch : value) {
            switch (ch) {
            case '"': out << "\\\""; break; case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break; case '\r': out << "\\r"; break; case '\t': out << "\\t"; break;
            default: if (ch < 0x20) out << ' '; else out << static_cast<char>(ch);
            }
        }
        out << '"'; return out.str();
    };
    const auto hex = [](uint32_t value) { std::ostringstream out; out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value; return out.str(); };
    ofs << "{\n  \"api_discoveries\": [\n";
    for (size_t i=0; i<entries_.size(); ++i) {
        const auto& e=entries_[i];
        ofs << "    {\"module\":" << quote(e.module) << ",\"ordinal\":" << quote(hex(e.ordinal))
            << ",\"name\":" << quote(e.name) << ",\"signature\":" << quote(e.signature)
            << ",\"confidence\":" << unsigned(e.confidence) << ",\"pc\":" << quote(hex(e.sample_pc))
            << ",\"lr\":" << quote(hex(e.sample_lr)) << ",\"notes\":" << quote(e.notes) << "}"
            << (i+1<entries_.size()?",":"") << "\n";
    }
    ofs << "  ],\n  \"graphics_imports\": [";
    for (size_t i=0;i<graphics_imports.size();++i) ofs << (i?",":"") << quote(graphics_imports[i]);
    ofs << "],\n  \"execution_trace\": [\n";
    const auto calls=trace.snapshot();
    for(size_t i=0;i<calls.size();++i){const auto& c=calls[i]; ofs << "    {\"thread_id\":"<<c.thread_id<<",\"pc\":"<<quote(hex(c.pc))<<",\"lr\":"<<quote(hex(c.lr))<<",\"target\":"<<quote(hex(c.target))<<",\"module\":"<<quote(c.module_name)<<"}"<<(i+1<calls.size()?",":"")<<"\n";}
    ofs << "  ],\n  \"gpu_diagnostics\": [\n";
    const auto events=gpu.snapshot();
    for(size_t i=0;i<events.size();++i){const auto& e=events[i]; ofs<<"    {\"type\":"<<quote(e.type)<<",\"thread_id\":"<<e.thread_id<<",\"pc\":"<<quote(hex(e.pc))<<",\"lr\":"<<quote(hex(e.lr))<<",\"address\":"<<quote(hex(e.address))<<",\"value\":"<<quote(hex(e.value))<<",\"arg0\":"<<quote(hex(e.arg0))<<",\"arg1\":"<<quote(hex(e.arg1))<<"}"<<(i+1<events.size()?",":"")<<"\n";}
    ofs << "  ],\n  \"guest_threads\": [\n";
    for (size_t i = 0; i < threads.size(); ++i) {
        const auto& t = threads[i];
        ofs << "    {\"thread_id\":" << t.thread_id << ",\"handle\":" << quote(hex(t.handle))
            << ",\"pc\":" << quote(hex(t.cpu.pc)) << ",\"lr\":" << quote(hex(static_cast<uint32_t>(t.cpu.lr)))
            << ",\"waiting\":" << (t.waiting ? "true" : "false")
            << ",\"wait_handle\":" << quote(hex(t.wait_handle))
            << ",\"wait_type\":" << t.wait_type << ",\"wait_handles\":[";
        for (size_t j = 0; j < t.wait_handles.size(); ++j)
            ofs << (j ? "," : "") << quote(hex(t.wait_handles[j]));
        ofs << "]"
            << ",\"waiting_critical_section\":" << (t.waiting_critical_section ? "true" : "false")
            << ",\"suspended\":" << (t.suspended ? "true" : "false")
            << ",\"terminated\":" << (t.terminated ? "true" : "false") << "}"
            << (i + 1 < threads.size() ? ",\n" : "\n");
    }
    ofs << "  ]\n}\n";
    return static_cast<bool>(ofs);
}

std::string probe_guest_ascii(const GuestMemory& mem, uint32_t addr, size_t max_len) {
    if (addr < 0x10000U) {
        return {};
    }
    std::string out;
    out.reserve(max_len);
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t ch = 0;
        if (!mem.read_bytes(addr + static_cast<uint32_t>(i), &ch, 1)) {
            return {};
        }
        if (ch == 0) {
            return (out.size() >= 2) ? out : std::string();
        }
        if (ch < 0x20 || ch > 0x7E) {
            return {};
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::string probe_guest_object_attributes(const GuestMemory& mem, uint32_t obj_attr_ptr) {
    if (obj_attr_ptr < 0x10000U) {
        return {};
    }
    uint32_t name_str_ptr = 0;
    if (!mem.read_be32(obj_attr_ptr + 0x04U, name_str_ptr) || name_str_ptr < 0x10000U) {
        return {};
    }
    uint8_t hdr[4]{};
    uint32_t str_buf = 0;
    if (!mem.read_bytes(name_str_ptr, hdr, 4) || !mem.read_be32(name_str_ptr + 4U, str_buf)) {
        return {};
    }
    const uint16_t str_len = static_cast<uint16_t>((static_cast<uint16_t>(hdr[0]) << 8) | hdr[1]);
    if (str_buf < 0x10000U || str_len == 0 || str_len >= 512) {
        return {};
    }
    return probe_guest_ascii(mem, str_buf, str_len);
}

std::string disassemble_ppc_insn(uint32_t pc, uint32_t insn) {
    const uint32_t op = (insn >> 26) & 0x3FU;
    const uint32_t rt = (insn >> 21) & 0x1FU;
    const uint32_t ra = (insn >> 16) & 0x1FU;
    const uint32_t rb = (insn >> 11) & 0x1FU;
    const int16_t simm = static_cast<int16_t>(insn & 0xFFFFU);
    const uint16_t uimm = static_cast<uint16_t>(insn & 0xFFFFU);

    char buf[160];
    if (op == 1U) {
        const uint8_t lib = static_cast<uint8_t>((insn >> 16) & 0xFFU);
        const uint16_t ord = static_cast<uint16_t>(insn & 0xFFFFU);
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] hle_thunk lib=%u ord=0x%04X", pc, insn, lib, ord);
        return buf;
    }
    if (insn == 0x4E800020U) {
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] blr", pc, insn);
        return buf;
    }
    if (insn == 0x4E800420U) {
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] bctr", pc, insn);
        return buf;
    }
    if (insn == 0x4E800421U) {
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] bctrl", pc, insn);
        return buf;
    }

    switch (op) {
    case 8: // subfic
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] subfic r%u, r%u, %d", pc, insn, rt, ra, static_cast<int>(simm));
        break;
    case 10: // cmpli
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] cmpli cr%u, %u, r%u, 0x%04X", pc, insn, (insn >> 23) & 7, (insn >> 21) & 1, ra, uimm);
        break;
    case 11: // cmpi
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] cmpi cr%u, %u, r%u, %d", pc, insn, (insn >> 23) & 7, (insn >> 21) & 1, ra, static_cast<int>(simm));
        break;
    case 14: // addi / li
        if (ra == 0) {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] li r%u, %d", pc, insn, rt, static_cast<int>(simm));
        } else {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] addi r%u, r%u, %d", pc, insn, rt, ra, static_cast<int>(simm));
        }
        break;
    case 15: // addis / lis
        if (ra == 0) {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lis r%u, 0x%04X", pc, insn, rt, uimm);
        } else {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] addis r%u, r%u, 0x%04X", pc, insn, rt, ra, uimm);
        }
        break;
    case 16: { // bc
        int32_t bd = static_cast<int32_t>(insn & 0xFFFCU);
        if (bd & 0x8000) bd |= ~0xFFFF;
        const bool aa = (insn & 2U) != 0;
        const bool lk = (insn & 1U) != 0;
        const uint32_t target = aa ? static_cast<uint32_t>(bd) : (pc + static_cast<uint32_t>(bd));
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] bc%s%s bo=%u, bi=%u, 0x%08X", pc, insn, lk ? "l" : "", aa ? "a" : "", rt, ra, target);
        break;
    }
    case 18: { // b / bl / ba / bla
        int32_t li = static_cast<int32_t>(insn & 0x03FFFFFCU);
        if (li & 0x02000000) li |= ~0x03FFFFFF;
        const bool aa = (insn & 2U) != 0;
        const bool lk = (insn & 1U) != 0;
        const uint32_t target = aa ? static_cast<uint32_t>(li) : (pc + static_cast<uint32_t>(li));
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] b%s%s 0x%08X", pc, insn, lk ? "l" : "", aa ? "a" : "", target);
        break;
    }
    case 20: { // rlwimi
        uint32_t sh = rb, mb = (insn >> 6) & 0x1FU, me = (insn >> 1) & 0x1FU;
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] rlwimi r%u, r%u, %u, %u, %u", pc, insn, ra, rt, sh, mb, me);
        break;
    }
    case 21: { // rlwinm
        uint32_t sh = rb, mb = (insn >> 6) & 0x1FU, me = (insn >> 1) & 0x1FU;
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] rlwinm r%u, r%u, %u, %u, %u", pc, insn, ra, rt, sh, mb, me);
        break;
    }
    case 24: // ori / nop
        if (insn == 0x60000000U) {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] nop", pc, insn);
        } else {
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] ori r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        }
        break;
    case 25: // oris
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] oris r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        break;
    case 26: // xori
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] xori r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        break;
    case 27: // xoris
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] xoris r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        break;
    case 28: // andi.
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] andi. r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        break;
    case 29: // andis.
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] andis. r%u, r%u, 0x%04X", pc, insn, ra, rt, uimm);
        break;
    case 32: // lwz
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lwz r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 34: // lbz
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lbz r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 36: // stw
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stw r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 38: // stb
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stb r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 40: // lhz
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lhz r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 44: // sth
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] sth r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm), ra);
        break;
    case 58: // ld (DS-form)
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] ld r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm & ~3), ra);
        break;
    case 62: // std (DS-form)
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] std r%u, %d(r%u)", pc, insn, rt, static_cast<int>(simm & ~3), ra);
        break;
    case 31: {
        const uint32_t xo = (insn >> 1) & 0x3FFU;
        switch (xo) {
        case 0:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] cmp cr%u, %u, r%u, r%u", pc, insn, (insn >> 23) & 7, (insn >> 21) & 1, ra, rb);
            break;
        case 8:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] subfc r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 21:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] ldx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 23:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lwzx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 24:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] slw r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 26:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] cntlzw r%u, r%u", pc, insn, ra, rt);
            break;
        case 28:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] and r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 32:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] cmpl cr%u, %u, r%u, r%u", pc, insn, (insn >> 23) & 7, (insn >> 21) & 1, ra, rb);
            break;
        case 40:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] subf r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 60:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] andc r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 87:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lbzx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 103:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lvx v%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 124:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] nor r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 149:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stdx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 151:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stwx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 215:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stbx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 231:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] stvx v%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 232:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] subfme r%u, r%u", pc, insn, rt, ra);
            break;
        case 234:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] addme r%u, r%u", pc, insn, rt, ra);
            break;
        case 266:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] add r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 279:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] lhzx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 316:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] xor r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 339:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] mfspr r%u, spr%u", pc, insn, rt, ((rb << 5) | ra));
            break;
        case 407:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] sthx r%u, r%u, r%u", pc, insn, rt, ra, rb);
            break;
        case 412:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] orc r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        case 444:
            if (rt == rb) {
                std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] mr r%u, r%u", pc, insn, ra, rt);
            } else {
                std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] or r%u, r%u, r%u", pc, insn, ra, rt, rb);
            }
            break;
        case 467:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] mtspr spr%u, r%u", pc, insn, ((rb << 5) | ra), rt);
            break;
        case 536:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] srw r%u, r%u, r%u", pc, insn, ra, rt, rb);
            break;
        default:
            std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] op31 xo=%u r%u, r%u, r%u", pc, insn, xo, rt, ra, rb);
            break;
        }
        break;
    }
    default:
        std::snprintf(buf, sizeof(buf), "0x%08X: [0x%08X] op=%u r%u, r%u, 0x%04X", pc, insn, op, rt, ra, uimm);
        break;
    }
    return buf;
}

std::vector<std::string> disassemble_ppc_range(const GuestMemory& mem, uint32_t start_pc, uint32_t count) {
    std::vector<std::string> lines;
    lines.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t pc = start_pc + i * 4U;
        uint32_t insn = 0;
        if (!mem.read_be32(pc, insn)) {
            break;
        }
        lines.push_back(disassemble_ppc_insn(pc, insn));
    }
    return lines;
}

std::vector<std::string> analyze_caller_flow(const GuestMemory& mem, uint32_t lr) {
    std::vector<std::string> notes;
    if (lr < 0x10000U) {
        return notes;
    }
    // Check 4 instructions before the call (LR - 4 is the bl itself)
    for (uint32_t pc = lr - 0x14U; pc < lr - 4U; pc += 4U) {
        uint32_t insn = 0;
        if (mem.read_be32(pc, insn) && ((insn >> 26) & 0x3FU) == 18U && (insn & 1U) != 0) {
            notes.push_back("pre-call: " + disassemble_ppc_insn(pc, insn));
        }
    }
    // Check 4 instructions at/after LR for return value usage, comparisons, and branches
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t pc = lr + i * 4U;
        uint32_t insn = 0;
        if (!mem.read_be32(pc, insn)) break;
        const uint32_t op = (insn >> 26) & 0x3FU;
        if (op == 10U || op == 11U) {
            notes.push_back("ret-cmp: " + disassemble_ppc_insn(pc, insn));
        } else if (op == 16U) {
            notes.push_back("ret-branch: " + disassemble_ppc_insn(pc, insn));
        } else if (op == 31U && ((insn >> 1) & 0x3FFU) == 444U && ((insn >> 21) & 0x1FU) == 3U) {
            notes.push_back("ret-save: " + disassemble_ppc_insn(pc, insn));
        }
    }
    return notes;
}

std::string analyze_xex2_module(const std::string& name, const Xex2Parsed& parsed) {
    std::ostringstream oss;
    oss << "[XEX Analyzer] " << name
        << " base=0x" << std::hex << parsed.info.base_address
        << " size=0x" << parsed.info.image_size
        << " entry=0x" << parsed.info.entry_point
        << " export_tbl=0x" << parsed.export_table_addr
        << " pe_exp=0x" << parsed.pe_exports_offset
        << " imports=" << std::dec << parsed.import_libraries.size()
        << " sections=" << parsed.sections.size() << "\n";
    for (const auto& sec : parsed.sections) {
        oss << "  sec '" << sec.name << "' va=0x" << std::hex << sec.virtual_address
            << " size=0x" << sec.virtual_size
            << " perms=" << (sec.readable ? "R" : "-")
            << (sec.writable ? "W" : "-")
            << (sec.executable ? "X" : "-") << "\n";
    }
    return oss.str();
}

void log_memory_fault_investigation(
    const XenonKernel& kernel,
    const GuestMemory& mem,
    const GuestThread& thread,
    uint32_t fault_pc,
    uint32_t fault_insn,
    uint32_t fault_addr,
    bool is_write,
    const InsnTraceRing& trace_ring
) {
    std::ostringstream ss;
    ss << "\n================================================================================\n";
    ss << "                XENON RE LAB - AUTOMATIC FAULT INVESTIGATION                    \n";
    ss << "================================================================================\n";
    ss << "Fault Type     : " << (is_write ? "INVALID MEMORY WRITE" : "INVALID MEMORY READ") << "\n";
    ss << "Fault Address  : 0x" << std::hex << std::uppercase << std::setfill('0') << std::setw(8) << fault_addr << "\n";
    ss << "Fault PC       : 0x" << std::setw(8) << fault_pc << "\n";
    ss << "Fault Insn     : 0x" << std::setw(8) << fault_insn << "  " << disassemble_ppc_insn(fault_pc, fault_insn) << "\n";

    const uint32_t op = (fault_insn >> 26) & 0x3FU;
    const uint32_t ra = (fault_insn >> 16) & 0x1FU;
    const uint32_t rb = (fault_insn >> 11) & 0x1FU;
    const int16_t simm = static_cast<int16_t>(fault_insn & 0xFFFFU);

    std::set<uint8_t> involved_regs;
    std::string ea_calc;
    char ea_buf[256];

    if (op == 31) {
        if (ra != 0) involved_regs.insert(static_cast<uint8_t>(ra));
        involved_regs.insert(static_cast<uint8_t>(rb));
        uint64_t base = (ra == 0) ? 0ULL : thread.cpu.gpr[ra];
        uint64_t index = thread.cpu.gpr[rb];
        std::snprintf(ea_buf, sizeof(ea_buf),
                      "(r%u == 0 ? 0 : 0x%llX) + r%u (0x%llX) = 0x%08X",
                      ra, static_cast<unsigned long long>(base),
                      rb, static_cast<unsigned long long>(index),
                      static_cast<uint32_t>(base + index));
        ea_calc = ea_buf;
    } else if (op == 4) { // VMX128
        if (ra != 0) involved_regs.insert(static_cast<uint8_t>(ra));
        involved_regs.insert(static_cast<uint8_t>(rb));
        uint64_t base = (ra == 0) ? 0ULL : thread.cpu.gpr[ra];
        uint64_t index = thread.cpu.gpr[rb];
        std::snprintf(ea_buf, sizeof(ea_buf),
                      "((r%u == 0 ? 0 : 0x%llX) + r%u (0x%llX)) & ~15 = 0x%08X",
                      ra, static_cast<unsigned long long>(base),
                      rb, static_cast<unsigned long long>(index),
                      static_cast<uint32_t>((base + index) & ~15ULL));
        ea_calc = ea_buf;
    } else {
        if (ra != 0) involved_regs.insert(static_cast<uint8_t>(ra));
        uint64_t base = (ra == 0) ? 0ULL : thread.cpu.gpr[ra];
        std::snprintf(ea_buf, sizeof(ea_buf),
                      "(r%u == 0 ? 0 : 0x%llX) + disp (%d) = 0x%08X",
                      ra, static_cast<unsigned long long>(base),
                      static_cast<int>(simm),
                      static_cast<uint32_t>(base + static_cast<uint64_t>(simm)));
        ea_calc = ea_buf;
    }

    auto history = trace_ring.get_last_n(30);
    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "1. INSTRUCTION EXECUTION HISTORY (LAST " << history.size() << " INSTRUCTIONS)\n";
    ss << "--------------------------------------------------------------------------------\n";
    for (size_t i = 0; i < history.size(); ++i) {
        int rel = static_cast<int>(i) - static_cast<int>(history.size());
        const auto& h = history[i];
        ss << " [" << std::setfill(' ') << std::setw(3) << rel << "] "
           << disassemble_ppc_insn(h.pc, h.insn);
        if (h.modified_reg < 32) {
            ss << " | r" << static_cast<unsigned>(h.modified_reg)
               << ": 0x" << std::hex << std::setfill('0') << std::setw(16) << h.old_val
               << " -> 0x" << std::setw(16) << h.new_val << std::dec;
            if (h.secondary_reg < 32) {
                ss << ", r" << static_cast<unsigned>(h.secondary_reg)
                   << ": 0x" << std::hex << std::setfill('0') << std::setw(16) << h.sec_old_val
                   << " -> 0x" << std::setw(16) << h.sec_new_val << std::dec;
            }
        }
        if (h.has_ea) {
            ss << " | EA=0x" << std::hex << std::setfill('0') << std::setw(8) << h.ea << std::dec;
        }
        ss << "\n";
    }
    ss << " [FAULT] " << disassemble_ppc_insn(fault_pc, fault_insn)
       << " | EA = " << ea_calc << " (TARGET UNMAPPED)\n";

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "2. DECODED INSTRUCTION & EFFECTIVE ADDRESS BREAKDOWN\n";
    ss << "--------------------------------------------------------------------------------\n";
    ss << " Instruction: " << disassemble_ppc_insn(fault_pc, fault_insn) << "\n";
    ss << " EA Formula : " << ea_calc << "\n";
    ss << " Target Addr: 0x" << std::hex << std::uppercase << std::setfill('0') << std::setw(8) << fault_addr
       << " (Mapped: " << (mem.is_mapped(fault_addr) ? "YES" : "NO - INVALID ACCESS!") << ")\n" << std::dec;

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "3. CPU GENERAL PURPOSE REGISTERS (GPRs)\n";
    ss << "--------------------------------------------------------------------------------\n";
    for (int i = 0; i < 32; ++i) {
        ss << "  r" << std::dec << std::setfill(' ') << std::setw(2) << std::left << i << " = 0x"
           << std::hex << std::setfill('0') << std::setw(16) << std::right << thread.cpu.gpr[i];
        if (i % 4 == 3) ss << "\n"; else ss << "   ";
    }
    ss << std::dec;

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "4. SPECIAL PURPOSE REGISTERS (PC, LR, CTR, CR, XER)\n";
    ss << "--------------------------------------------------------------------------------\n";
    uint32_t xer_so = (thread.cpu.xer >> 31) & 1;
    uint32_t xer_ov = (thread.cpu.xer >> 30) & 1;
    uint32_t xer_ca = (thread.cpu.xer >> 29) & 1;
    ss << "  PC  = 0x" << std::hex << std::setfill('0') << std::setw(8) << fault_pc
       << "   LR  = 0x" << std::setw(16) << thread.cpu.lr
       << "   CTR = 0x" << std::setw(16) << thread.cpu.ctr << "\n"
       << "  CR  = 0x" << std::setw(8) << thread.cpu.cr
       << "   XER = 0x" << std::setw(16) << thread.cpu.xer
       << " [SO=" << xer_so << ", OV=" << xer_ov << ", CA=" << xer_ca << "]"
       << "   MSR = 0x" << std::setw(16) << thread.cpu.msr << "\n" << std::dec;

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "5. MODIFICATION HISTORY FOR INVOLVED REGISTERS (";
    bool first_inv = true;
    for (uint8_t r : involved_regs) {
        if (!first_inv) ss << ", ";
        ss << "r" << static_cast<unsigned>(r);
        first_inv = false;
    }
    ss << ")\n";
    ss << "--------------------------------------------------------------------------------\n";
    for (uint8_t r : involved_regs) {
        if (r >= 32) continue;
        ss << " [History for r" << static_cast<unsigned>(r) << " (current = 0x" << std::hex
           << thread.cpu.gpr[r] << ")]:\n" << std::dec;
        int count = 0;
        for (size_t i = 0; i < history.size(); ++i) {
            const auto& h = history[i];
            if (h.modified_reg == r) {
                int rel = static_cast<int>(i) - static_cast<int>(history.size());
                ss << "   Step " << std::setfill(' ') << std::setw(3) << rel << " (PC 0x"
                   << std::hex << std::setfill('0') << std::setw(8) << h.pc << "): "
                   << disassemble_ppc_insn(h.pc, h.insn)
                   << " -> r" << static_cast<unsigned>(r) << ": 0x" << std::setw(16) << h.old_val
                   << " => 0x" << std::setw(16) << h.new_val << "\n" << std::dec;
                ++count;
            } else if (h.secondary_reg == r) {
                int rel = static_cast<int>(i) - static_cast<int>(history.size());
                ss << "   Step " << std::setfill(' ') << std::setw(3) << rel << " (PC 0x"
                   << std::hex << std::setfill('0') << std::setw(8) << h.pc << "): "
                   << disassemble_ppc_insn(h.pc, h.insn)
                   << " -> r" << static_cast<unsigned>(r) << ": 0x" << std::setw(16) << h.sec_old_val
                   << " => 0x" << std::setw(16) << h.sec_new_val << "\n" << std::dec;
                ++count;
            }
        }
        if (count == 0) {
            ss << "   (No modifications in the last " << history.size() << " instructions)\n";
        }
    }

    auto describe_ptr = [&](uint64_t v) -> std::string {
        uint32_t a = static_cast<uint32_t>(v);
        if (a < 0x1000U) return "Null / Small constant";
        for (const auto& t : kernel.threads()) {
            if (t.stack_base != 0 && a >= (t.stack_base - t.stack_size) && a <= t.stack_base) {
                char b[128];
                std::snprintf(b, sizeof(b), "Thread T%u Stack [0x%08X..0x%08X, offset -0x%X from base]",
                              t.thread_id, t.stack_base - t.stack_size, t.stack_base, t.stack_base - a);
                return b;
            }
        }
        std::string d = kernel.describe_address(a);
        if (d != "unmapped/outside-executable-regions") return d;
        if (mem.is_mapped(a)) {
            char b[128];
            std::snprintf(b, sizeof(b), "Mapped Guest Heap/Virtual Memory (Page 0x%08X)", a & ~0xFFFFU);
            return b;
        }
        return "UNMAPPED (Invalid memory range)";
    };

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "6. POINTER MEMORY REGION IDENTIFICATION\n";
    ss << "--------------------------------------------------------------------------------\n";
    std::set<uint8_t> ptr_regs = involved_regs;
    ptr_regs.insert(1); ptr_regs.insert(2); ptr_regs.insert(3); ptr_regs.insert(12); ptr_regs.insert(13);
    for (uint8_t r : ptr_regs) {
        if (r < 32) {
            ss << "  r" << std::dec << std::setfill(' ') << std::setw(2) << std::left << static_cast<unsigned>(r)
               << " (0x" << std::hex << std::setfill('0') << std::setw(16) << std::right << thread.cpu.gpr[r] << "): "
               << describe_ptr(thread.cpu.gpr[r]) << "\n";
        }
    }
    ss << std::dec;

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "7. RECENT KERNEL API CALLS\n";
    ss << "--------------------------------------------------------------------------------\n";
    auto api_calls = kernel.trace_ring().snapshot();
    size_t api_start = (api_calls.size() > 10) ? (api_calls.size() - 10) : 0;
    if (api_calls.empty()) {
        ss << "  (No kernel calls recorded in trace ring)\n";
    } else {
        for (size_t i = api_start; i < api_calls.size(); ++i) {
            const auto& c = api_calls[i];
            ss << "  [" << (i - api_start + 1) << "] [T" << c.thread_id << "] PC=0x"
               << std::hex << std::setfill('0') << std::setw(8) << c.pc
               << " LR=0x" << std::setw(8) << c.lr << " -> " << c.module_name
               << " (Target=0x" << std::setw(8) << c.target << ")\n" << std::dec;
        }
    }

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "8. THREAD EXECUTION STATE & SCHEDULER OVERVIEW\n";
    ss << "--------------------------------------------------------------------------------\n";
    ss << "  Active Thread : T" << thread.thread_id << " (Handle 0x" << std::hex << thread.handle
       << ", Priority " << std::dec << thread.base_priority
       << ", Stack 0x" << std::hex << (thread.stack_base - thread.stack_size)
       << "..0x" << thread.stack_base << ", Status: FAULTING/RUNNING)\n" << std::dec;
    ss << "  Other Threads in Scheduler (" << kernel.threads().size() << " total):\n";
    for (const auto& t : kernel.threads()) {
        if (t.thread_id == thread.thread_id) continue;
        ss << "    - T" << t.thread_id << " (Handle 0x" << std::hex << t.handle
           << "): PC=0x" << std::setfill('0') << std::setw(8) << t.cpu.pc
           << " | " << (t.terminated ? "Terminated" : (t.waiting ? ("Waiting on handle 0x" + std::to_string(t.wait_handle)) : (t.suspended ? "Suspended" : "Ready")))
           << "\n" << std::dec;
    }

    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "8b. CALLSTACK UNWIND & GUEST STACK MEMORY DUMP\n";
    ss << "--------------------------------------------------------------------------------\n";
    uint32_t sp = static_cast<uint32_t>(thread.cpu.gpr[1]);
    ss << "  SP (r1) = 0x" << std::hex << std::setfill('0') << std::setw(8) << sp << "\n";
    for (int frame = 0; frame < 16 && sp != 0; ++frame) {
        uint32_t next_sp = 0;
        if (!mem.read_be32(sp, next_sp)) break;
        uint32_t saved_lr = 0;
        if (next_sp > sp && next_sp < sp + 0x100000) {
            mem.read_be32(next_sp - 8, saved_lr);
        }
        ss << "  Frame " << std::dec << frame << ": SP=0x" << std::hex << std::setfill('0') << std::setw(8) << sp
           << " NextSP=0x" << std::setw(8) << next_sp << " SavedLR=0x" << std::setw(8) << saved_lr
           << " (" << kernel.describe_address(saved_lr) << ")\n";
        if (next_sp <= sp || next_sp > sp + 0x100000) break;
        sp = next_sp;
    }
    uint32_t cur_sp = static_cast<uint32_t>(thread.cpu.gpr[1]);
    ss << "  Stack memory dump at 0x" << std::hex << cur_sp << ":\n";
    for (uint32_t offset = 0; offset < 256; offset += 16) {
        ss << "    0x" << std::hex << (cur_sp + offset) << ":";
        for (uint32_t b = 0; b < 16; b += 4) {
            uint32_t val = 0;
            if (mem.read_be32(cur_sp + offset + b, val)) {
                ss << " " << std::setfill('0') << std::setw(8) << val;
            } else {
                ss << " ????????";
            }
        }
        ss << "\n";
    }

    std::string near_below, near_above;
    mem.get_nearest_mappings(fault_addr, near_below, near_above);
    ss << "\n--------------------------------------------------------------------------------\n";
    ss << "9. NEARBY MEMORY MAPPINGS AROUND FAULT (0x" << std::hex << std::setfill('0') << std::setw(8) << fault_addr << ")\n";
    ss << "--------------------------------------------------------------------------------\n";
    ss << "  Nearest Mapped Range Below : " << near_below << "\n";
    ss << "  Nearest Mapped Range Above : " << near_above << "\n";
    ss << "  Fault Address Page Base    : 0x" << std::hex << (fault_addr & ~0xFFFFU)
       << " (Mapped in GuestMemory: " << (mem.is_mapped(fault_addr) ? "YES" : "NO") << ")\n";
    auto dump_code = [&](const char* label, uint32_t center, uint32_t before, uint32_t after) {
        ss << "\n  [" << label << " around 0x" << std::hex << std::setw(8) << center << "]\n";
        uint32_t start = (center > before) ? (center - before) : 0U;
        for (uint32_t addr = start; addr <= center + after; addr += 4U) {
            uint32_t w = 0;
            if (mem.read_be32(addr, w)) {
                ss << (addr == center ? "  >> " : "     ") << disassemble_ppc_insn(addr, w) << "\n";
            }
        }
    };
    dump_code("FAULT_PC", fault_pc, 0x160U, 0x20U);
    uint32_t cur_lr = static_cast<uint32_t>(thread.cpu.lr);
    if (cur_lr != 0 && (cur_lr < fault_pc - 0x160U || cur_lr > fault_pc + 0x20U)) {
        dump_code("LR", cur_lr, 0x60U, 0x20U);
    }
    ss << "================================================================================\n\n" << std::dec;

    std::string report = ss.str();
    std::fprintf(stderr, "%s", report.c_str());
    std::ofstream out_file("re_lab_fault_investigation.log", std::ios::trunc);
    if (out_file.is_open()) {
        out_file << report;
    }
}

} // namespace x360
