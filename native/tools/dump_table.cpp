#include "xex2_loader.hpp"
#include "guest_memory.hpp"
#include <cstdio>

int main() {
    x360::GuestMemory mem;
    x360::Xex2Parsed parsed;
    std::string err;
    if (x360::parse_xex2_file("C:/Users/Carlos/Desktop/Forza Horizon PC/Forza Horizon/default.xex", parsed, err) != X360_OK) return 1;
    if (x360::load_xex2_into_memory("C:/Users/Carlos/Desktop/Forza Horizon PC/Forza Horizon/default.xex", parsed, mem, err) != X360_OK) return 1;

    std::printf("Memory at 0x83315D38:\n");
    for (uint32_t a = 0x83315D38; a < 0x83315D38 + 32; a += 4) {
        uint32_t val = 0;
        mem.read_be32(a, val);
        std::printf("0x%08X: 0x%08X\n", a, val);
    }

    std::printf("\nTable at 0x820025D8 (first 16 entries):\n");
    for (uint32_t i = 0; i < 16; i++) {
        uint8_t b0 = 0, b1 = 0;
        mem.read_bytes(0x820025D8 + i * 2, &b0, 1);
        mem.read_bytes(0x820025D8 + i * 2 + 1, &b1, 1);
        std::printf("fmt %2u: [0x%02X, 0x%02X]\n", i, b0, b1);
    }
    return 0;
}
