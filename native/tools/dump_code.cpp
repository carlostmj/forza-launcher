#include "xex2_loader.hpp"
#include "guest_memory.hpp"
#include <cstdio>

int main() {
    x360::GuestMemory mem;
    x360::Xex2Parsed parsed;
    std::string err;
    if (x360::parse_xex2_file("C:/Users/Carlos/Desktop/Forza Horizon PC/Forza Horizon/default.xex", parsed, err) != X360_OK) return 1;
    if (x360::load_xex2_into_memory("C:/Users/Carlos/Desktop/Forza Horizon PC/Forza Horizon/default.xex", parsed, mem, err) != X360_OK) return 1;

    std::printf("Checking 0x82A4C040 .. 0x82A4C180:\n");
    for (uint32_t pc = 0x82A4C040; pc <= 0x82A4C180; pc += 4) {
        uint32_t insn = 0;
        mem.read_be32(pc, insn);
        // Look for writes to r14..r19
        uint32_t op = (insn >> 26) & 0x3F;
        uint32_t rt = (insn >> 21) & 0x1F;
        uint32_t ra = (insn >> 16) & 0x1F;
        if (rt >= 14 && rt <= 19) {
            std::printf("0x%08X: [0x%08X] write to r%u (op=%u)\n", pc, insn, rt, op);
        }
        if (op == 31 && ra >= 14 && ra <= 19) {
            std::printf("0x%08X: [0x%08X] write to r%u (op31)\n", pc, insn, ra);
        }
    }
    return 0;
}
