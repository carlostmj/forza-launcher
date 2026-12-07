#include "xenon_jit.hpp"
#include "xenon_kernel.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
#include <windows.h>
#endif

namespace x360 {

namespace {

constexpr uint32_t kOffGpr = static_cast<uint32_t>(offsetof(XenonCpuState, gpr));
constexpr uint32_t kOffFpr = static_cast<uint32_t>(offsetof(XenonCpuState, fpr));
constexpr uint32_t kOffVr  = static_cast<uint32_t>(offsetof(XenonCpuState, vr));
constexpr uint32_t kOffLr  = static_cast<uint32_t>(offsetof(XenonCpuState, lr));
constexpr uint32_t kOffCtr = static_cast<uint32_t>(offsetof(XenonCpuState, ctr));
constexpr uint32_t kOffCr  = static_cast<uint32_t>(offsetof(XenonCpuState, cr));
constexpr uint32_t kOffXer = static_cast<uint32_t>(offsetof(XenonCpuState, xer));

enum Reg64 : uint8_t {
    RAX = 0, RCX = 1, RDX = 2, RBX = 3,
    RSP = 4, RBP = 5, RSI = 6, RDI = 7,
    R8  = 8, R9  = 9, R10 = 10, R11 = 11,
    R12 = 12, R13 = 13, R14 = 14, R15 = 15
};

inline int32_t sext16(uint32_t insn) noexcept {
    return static_cast<int16_t>(insn & 0xFFFFU);
}

inline uint32_t ppc_mask32(uint32_t mb, uint32_t me) noexcept {
    uint32_t m = 0;
    if (mb <= me) {
        for (uint32_t i = mb; i <= me; ++i) m |= (0x80000000U >> i);
    } else {
        for (uint32_t i = 0; i <= me; ++i) m |= (0x80000000U >> i);
        for (uint32_t i = mb; i < 32U; ++i) m |= (0x80000000U >> i);
    }
    return m;
}

struct alignas(16) SimdConsts {
    uint8_t bswap16[16];
    uint8_t bswap32[16];
    uint8_t mask_1f[16];
    uint8_t mask_0f[16];
    uint8_t all_ff[16];
    uint32_t sign_f32[4];
    uint32_t max_s32_f32[4];
    float f32_one[4];
    uint32_t mask_0f_w[4];
    uint32_t mask_01[4];
    uint8_t lvlx[16][16];
    uint8_t lvrx[16][16];
    float ldexp_neg[32][4];
    float ldexp_pos[32][4];
};

const SimdConsts& get_simd_consts() noexcept {
    static const SimdConsts c = []() {
        SimdConsts sc{};
        for (int i = 0; i < 16; ++i) {
            sc.bswap16[i] = static_cast<uint8_t>(i ^ 1);
            sc.bswap32[i] = static_cast<uint8_t>(i ^ 3);
            sc.mask_1f[i] = 0x1FU;
            sc.mask_0f[i] = 0x0FU;
            sc.all_ff[i]  = 0xFFU;
        }
        for (int i = 0; i < 4; ++i) {
            sc.sign_f32[i] = 0x80000000U;
            sc.max_s32_f32[i] = 0x4F000000U; // 2147483648.0f
            sc.f32_one[i] = 1.0f;
            sc.mask_0f_w[i] = 0x000F000FU;
            sc.mask_01[i] = 1U;
        }
        for (int off = 0; off < 16; ++off) {
            for (int i = 0; i < 16; ++i) {
                sc.lvlx[off][i] = (off + i < 16) ? static_cast<uint8_t>(off + i) : 0x80U;
                sc.lvrx[off][i] = (i < 16 - off) ? 0x80U : static_cast<uint8_t>(i - (16 - off));
            }
        }
        for (int u = 0; u < 32; ++u) {
            const float sn = std::ldexp(1.0f, -u);
            const float sp = std::ldexp(1.0f, u);
            for (int i = 0; i < 4; ++i) {
                sc.ldexp_neg[u][i] = sn;
                sc.ldexp_pos[u][i] = sp;
            }
        }
        return sc;
    }();
    return c;
}

class X64Emitter {
public:
    std::vector<uint8_t> code;

    void emit8(uint8_t v) { code.push_back(v); }
    void emit32(uint32_t v) {
        const size_t n = code.size();
        code.resize(n + 4);
        std::memcpy(code.data() + n, &v, 4);
    }
    void emit64(uint64_t v) {
        const size_t n = code.size();
        code.resize(n + 8);
        std::memcpy(code.data() + n, &v, 8);
    }
    void patch32(size_t offset, int32_t val) {
        std::memcpy(code.data() + offset, &val, 4);
    }

    void rex(bool w, uint8_t reg, uint8_t idx, uint8_t rm) {
        uint8_t v = 0x40;
        if (w) v |= 0x08;
        if (reg >= 8) v |= 0x04;
        if (idx >= 8) v |= 0x02;
        if (rm >= 8) v |= 0x01;
        if (v != 0x40 || w) emit8(v);
    }
    void rex_if_needed(bool w, uint8_t reg, uint8_t rm) {
        uint8_t v = 0x40;
        if (w) v |= 0x08;
        if (reg >= 8) v |= 0x04;
        if (rm >= 8) v |= 0x01;
        if (v != 0x40) emit8(v);
    }
    void modrm(uint8_t mod, uint8_t reg, uint8_t rm) {
        emit8(static_cast<uint8_t>(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7)));
    }
    void sib(uint8_t scale, uint8_t idx, uint8_t base) {
        emit8(static_cast<uint8_t>(((scale & 3) << 6) | ((idx & 7) << 3) | (base & 7)));
    }

    void push(Reg64 r) {
        if (r >= 8) emit8(0x41);
        emit8(static_cast<uint8_t>(0x50 + (r & 7)));
    }
    void pop(Reg64 r) {
        if (r >= 8) emit8(0x41);
        emit8(static_cast<uint8_t>(0x58 + (r & 7)));
    }
    void ret() { emit8(0xC3); }

    void mov_r64_r64(Reg64 dst, Reg64 src) {
        rex(true, src, 0, dst);
        emit8(0x89);
        modrm(3, src, dst);
    }
    void mov_r32_r32(Reg64 dst, Reg64 src) {
        rex_if_needed(false, src, dst);
        emit8(0x89);
        modrm(3, src, dst);
    }
    void mov_r64_imm64(Reg64 dst, uint64_t imm) {
        emit8(static_cast<uint8_t>(0x48 | (dst >= 8 ? 1 : 0)));
        emit8(static_cast<uint8_t>(0xB8 + (dst & 7)));
        emit64(imm);
    }
    void mov_r32_imm32(Reg64 dst, uint32_t imm) {
        if (dst >= 8) emit8(0x41);
        emit8(static_cast<uint8_t>(0xB8 + (dst & 7)));
        emit32(imm);
    }

    // [R12 + disp32] (cpu state access)
    void mov_r64_cpu(Reg64 dst, uint32_t disp) {
        rex(true, dst, 0, R12);
        emit8(0x8B);
        modrm(2, dst, 4);
        sib(0, 4, 4);
        emit32(disp);
    }
    void mov_cpu_r64(uint32_t disp, Reg64 src) {
        rex(true, src, 0, R12);
        emit8(0x89);
        modrm(2, src, 4);
        sib(0, 4, 4);
        emit32(disp);
    }
    void mov_r32_cpu(Reg64 dst, uint32_t disp) {
        rex(false, dst, 0, R12);
        emit8(0x8B);
        modrm(2, dst, 4);
        sib(0, 4, 4);
        emit32(disp);
    }
    void mov_r16z_cpu(Reg64 dst, uint32_t disp) {
        rex(false, dst, 0, R12);
        emit8(0x0F); emit8(0xB7);
        modrm(2, dst, 4);
        sib(0, 4, 4);
        emit32(disp);
    }
    void mov_r8z_cpu(Reg64 dst, uint32_t disp) {
        rex(false, dst, 0, R12);
        emit8(0x0F); emit8(0xB6);
        modrm(2, dst, 4);
        sib(0, 4, 4);
        emit32(disp);
    }
    void adc_r64_r64(Reg64 dst, Reg64 src) { rex(true, src, 0, dst); emit8(0x11); modrm(3, src, dst); }
    void bt_r64_imm8(Reg64 r, uint8_t bit) { rex(true, 0, 0, r); emit8(0x0F); emit8(0xBA); modrm(3, 4, r); emit8(bit); }
    void mov_cpu_r32(uint32_t disp, Reg64 src) {
        rex(false, src, 0, R12);
        emit8(0x89);
        modrm(2, src, 4);
        sib(0, 4, 4);
        emit32(disp);
    }

    void mov_r64_gpr(Reg64 dst, uint32_t r) { mov_r64_cpu(dst, kOffGpr + r * 8U); }
    void mov_gpr_r64(uint32_t r, Reg64 src) { mov_cpu_r64(kOffGpr + r * 8U, src); }
    void mov_r32_gpr(Reg64 dst, uint32_t r) { mov_r32_cpu(dst, kOffGpr + r * 8U); }
    void mov_gpr_imm64(uint32_t r, uint64_t imm) {
        mov_r64_imm64(RAX, imm);
        mov_gpr_r64(r, RAX);
    }

    // [R13 + idx*8 + 0] (page_table lookup)
    void mov_r64_pagetable(Reg64 dst, Reg64 idx) {
        rex(true, dst, idx, R13);
        emit8(0x8B);
        modrm(1, dst, 4);
        sib(3, idx, 5);
        emit8(0x00);
    }

    // [base + off] (guest page read/write, base != RSP/R12/RBP/R13, off != RSP)
    void mov_r8z_mem(Reg64 dst, Reg64 base, Reg64 off) {
        rex_if_needed(false, dst, base);
        emit8(0x0F); emit8(0xB6);
        modrm(0, dst, 4);
        sib(0, off, base);
    }
    void mov_mem_r8(Reg64 base, Reg64 off, Reg64 src) {
        uint8_t r = 0x40;
        if (src >= 4) r |= 0; // force REX for SIL/DIL if needed
        if (src >= 8) r |= 0x04;
        if (off >= 8) r |= 0x02;
        if (base >= 8) r |= 0x01;
        if (src >= 4 || r != 0x40) emit8(r);
        emit8(0x88);
        modrm(0, src, 4);
        sib(0, off, base);
    }
    void mov_r16z_mem(Reg64 dst, Reg64 base, Reg64 off) {
        rex_if_needed(false, dst, base);
        emit8(0x0F); emit8(0xB7);
        modrm(0, dst, 4);
        sib(0, off, base);
    }
    void mov_mem_r16(Reg64 base, Reg64 off, Reg64 src) {
        emit8(0x66);
        rex_if_needed(false, src, base);
        emit8(0x89);
        modrm(0, src, 4);
        sib(0, off, base);
    }
    void mov_r32_mem(Reg64 dst, Reg64 base, Reg64 off) {
        rex_if_needed(false, dst, base);
        emit8(0x8B);
        modrm(0, dst, 4);
        sib(0, off, base);
    }
    void mov_mem_r32(Reg64 base, Reg64 off, Reg64 src) {
        rex_if_needed(false, src, base);
        emit8(0x89);
        modrm(0, src, 4);
        sib(0, off, base);
    }
    void mov_r64_mem(Reg64 dst, Reg64 base, Reg64 off) {
        rex(true, dst, off, base);
        emit8(0x8B);
        modrm(0, dst, 4);
        sib(0, off, base);
    }
    void mov_mem_r64(Reg64 base, Reg64 off, Reg64 src) {
        rex(true, src, off, base);
        emit8(0x89);
        modrm(0, src, 4);
        sib(0, off, base);
    }

    // ALU
    void add_r64_r64(Reg64 dst, Reg64 src) { rex(true, src, 0, dst); emit8(0x01); modrm(3, src, dst); }
    void sub_r64_r64(Reg64 dst, Reg64 src) { rex(true, src, 0, dst); emit8(0x29); modrm(3, src, dst); }
    void and_r64_r64(Reg64 dst, Reg64 src) { rex(true, src, 0, dst); emit8(0x21); modrm(3, src, dst); }
    void or_r64_r64(Reg64 dst, Reg64 src)  { rex(true, src, 0, dst); emit8(0x09); modrm(3, src, dst); }
    void xor_r64_r64(Reg64 dst, Reg64 src) { rex(true, src, 0, dst); emit8(0x31); modrm(3, src, dst); }
    void not_r64(Reg64 dst) { rex(true, 0, 0, dst); emit8(0xF7); modrm(3, 2, dst); }
    void neg_r64(Reg64 dst) { rex(true, 0, 0, dst); emit8(0xF7); modrm(3, 3, dst); }
    void imul_r64_r64(Reg64 dst, Reg64 src) { rex(true, dst, 0, src); emit8(0x0F); emit8(0xAF); modrm(3, dst, src); }
    void imul_r32_r32(Reg64 dst, Reg64 src) { rex_if_needed(false, dst, src); emit8(0x0F); emit8(0xAF); modrm(3, dst, src); }

    void add_r64_imm32(Reg64 dst, int32_t imm) { rex(true, 0, 0, dst); emit8(0x81); modrm(3, 0, dst); emit32(static_cast<uint32_t>(imm)); }
    void add_r32_imm32(Reg64 dst, int32_t imm) { rex_if_needed(false, 0, dst); emit8(0x81); modrm(3, 0, dst); emit32(static_cast<uint32_t>(imm)); }
    void and_r32_imm32(Reg64 dst, uint32_t imm) { rex_if_needed(false, 0, dst); emit8(0x81); modrm(3, 4, dst); emit32(imm); }
    void or_r32_imm32(Reg64 dst, uint32_t imm)  { rex_if_needed(false, 0, dst); emit8(0x81); modrm(3, 1, dst); emit32(imm); }
    void xor_r32_imm32(Reg64 dst, uint32_t imm) { rex_if_needed(false, 0, dst); emit8(0x81); modrm(3, 6, dst); emit32(imm); }
    void and_r64_imm32(Reg64 dst, int32_t imm) { rex(true, 0, 0, dst); emit8(0x81); modrm(3, 4, dst); emit32(static_cast<uint32_t>(imm)); }
    void or_r64_imm32(Reg64 dst, int32_t imm)  { rex(true, 0, 0, dst); emit8(0x81); modrm(3, 1, dst); emit32(static_cast<uint32_t>(imm)); }
    void xor_r64_imm32(Reg64 dst, int32_t imm) { rex(true, 0, 0, dst); emit8(0x81); modrm(3, 6, dst); emit32(static_cast<uint32_t>(imm)); }

    void shr_r32_imm8(Reg64 dst, uint8_t imm) { rex_if_needed(false, 0, dst); emit8(0xC1); modrm(3, 5, dst); emit8(imm); }
    void shl_r32_imm8(Reg64 dst, uint8_t imm) { rex_if_needed(false, 0, dst); emit8(0xC1); modrm(3, 4, dst); emit8(imm); }
    void sar_r32_imm8(Reg64 dst, uint8_t imm) { rex_if_needed(false, 0, dst); emit8(0xC1); modrm(3, 7, dst); emit8(imm); }
    void rol_r32_imm8(Reg64 dst, uint8_t imm) { rex_if_needed(false, 0, dst); emit8(0xC1); modrm(3, 0, dst); emit8(imm); }
    void shl_r64_imm8(Reg64 dst, uint8_t imm) { rex(true, 0, 0, dst); emit8(0xC1); modrm(3, 4, dst); emit8(imm); }
    void shr_r64_imm8(Reg64 dst, uint8_t imm) { rex(true, 0, 0, dst); emit8(0xC1); modrm(3, 5, dst); emit8(imm); }
    void rol_r64_imm8(Reg64 dst, uint8_t imm) { rex(true, 0, 0, dst); emit8(0xC1); modrm(3, 0, dst); emit8(imm); }

    void shl_r32_cl(Reg64 dst) { rex_if_needed(false, 0, dst); emit8(0xD3); modrm(3, 4, dst); }
    void shr_r32_cl(Reg64 dst) { rex_if_needed(false, 0, dst); emit8(0xD3); modrm(3, 5, dst); }
    void sar_r32_cl(Reg64 dst) { rex_if_needed(false, 0, dst); emit8(0xD3); modrm(3, 7, dst); }
    void shl_r64_cl(Reg64 dst) { rex(true, 0, 0, dst); emit8(0xD3); modrm(3, 4, dst); }
    void shr_r64_cl(Reg64 dst) { rex(true, 0, 0, dst); emit8(0xD3); modrm(3, 5, dst); }
    void and_r32_r32(Reg64 dst, Reg64 src) { rex_if_needed(false, src, dst); emit8(0x21); modrm(3, src, dst); }
    void movzx_r32_r8(Reg64 dst, Reg64 src) {
        if (dst >= 8 || src >= 4) {
            uint8_t r = 0x40;
            if (dst >= 8) r |= 0x04;
            if (src >= 8) r |= 0x01;
            emit8(r);
        }
        emit8(0x0F); emit8(0xB6); modrm(3, dst, src);
    }
    void bsr_r32_r32(Reg64 dst, Reg64 src) { rex_if_needed(false, dst, src); emit8(0x0F); emit8(0xBD); modrm(3, dst, src); }

    // SSE2 / Vector helpers (xmm0..xmm3)
    void movsd_xmm_cpu(uint8_t xmm, uint32_t disp) {
        emit8(0xF2); emit8(0x41); emit8(0x0F); emit8(0x10);
        modrm(2, xmm, 4); sib(0, 4, 4); emit32(disp);
    }
    void movsd_cpu_xmm(uint32_t disp, uint8_t xmm) {
        emit8(0xF2); emit8(0x41); emit8(0x0F); emit8(0x11);
        modrm(2, xmm, 4); sib(0, 4, 4); emit32(disp);
    }
    void movdqu_xmm_cpu(uint8_t xmm, uint32_t disp) {
        emit8(0xF3); emit8(0x41); emit8(0x0F); emit8(0x6F);
        modrm(2, xmm, 4); sib(0, 4, 4); emit32(disp);
    }
    void movdqu_cpu_xmm(uint32_t disp, uint8_t xmm) {
        emit8(0xF3); emit8(0x41); emit8(0x0F); emit8(0x7F);
        modrm(2, xmm, 4); sib(0, 4, 4); emit32(disp);
    }
    void movdqu_xmm_mem(uint8_t xmm, Reg64 base, Reg64 off) {
        emit8(0xF3); rex_if_needed(false, static_cast<Reg64>(xmm), base);
        emit8(0x0F); emit8(0x6F); modrm(0, xmm, 4); sib(0, off, base);
    }
    void movdqu_mem_xmm(Reg64 base, Reg64 off, uint8_t xmm) {
        emit8(0xF3); rex_if_needed(false, static_cast<Reg64>(xmm), base);
        emit8(0x0F); emit8(0x7F); modrm(0, xmm, 4); sib(0, off, base);
    }
    void mov_r32_cpu_idx(Reg64 dst, Reg64 idx, uint32_t disp) {
        rex(false, dst, idx, R12);
        emit8(0x8B); modrm(2, dst, 4); sib(0, idx, 4); emit32(disp);
    }
    void mov_r16z_cpu_idx(Reg64 dst, Reg64 idx, uint32_t disp) {
        rex(false, dst, idx, R12);
        emit8(0x0F); emit8(0xB7); modrm(2, dst, 4); sib(0, idx, 4); emit32(disp);
    }
    void mov_r8z_cpu_idx(Reg64 dst, Reg64 idx, uint32_t disp) {
        rex(false, dst, idx, R12);
        emit8(0x0F); emit8(0xB6); modrm(2, dst, 4); sib(0, idx, 4); emit32(disp);
    }
    void mov_cpu_idx_r16(Reg64 idx, uint32_t disp, Reg64 src) {
        emit8(0x66);
        rex(false, src, idx, R12);
        emit8(0x89); modrm(2, src, 4); sib(0, idx, 4); emit32(disp);
    }
    void movdqa_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x6F); modrm(3, dst, src); }
    void psrlw_imm8(uint8_t xmm, uint8_t imm) { emit8(0x66); emit8(0x0F); emit8(0x71); modrm(3, 2, xmm); emit8(imm); }
    void psllw_imm8(uint8_t xmm, uint8_t imm) { emit8(0x66); emit8(0x0F); emit8(0x71); modrm(3, 6, xmm); emit8(imm); }
    void por_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0xEB); modrm(3, dst, src); }
    void paddw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0xFD); modrm(3, dst, src); }
    void psubw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0xF9); modrm(3, dst, src); }
    void paddsw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0xED); modrm(3, dst, src); }
    void psubsw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0xE9); modrm(3, dst, src); }
    void paddb_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0xFC); modrm(3, dst, src); }
    void psubb_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0xF8); modrm(3, dst, src); }
    void pavgb_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0xE0); modrm(3, dst, src); }
    void pavgw_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0xE3); modrm(3, dst, src); }
    void pand_xmm(uint8_t dst, uint8_t src)   { emit8(0x66); emit8(0x0F); emit8(0xDB); modrm(3, dst, src); }
    void pandn_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0xDF); modrm(3, dst, src); }
    void psrldq_imm8(uint8_t xmm, uint8_t imm) { emit8(0x66); emit8(0x0F); emit8(0x73); modrm(3, 3, xmm); emit8(imm); }
    void pslldq_imm8(uint8_t xmm, uint8_t imm) { emit8(0x66); emit8(0x0F); emit8(0x73); modrm(3, 7, xmm); emit8(imm); }
    void pshuflw_imm8(uint8_t dst, uint8_t src, uint8_t imm) { emit8(0xF2); emit8(0x0F); emit8(0x70); modrm(3, dst, src); emit8(imm); }
    void pshufhw_imm8(uint8_t dst, uint8_t src, uint8_t imm) { emit8(0xF3); emit8(0x0F); emit8(0x70); modrm(3, dst, src); emit8(imm); }
    void addps_xmm(uint8_t dst, uint8_t src) { emit8(0x0F); emit8(0x58); modrm(3, dst, src); }
    void subps_xmm(uint8_t dst, uint8_t src) { emit8(0x0F); emit8(0x5C); modrm(3, dst, src); }
    void mulps_xmm(uint8_t dst, uint8_t src) { emit8(0x0F); emit8(0x59); modrm(3, dst, src); }
    void movdqu_mem_off_xmm(Reg64 base, Reg64 off, int32_t disp8, uint8_t xmm) {
        emit8(0xF3); rex_if_needed(false, static_cast<Reg64>(xmm), base);
        emit8(0x0F); emit8(0x7F); modrm(1, xmm, 4); sib(0, off, base); emit8(static_cast<uint8_t>(disp8));
    }
    void emit_bswap32_xmm(uint8_t xmm, uint8_t tmp, bool ssse3 = false) {
        if (ssse3) {
            pshufb_xmm_mem_disp(xmm, R11, static_cast<int32_t>(offsetof(SimdConsts, bswap32)));
            return;
        }
        emit_bswap16_xmm(xmm, tmp, false);
        pshuflw_imm8(xmm, xmm, 0xB1);
        pshufhw_imm8(xmm, xmm, 0xB1);
    }
    void punpcklbw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x60); modrm(3, dst, src); }
    void punpckhbw_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x68); modrm(3, dst, src); }
    void punpcklwd_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x61); modrm(3, dst, src); }
    void punpckhwd_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x69); modrm(3, dst, src); }
    void punpckldq_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x62); modrm(3, dst, src); }
    void punpckhdq_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x6A); modrm(3, dst, src); }
    void packuswb_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0x67); modrm(3, dst, src); }
    void packsswb_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0x63); modrm(3, dst, src); }
    void packssdw_xmm(uint8_t dst, uint8_t src)  { emit8(0x66); emit8(0x0F); emit8(0x6B); modrm(3, dst, src); }
    void pcmpgtb_xmm(uint8_t dst, uint8_t src)   { emit8(0x66); emit8(0x0F); emit8(0x64); modrm(3, dst, src); }
    void pcmpeqw_xmm(uint8_t dst, uint8_t src)   { emit8(0x66); emit8(0x0F); emit8(0x75); modrm(3, dst, src); }
    void pmullw_xmm(uint8_t dst, uint8_t src)    { emit8(0x66); emit8(0x0F); emit8(0xD5); modrm(3, dst, src); }
    void psllw_xmm(uint8_t dst, uint8_t src)     { emit8(0x66); emit8(0x0F); emit8(0xF1); modrm(3, dst, src); }
    void psrlw_xmm(uint8_t dst, uint8_t src)     { emit8(0x66); emit8(0x0F); emit8(0xD1); modrm(3, dst, src); }
    void psraw_xmm(uint8_t dst, uint8_t src)     { emit8(0x66); emit8(0x0F); emit8(0xE1); modrm(3, dst, src); }
    void psraw_imm8(uint8_t xmm, uint8_t imm)    { emit8(0x66); emit8(0x0F); emit8(0x71); modrm(3, 4, xmm); emit8(imm); }
    void psrld_imm8(uint8_t xmm, uint8_t imm)    { emit8(0x66); emit8(0x0F); emit8(0x72); modrm(3, 2, xmm); emit8(imm); }
    void psrad_imm8(uint8_t xmm, uint8_t imm)    { emit8(0x66); emit8(0x0F); emit8(0x72); modrm(3, 4, xmm); emit8(imm); }
    void pshufd_xmm(uint8_t dst, uint8_t src, uint8_t imm) { emit8(0x66); emit8(0x0F); emit8(0x70); modrm(3, dst, src); emit8(imm); }
    void pmovmskb_r32_xmm(Reg64 dst, uint8_t src) { emit8(0x66); rex_if_needed(false, dst, static_cast<Reg64>(src)); emit8(0x0F); emit8(0xD7); modrm(3, dst, src); }
    void cvtdq2ps_xmm(uint8_t dst, uint8_t src)  { emit8(0x0F); emit8(0x5B); modrm(3, dst, src); }
    void cvttps2dq_xmm(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x5B); modrm(3, dst, src); }
    void divps_xmm(uint8_t dst, uint8_t src)     { emit8(0x0F); emit8(0x5E); modrm(3, dst, src); }
    void sqrtps_xmm(uint8_t dst, uint8_t src)    { emit8(0x0F); emit8(0x51); modrm(3, dst, src); }
    void xorps_xmm(uint8_t dst, uint8_t src)     { emit8(0x0F); emit8(0x57); modrm(3, dst, src); }
    void andps_xmm(uint8_t dst, uint8_t src)     { emit8(0x0F); emit8(0x54); modrm(3, dst, src); }
    void cmpps_xmm(uint8_t dst, uint8_t src, uint8_t imm) { emit8(0x0F); emit8(0xC2); modrm(3, dst, src); emit8(imm); }
    void pshufb_xmm_xmm(uint8_t dst, uint8_t src) { emit8(0x66); emit8(0x0F); emit8(0x38); emit8(0x00); modrm(3, dst, src); }
    void pshufb_xmm_mem_disp(uint8_t dst, Reg64 base, int32_t disp32) {
        emit8(0x66); rex_if_needed(false, static_cast<Reg64>(dst), base);
        emit8(0x0F); emit8(0x38); emit8(0x00); modrm(2, dst, base); emit32(static_cast<uint32_t>(disp32));
    }
    void pshufb_xmm_mem_idx_disp(uint8_t dst, Reg64 base, Reg64 idx, int32_t disp32) {
        emit8(0x66); rex(false, static_cast<Reg64>(dst), idx, base);
        emit8(0x0F); emit8(0x38); emit8(0x00); modrm(2, dst, 4); sib(0, idx, base); emit32(static_cast<uint32_t>(disp32));
    }
    void movdqa_xmm_mem_disp(uint8_t dst, Reg64 base, int32_t disp32) {
        emit8(0x66); rex_if_needed(false, static_cast<Reg64>(dst), base);
        emit8(0x0F); emit8(0x6F); modrm(2, dst, base); emit32(static_cast<uint32_t>(disp32));
    }
    void mulps_xmm_mem_disp(uint8_t dst, Reg64 base, int32_t disp32) {
        rex_if_needed(false, static_cast<Reg64>(dst), base);
        emit8(0x0F); emit8(0x59); modrm(2, dst, base); emit32(static_cast<uint32_t>(disp32));
    }
    void emit_bswap16_xmm(uint8_t xmm, uint8_t tmp, bool ssse3 = false) {
        if (ssse3) {
            pshufb_xmm_mem_disp(xmm, R11, static_cast<int32_t>(offsetof(SimdConsts, bswap16)));
            return;
        }
        movdqa_xmm(tmp, xmm);
        psrlw_imm8(xmm, 8);
        psllw_imm8(tmp, 8);
        por_xmm(xmm, tmp);
    }
    void movd_xmm_r32(uint8_t xmm, Reg64 src) { emit8(0x66); rex_if_needed(false, static_cast<Reg64>(xmm), src); emit8(0x0F); emit8(0x6E); modrm(3, xmm, src); }
    void movd_r32_xmm(Reg64 dst, uint8_t xmm) { emit8(0x66); rex_if_needed(false, static_cast<Reg64>(xmm), dst); emit8(0x0F); emit8(0x7E); modrm(3, xmm, dst); }
    void movq_xmm_r64(uint8_t xmm, Reg64 src) { emit8(0x66); rex(true, static_cast<Reg64>(xmm), 0, src); emit8(0x0F); emit8(0x6E); modrm(3, xmm, src); }
    void movq_r64_xmm(Reg64 dst, uint8_t xmm) { emit8(0x66); rex(true, static_cast<Reg64>(xmm), 0, dst); emit8(0x0F); emit8(0x7E); modrm(3, xmm, dst); }
    void cvtss2sd(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x5A); modrm(3, dst, src); }
    void cvtsd2ss(uint8_t dst, uint8_t src) { emit8(0xF2); emit8(0x0F); emit8(0x5A); modrm(3, dst, src); }
    void addsd(uint8_t dst, uint8_t src) { emit8(0xF2); emit8(0x0F); emit8(0x58); modrm(3, dst, src); }
    void subsd(uint8_t dst, uint8_t src) { emit8(0xF2); emit8(0x0F); emit8(0x5C); modrm(3, dst, src); }
    void mulsd(uint8_t dst, uint8_t src) { emit8(0xF2); emit8(0x0F); emit8(0x59); modrm(3, dst, src); }
    void divsd(uint8_t dst, uint8_t src) { emit8(0xF2); emit8(0x0F); emit8(0x5E); modrm(3, dst, src); }
    void addss(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x58); modrm(3, dst, src); }
    void subss(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x5C); modrm(3, dst, src); }
    void mulss(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x59); modrm(3, dst, src); }
    void divss(uint8_t dst, uint8_t src) { emit8(0xF3); emit8(0x0F); emit8(0x5E); modrm(3, dst, src); }
    void ucomisd(uint8_t a, uint8_t b) { emit8(0x66); emit8(0x0F); emit8(0x2E); modrm(3, a, b); }
    void pxor_xmm(uint8_t a, uint8_t b) { emit8(0x66); emit8(0x0F); emit8(0xEF); modrm(3, a, b); }

    void movsxd_r64_r32(Reg64 dst, Reg64 src) { rex(true, dst, 0, src); emit8(0x63); modrm(3, dst, src); }
    void movsx_r64_r8(Reg64 dst, Reg64 src)  { rex(true, dst, 0, src); emit8(0x0F); emit8(0xBE); modrm(3, dst, src); }
    void movsx_r64_r16(Reg64 dst, Reg64 src) { rex(true, dst, 0, src); emit8(0x0F); emit8(0xBF); modrm(3, dst, src); }
    void bswap32(Reg64 r) { if (r >= 8) emit8(0x41); emit8(0x0F); emit8(static_cast<uint8_t>(0xC8 + (r & 7))); }
    void bswap64(Reg64 r) { emit8(static_cast<uint8_t>(0x48 | (r >= 8 ? 1 : 0))); emit8(0x0F); emit8(static_cast<uint8_t>(0xC8 + (r & 7))); }
    void ror16(Reg64 r) { emit8(0x66); if (r >= 8) emit8(0x41); emit8(0xC1); modrm(3, 1, r); emit8(8); }

    void test_r64_r64(Reg64 a, Reg64 b) { rex(true, b, 0, a); emit8(0x85); modrm(3, b, a); }
    void test_r32_r32(Reg64 a, Reg64 b) { rex_if_needed(false, b, a); emit8(0x85); modrm(3, b, a); }
    void test_r32_imm32(Reg64 a, uint32_t imm) { rex_if_needed(false, 0, a); emit8(0xF7); modrm(3, 0, a); emit32(imm); }
    void cmp_r32_imm32(Reg64 a, uint32_t imm) { rex_if_needed(false, 0, a); emit8(0x81); modrm(3, 7, a); emit32(imm); }
    void cmp_r64_r64(Reg64 a, Reg64 b) { rex(true, b, 0, a); emit8(0x39); modrm(3, b, a); }
    void cmp_r32_r32(Reg64 a, Reg64 b) { rex_if_needed(false, b, a); emit8(0x39); modrm(3, b, a); }
    void cmp_r64_imm32(Reg64 a, int32_t imm) { rex(true, 0, 0, a); emit8(0x81); modrm(3, 7, a); emit32(static_cast<uint32_t>(imm)); }

    void setcc(uint8_t cc, Reg64 dst) {
        if (dst >= 4) emit8(dst >= 8 ? 0x41 : 0x40);
        emit8(0x0F); emit8(static_cast<uint8_t>(0x90 + cc));
        modrm(3, 0, dst);
    }

    size_t jcc_rel32(uint8_t cc) {
        emit8(0x0F); emit8(static_cast<uint8_t>(0x80 + cc));
        size_t pos = code.size();
        emit32(0);
        return pos;
    }
    size_t jmp_rel32() {
        emit8(0xE9);
        size_t pos = code.size();
        emit32(0);
        return pos;
    }

    // Emit CR0 update from low 32-bit signed value in RAX (clobbers RCX, RDX, R8, R9)
    void emit_update_cr0_from_rax() {
        // Xbox 360 user mode runs with MSR.SF=0: CR0 reflects the signed low
        // 32-bit result, matching XenonCpu's update_cr0 helper.
        // cr = (cr & 0x0FFFFFFF) | (cr0_bits << 28)
        // lt (8) if eax < 0, gt (4) if eax > 0, eq (2) if eax == 0
        mov_r32_cpu(ECX_REG(), kOffCr);
        and_r32_imm32(ECX_REG(), 0x0FFFFFFFU);
        test_r32_r32(RAX, RAX);
        emit8(0x0F); emit8(0x9C); modrm(3, 0, RDX); // setl dl
        emit8(0x41); emit8(0x0F); emit8(0x9F); modrm(3, 0, R8); // setg r8b
        emit8(0x41); emit8(0x0F); emit8(0x94); modrm(3, 0, R9); // sete r9b
        emit8(0x0F); emit8(0xB6); modrm(3, RDX, RDX);
        shl_r32_imm8(RDX, 3);
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R8, R8);
        shl_r32_imm8(R8, 2);
        emit8(0x44); emit8(0x09); modrm(3, R8, RDX); // or edx, r8d
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R9, R9);
        shl_r32_imm8(R9, 1);
        emit8(0x44); emit8(0x09); modrm(3, R9, RDX); // or edx, r9d
        shl_r32_imm8(RDX, 28);
        emit8(0x09); modrm(3, RDX, RCX); // or ecx, edx
        mov_cpu_r32(kOffCr, RCX);
    }
    static constexpr Reg64 ECX_REG() { return RCX; }

    // Emit CR field `crf` update after `cmp_r64_r64(RAX, RDX)` or `cmp_r32_r32(RAX, RDX)`
    void emit_set_crf_signed(uint32_t crf) {
        const uint32_t shift = (7U - crf) * 4U;
        const uint32_t mask = ~(0xFU << shift);
        emit8(0x41); emit8(0x0F); emit8(0x9C); modrm(3, 0, R8);  // setl r8b
        emit8(0x41); emit8(0x0F); emit8(0x9F); modrm(3, 0, R9);  // setg r9b
        emit8(0x41); emit8(0x0F); emit8(0x94); modrm(3, 0, R10); // sete r10b
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R8, R8);
        shl_r32_imm8(R8, 3);
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R9, R9);
        shl_r32_imm8(R9, 2);
        emit8(0x45); emit8(0x09); modrm(3, R9, R8);
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R10, R10);
        shl_r32_imm8(R10, 1);
        emit8(0x45); emit8(0x09); modrm(3, R10, R8);
        if (shift) shl_r32_imm8(R8, static_cast<uint8_t>(shift));
        mov_r32_cpu(RCX, kOffCr);
        and_r32_imm32(RCX, mask);
        emit8(0x44); emit8(0x09); modrm(3, R8, RCX);
        mov_cpu_r32(kOffCr, RCX);
    }

    void emit_set_crf_unsigned(uint32_t crf) {
        const uint32_t shift = (7U - crf) * 4U;
        const uint32_t mask = ~(0xFU << shift);
        emit8(0x41); emit8(0x0F); emit8(0x92); modrm(3, 0, R8);  // setb r8b
        emit8(0x41); emit8(0x0F); emit8(0x97); modrm(3, 0, R9);  // seta r9b
        emit8(0x41); emit8(0x0F); emit8(0x94); modrm(3, 0, R10); // sete r10b
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R8, R8);
        shl_r32_imm8(R8, 3);
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R9, R9);
        shl_r32_imm8(R9, 2);
        emit8(0x45); emit8(0x09); modrm(3, R9, R8);
        emit8(0x45); emit8(0x0F); emit8(0xB6); modrm(3, R10, R10);
        shl_r32_imm8(R10, 1);
        emit8(0x45); emit8(0x09); modrm(3, R10, R8);
        if (shift) shl_r32_imm8(R8, static_cast<uint8_t>(shift));
        mov_r32_cpu(RCX, kOffCr);
        and_r32_imm32(RCX, mask);
        emit8(0x44); emit8(0x09); modrm(3, R8, RCX);
        mov_cpu_r32(kOffCr, RCX);
    }
};

} // namespace

XenonJit::XenonJit() : pages_(kNumPages, nullptr) {
    (void)get_simd_consts();
#ifdef _WIN32
    int info[4]{};
    __cpuid(info, 1);
    has_ssse3_ = (info[2] & (1 << 9)) != 0;
#endif
}

XenonJit::~XenonJit() {
    clear();
}

void XenonJit::clear() {
    for (JitPage* p : pages_) {
        delete p;
    }
    std::fill(pages_.begin(), pages_.end(), nullptr);
#ifdef _WIN32
    for (auto& c : chunks_) {
        if (c.base) {
            VirtualFree(c.base, 0, MEM_RELEASE);
        }
    }
#endif
    chunks_.clear();
    compiled_blocks_ = 0;
}

uint8_t* XenonJit::alloc_code_mem(size_t size) {
    const size_t aligned = (size + 15U) & ~size_t(15U);
    if (chunks_.empty() || chunks_.back().used + aligned > chunks_.back().capacity) {
        const size_t chunk_cap = std::max<size_t>(1024U * 1024U, aligned);
        uint8_t* ptr = nullptr;
#ifdef _WIN32
        ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, chunk_cap, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#endif
        if (!ptr) return nullptr;
        chunks_.push_back({ptr, chunk_cap, 0});
    }
    auto& c = chunks_.back();
    uint8_t* out = c.base + c.used;
    c.used += aligned;
    return out;
}

JitBlockFn XenonJit::get_or_compile(uint32_t pc, const GuestMemory& mem, const XenonKernel& kernel) {
    const uint32_t page_idx = pc >> 12;
    const uint32_t slot = (pc >> 2) & 0x3FFU;
    JitPage* page = pages_[page_idx];
    if (page) {
        if (page->fns[slot]) return page->fns[slot];
        if (page->hot[slot] == kUncompilable) return nullptr;
        if (++page->hot[slot] < kHotThreshold) return nullptr;
    } else {
        page = new JitPage();
        pages_[page_idx] = page;
        page->hot[slot] = 1;
        return nullptr;
    }

    JitBlockFn fn = compile_block(pc, mem, kernel);
    if (!fn) {
        page->hot[slot] = kUncompilable;
        return nullptr;
    }
    page->fns[slot] = fn;
    ++compiled_blocks_;
    return fn;
}

JitBlockFn XenonJit::compile_block(uint32_t start_pc, const GuestMemory& mem, const XenonKernel& kernel) {
    X64Emitter e;
    e.push(RSI);
    e.push(R12);
    e.push(R13);
    e.mov_r64_r64(R12, RCX); // cpu*
    e.mov_r64_r64(R13, RDX); // page_table
    e.mov_r64_imm64(R11, reinterpret_cast<uint64_t>(&get_simd_consts()));

    struct BailoutPatch {
        size_t jcc_pos;
        uint32_t pc;
        uint32_t steps;
    };
    std::vector<BailoutPatch> bailouts;
    std::vector<size_t> epilogue_jmps;

    auto emit_exit_imm = [&](uint32_t next_pc, uint32_t steps_done) {
        const uint64_t ret = (static_cast<uint64_t>(steps_done) << 32) | next_pc;
        e.mov_r64_imm64(RAX, ret);
        epilogue_jmps.push_back(e.jmp_rel32());
    };

    // Helper: compute EA into ECX = uint32_t((ra==0 ? 0 : gpr[ra]) + disp), lookup page into RSI,
    // check page != null and (ea & 0xFFF) <= max_off, else bailout to interpreter.
    // Returns offset in RDX (0..4095).
    auto emit_addr_lookup = [&](uint32_t ra, int32_t disp, uint32_t max_off, uint32_t cur_pc, uint32_t steps_before, bool check_mmio = false) {
        if (ra == 0) {
            e.mov_r32_imm32(RCX, static_cast<uint32_t>(disp));
        } else {
            e.mov_r32_gpr(RCX, ra);
            if (disp != 0) e.add_r32_imm32(RCX, disp);
        }
        e.mov_r32_r32(RDX, RCX);
        e.and_r32_imm32(RDX, 0xFFFU);
        e.cmp_r32_imm32(RDX, max_off);
        bailouts.push_back({e.jcc_rel32(0x7), cur_pc, steps_before}); // ja -> bailout
        e.mov_r32_r32(RAX, RCX);
        e.shr_r32_imm8(RAX, 12);
        e.mov_r64_pagetable(RSI, RAX);
        if (check_mmio) {
            // Bail out to interpreter for Xenos GPU MMIO writes (0x7FC80000..0x7FC8FFFF)
            // so kernel.process_gpu_mmio_write() is invoked.
            e.add_r32_imm32(RAX, -static_cast<int32_t>(0x7FC80U));
            e.cmp_r32_imm32(RAX, 0x10U);
            bailouts.push_back({e.jcc_rel32(0x2), cur_pc, steps_before}); // jb -> bailout
        }
        e.test_r64_r64(RSI, RSI);
        bailouts.push_back({e.jcc_rel32(0x4), cur_pc, steps_before}); // jz -> bailout
    };

    auto emit_addr_lookup_x = [&](uint32_t ra, uint32_t rb, uint32_t max_off, uint32_t cur_pc, uint32_t steps_before, bool check_mmio = false) {
        if (ra == 0) {
            e.mov_r32_gpr(RCX, rb);
        } else {
            e.mov_r32_gpr(RCX, ra);
            e.mov_r32_gpr(RAX, rb);
            e.add_r64_r64(RCX, RAX); // low 32 bits match
        }
        e.mov_r32_r32(RDX, RCX);
        e.and_r32_imm32(RDX, 0xFFFU);
        e.cmp_r32_imm32(RDX, max_off);
        bailouts.push_back({e.jcc_rel32(0x7), cur_pc, steps_before}); // ja -> bailout
        e.mov_r32_r32(RAX, RCX);
        e.shr_r32_imm8(RAX, 12);
        e.mov_r64_pagetable(RSI, RAX);
        if (check_mmio) {
            e.add_r32_imm32(RAX, -static_cast<int32_t>(0x7FC80U));
            e.cmp_r32_imm32(RAX, 0x10U);
            bailouts.push_back({e.jcc_rel32(0x2), cur_pc, steps_before}); // jb -> bailout
        }
        e.test_r64_r64(RSI, RSI);
        bailouts.push_back({e.jcc_rel32(0x4), cur_pc, steps_before}); // jz -> bailout
    };

    auto emit_addr_lookup_x_aligned = [&](uint32_t ra, uint32_t rb, uint32_t align_mask, uint32_t max_off, uint32_t cur_pc, uint32_t steps_before) {
        if (ra == 0) {
            e.mov_r32_gpr(RCX, rb);
        } else {
            e.mov_r32_gpr(RCX, ra);
            e.mov_r32_gpr(RAX, rb);
            e.add_r64_r64(RCX, RAX);
        }
        e.and_r32_imm32(RCX, align_mask);
        e.mov_r32_r32(RDX, RCX);
        e.and_r32_imm32(RDX, 0xFFFU);
        e.cmp_r32_imm32(RDX, max_off);
        bailouts.push_back({e.jcc_rel32(0x7), cur_pc, steps_before}); // ja -> bailout
        e.mov_r32_r32(RAX, RCX);
        e.shr_r32_imm8(RAX, 12);
        e.mov_r64_pagetable(RSI, RAX);
        e.test_r64_r64(RSI, RSI);
        bailouts.push_back({e.jcc_rel32(0x4), cur_pc, steps_before}); // jz -> bailout
    };

    uint32_t cur_pc = start_pc;
    uint32_t steps = 0;
    bool ended_with_branch = false;
    constexpr uint32_t kMaxBlockInsns = 128U;

    for (uint32_t bi = 0; bi < kMaxBlockInsns; ++bi) {
        if (!kernel.is_executable_address(cur_pc)) break;
        uint32_t insn = 0;
        if (!mem.read_be32(cur_pc, insn)) break;
        if (insn == 0U || (insn >> 26) == 1U) break; // stop before invalid or HLE thunk

        const uint32_t op = (insn >> 26) & 0x3FU;
        const uint32_t rd = (insn >> 21) & 0x1FU;
        const uint32_t ra = (insn >> 16) & 0x1FU;
        const uint32_t rb = (insn >> 11) & 0x1FU;
        bool ok = true;

        switch (op) {
        case 4: { // Hot AltiVec / VMX128 ops
            const uint32_t sub = insn & 0xFC0007F3U;
            const uint32_t xo11 = insn & 0x7FFU;
            const uint32_t vd128 = (((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5)) & 127U;
            if (sub == 0x100000C3U || sub == 0x100002C3U) { // lvx128 / lvxl128
                emit_addr_lookup_x_aligned(ra, rb, ~15U, 0xFF0U, cur_pc, steps);
                e.movdqu_xmm_mem(0, RSI, RDX);
                e.movdqu_cpu_xmm(kOffVr + vd128 * 16U, 0);
            } else if (sub == 0x100001C3U || sub == 0x100003D3U) { // stvx128 / stvxl128
                emit_addr_lookup_x_aligned(ra, rb, ~15U, 0xFF0U, cur_pc, steps);
                e.movdqu_xmm_cpu(0, kOffVr + vd128 * 16U);
                e.movdqu_mem_xmm(RSI, RDX, 0);
            } else if (has_ssse3_ && (sub == 0x10000403U || sub == 0x10000603U || sub == 0x10000443U || sub == 0x10000643U)) {
                // lvlx128 / lvrx128
                if (ra == 0) {
                    e.mov_r32_gpr(RCX, rb);
                } else {
                    e.mov_r32_gpr(RCX, ra);
                    e.mov_r32_gpr(RAX, rb);
                    e.add_r64_r64(RCX, RAX);
                }
                e.mov_r32_r32(R8, RCX);
                e.and_r32_imm32(R8, 15U);
                e.shl_r32_imm8(R8, 4);
                e.and_r32_imm32(RCX, ~15U);
                e.mov_r32_r32(RDX, RCX);
                e.and_r32_imm32(RDX, 0xFFFU);
                e.mov_r32_r32(RAX, RCX);
                e.shr_r32_imm8(RAX, 12);
                e.mov_r64_pagetable(RSI, RAX);
                e.test_r64_r64(RSI, RSI);
                bailouts.push_back({e.jcc_rel32(0x4), cur_pc, steps}); // jz -> bailout
                e.movdqu_xmm_mem(0, RSI, RDX);
                const bool is_lvr = (sub == 0x10000443U || sub == 0x10000643U);
                e.pshufb_xmm_mem_idx_disp(0, R11, R8, static_cast<int32_t>(is_lvr ? offsetof(SimdConsts, lvrx) : offsetof(SimdConsts, lvlx)));
                e.movdqu_cpu_xmm(kOffVr + vd128 * 16U, 0);
            } else if ((insn & 0xFC000010U) == 0x10000010U && (insn & 0x3FU) != 0x18U) { // vsldoi128 (exclude vsum* 0x18)
                const uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) | (((insn >> 10) & 1U) << 6);
                const uint32_t vb = ((insn >> 11) & 0x1FU) | ((insn & 3U) << 5);
                const uint32_t sh = (insn >> 6) & 0xFU;
                if (sh == 0U) {
                    e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                } else {
                    e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                    e.psrldq_imm8(0, static_cast<uint8_t>(sh));
                    e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                    e.pslldq_imm8(1, static_cast<uint8_t>(16U - sh));
                    e.por_xmm(0, 1);
                }
                e.movdqu_cpu_xmm(kOffVr + vd128 * 16U, 0);
            } else if ((insn & 0x3FU) == 44U) { // AltiVec vsldoi vd, va, vb, shb
                const uint32_t sh = (insn >> 6) & 0xFU;
                if (sh == 0U) {
                    e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                } else {
                    e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                    e.psrldq_imm8(0, static_cast<uint8_t>(sh));
                    e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                    e.pslldq_imm8(1, static_cast<uint8_t>(16U - sh));
                    e.por_xmm(0, 1);
                }
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (has_ssse3_ && (insn & 0x3FU) == 43U) { // AltiVec vperm vd, va, vb, vc
                const uint32_t vc = (insn >> 6) & 0x1FU;
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.movdqu_xmm_cpu(2, kOffVr + vc * 16U);
                e.movdqa_xmm_mem_disp(3, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_0f)));
                e.movdqa_xmm_mem_disp(4, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_1f)));
                e.pand_xmm(2, 4);        // idx & 0x1F
                e.movdqa_xmm(4, 2);
                e.pand_xmm(4, 3);        // idx & 0x0F
                e.pcmpgtb_xmm(2, 3);     // 0xFF if >=16 else 0x00
                e.movdqa_xmm(3, 2);
                e.por_xmm(3, 4);         // va_sel
                e.movdqa_xmm_mem_disp(5, R11, static_cast<int32_t>(offsetof(SimdConsts, all_ff)));
                e.pandn_xmm(2, 5);       // ~>=16
                e.por_xmm(2, 4);         // vb_sel
                e.pshufb_xmm_xmm(0, 3);
                e.pshufb_xmm_xmm(1, 2);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if ((insn & 0x3FU) == 42U) { // AltiVec vsel vd, va, vb, vc
                const uint32_t vc = (insn >> 6) & 0x1FU;
                e.movdqu_xmm_cpu(0, kOffVr + vc * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.movdqu_xmm_cpu(2, kOffVr + ra * 16U);
                e.pand_xmm(1, 0);
                e.pandn_xmm(0, 2);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if ((insn & 0x3FU) == 0x2EU || (insn & 0x3FU) == 0x2FU) { // vmaddfp / vnmsubfp
                const uint32_t vc = (insn >> 6) & 0x1FU;
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_xmm_cpu(1, kOffVr + vc * 16U);
                e.emit_bswap32_xmm(1, 3, has_ssse3_);
                e.mulps_xmm(0, 1);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap32_xmm(1, 3, has_ssse3_);
                if ((insn & 0x3FU) == 0x2EU) {
                    e.addps_xmm(0, 1);
                } else {
                    e.subps_xmm(0, 1);
                    e.movdqa_xmm_mem_disp(1, R11, static_cast<int32_t>(offsetof(SimdConsts, sign_f32)));
                    e.xorps_xmm(0, 1);
                }
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if ((insn & 0x3FU) == 0x22U) { // vmladduhm
                const uint32_t vc = (insn >> 6) & 0x1FU;
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                e.pmullw_xmm(0, 1);
                e.movdqu_xmm_cpu(1, kOffVr + vc * 16U);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                e.paddw_xmm(0, 1);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x402U) { // vavgub
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.pavgb_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x442U) { // vavguh
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                e.pavgw_xmm(0, 1);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x404U) { // vand
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.pand_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x000U || xo11 == 0x400U) { // vaddubm / vsububm
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                if (xo11 == 0x000U) e.paddb_xmm(0, 1);
                else e.psubb_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x00CU || xo11 == 0x04CU || xo11 == 0x08CU ||
                       xo11 == 0x10CU || xo11 == 0x14CU || xo11 == 0x18CU) { // vmrgh* / vmrgl*
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                if (xo11 == 0x00CU) e.punpcklbw_xmm(0, 1);
                else if (xo11 == 0x10CU) e.punpckhbw_xmm(0, 1);
                else if (xo11 == 0x04CU) e.punpcklwd_xmm(0, 1);
                else if (xo11 == 0x14CU) e.punpckhwd_xmm(0, 1);
                else if (xo11 == 0x08CU) e.punpckldq_xmm(0, 1);
                else e.punpckhdq_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x10EU || xo11 == 0x18EU) { // vpkshus / vpkshss
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                if (xo11 == 0x10EU) e.packuswb_xmm(0, 1);
                else e.packsswb_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x20CU) { // vspltb
                e.mov_r8z_cpu(RAX, kOffVr + rb * 16U + (ra & 15U));
                e.mov_r64_imm64(RDX, 0x0101010101010101ULL);
                e.imul_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + rd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + rd * 16U + 8U, RAX);
            } else if (xo11 == 0x24CU) { // vsplth
                e.mov_r16z_cpu(RAX, kOffVr + rb * 16U + (ra & 7U) * 2U);
                e.mov_r64_imm64(RDX, 0x0001000100010001ULL);
                e.imul_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + rd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + rd * 16U + 8U, RAX);
            } else if (xo11 == 0x28CU) { // vspltw
                e.mov_r32_cpu(RAX, kOffVr + rb * 16U + (ra & 3U) * 4U);
                e.mov_r64_imm64(RDX, 0x0000000100000001ULL);
                e.imul_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + rd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + rd * 16U + 8U, RAX);
            } else if (xo11 == 0x20EU || xo11 == 0x28EU) { // vupkhsb / vupklsb
                e.movdqu_xmm_cpu(0, kOffVr + rb * 16U);
                e.pxor_xmm(1, 1);
                e.pcmpgtb_xmm(1, 0);
                if (xo11 == 0x20EU) e.punpcklbw_xmm(1, 0);
                else e.punpckhbw_xmm(1, 0);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 1);
            } else if (xo11 == 0x24EU || xo11 == 0x2CEU) { // vupkhsh / vupklsh
                e.movdqu_xmm_cpu(0, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqa_xmm(1, 0);
                e.psraw_imm8(1, 15);
                if (xo11 == 0x24EU) e.punpcklwd_xmm(0, 1);
                else e.punpckhwd_xmm(0, 1);
                e.emit_bswap32_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x34AU || xo11 == 0x30AU) { // vcfsx / vcfux
                e.movdqu_xmm_cpu(0, kOffVr + rb * 16U);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                if (xo11 == 0x34AU) {
                    e.cvtdq2ps_xmm(0, 0);
                } else {
                    e.movdqa_xmm(1, 0);
                    e.psrld_imm8(1, 1);
                    e.movdqa_xmm_mem_disp(2, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_01)));
                    e.pand_xmm(0, 2);
                    e.cvtdq2ps_xmm(1, 1);
                    e.addps_xmm(1, 1);
                    e.cvtdq2ps_xmm(0, 0);
                    e.addps_xmm(0, 1);
                }
                if (ra != 0U) {
                    e.mulps_xmm_mem_disp(0, R11, static_cast<int32_t>(offsetof(SimdConsts, ldexp_neg) + ra * 16U));
                }
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x3CAU) { // vctsxs
                e.movdqu_xmm_cpu(0, kOffVr + rb * 16U);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                if (ra != 0U) {
                    e.mulps_xmm_mem_disp(0, R11, static_cast<int32_t>(offsetof(SimdConsts, ldexp_pos) + ra * 16U));
                }
                e.movdqa_xmm(1, 0);
                e.cmpps_xmm(1, 0, 0); // ordered (not NaN) -> 0xFFFFFFFF
                e.movdqa_xmm_mem_disp(2, R11, static_cast<int32_t>(offsetof(SimdConsts, max_s32_f32)));
                e.cmpps_xmm(2, 0, 2); // 2147483648.0f <= x -> 0xFFFFFFFF
                e.andps_xmm(2, 1);    // exclude NaN
                e.cvttps2dq_xmm(0, 0);
                e.pand_xmm(0, 1);     // NaN -> 0
                e.pxor_xmm(0, 2);     // >= 2^31: 0x80000000 ^ 0xFFFFFFFF = 0x7FFFFFFF
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x30CU || xo11 == 0x34CU || xo11 == 0x38CU) { // vspltisb / vspltish / vspltisw
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint64_t val64 = 0;
                if (xo11 == 0x30CU) {
                    val64 = static_cast<uint64_t>(static_cast<uint8_t>(simm)) * 0x0101010101010101ULL;
                } else if (xo11 == 0x34CU) {
                    uint16_t h = static_cast<uint16_t>(simm);
                    uint16_t h_be = static_cast<uint16_t>((h >> 8) | (h << 8));
                    val64 = static_cast<uint64_t>(h_be) * 0x0001000100010001ULL;
                } else {
                    uint32_t w = static_cast<uint32_t>(simm);
                    uint32_t w_be = ((w >> 24) & 0xFFU) | (((w >> 16) & 0xFFU) << 8) |
                                    (((w >> 8) & 0xFFU) << 16) | ((w & 0xFFU) << 24);
                    val64 = (static_cast<uint64_t>(w_be) << 32) | w_be;
                }
                e.mov_r64_imm64(RAX, val64);
                e.mov_cpu_r64(kOffVr + rd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + rd * 16U + 8U, RAX);
            } else if (xo11 == 0x4C4U) { // vxor
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.pxor_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x484U) { // vor
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x040U || xo11 == 0x440U || xo11 == 0x340U || xo11 == 0x740U) {
                // vadduhm / vsubuhm / vaddshs / vsubshs (8x big-endian int16/uint16 lanes)
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                if (xo11 == 0x040U) e.paddw_xmm(0, 1);
                else if (xo11 == 0x440U) e.psubw_xmm(0, 1);
                else if (xo11 == 0x340U) e.paddsw_xmm(0, 1);
                else e.psubsw_xmm(0, 1);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
            } else if (xo11 == 0x144U || xo11 == 0x244U || xo11 == 0x344U) {
                // vslh / vsrh / vsrah (8x big-endian 16-bit per-lane variable shifts)
                // Fast-path when all 8 shift counts in vr[rb] are equal: single SSE2 vector shift.
                e.movdqu_xmm_cpu(1, kOffVr + rb * 16U);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                e.movdqa_xmm_mem_disp(2, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_0f_w)));
                e.pand_xmm(1, 2);
                e.pshuflw_imm8(2, 1, 0x00);
                e.pshufd_xmm(2, 2, 0x00);
                e.pcmpeqw_xmm(2, 1);
                e.pmovmskb_r32_xmm(RAX, 2);
                e.cmp_r32_imm32(RAX, 0xFFFFU);
                const size_t j_slow = e.jcc_rel32(0x5); // jne -> slow scalar loop
                e.movd_r32_xmm(RAX, 1);
                e.and_r32_imm32(RAX, 0xFFFFU);
                e.movd_xmm_r32(1, RAX);
                e.movdqu_xmm_cpu(0, kOffVr + ra * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                if (xo11 == 0x144U) e.psllw_xmm(0, 1);
                else if (xo11 == 0x244U) e.psrlw_xmm(0, 1);
                else e.psraw_xmm(0, 1);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
                const size_t j_done = e.jmp_rel32();
                e.patch32(j_slow, static_cast<int32_t>(e.code.size() - (j_slow + 4)));
                e.mov_r32_imm32(R8, 0U);
                const size_t loop_top = e.code.size();
                e.mov_r16z_cpu_idx(RAX, R8, kOffVr + ra * 16U);
                e.ror16(RAX);
                e.mov_r8z_cpu_idx(RCX, R8, kOffVr + rb * 16U + 1U);
                e.and_r32_imm32(RCX, 15U);
                e.emit8(0x66); e.emit8(0xD3);
                e.modrm(3, (xo11 == 0x144U) ? 4 : ((xo11 == 0x244U) ? 5 : 7), RAX);
                e.ror16(RAX);
                e.mov_cpu_idx_r16(R8, kOffVr + rd * 16U, RAX);
                e.add_r32_imm32(R8, 2);
                e.cmp_r32_imm32(R8, 16U);
                const size_t j_loop = e.jcc_rel32(0xC); // jl
                e.patch32(j_loop, static_cast<int32_t>(loop_top - (j_loop + 4)));
                e.patch32(j_done, static_cast<int32_t>(e.code.size() - (j_done + 4)));
            } else {
                ok = false;
            }
            break;
        }
        case 5: { // VMX128 3-operand float/logical ops
            if ((insn & 0xFC000210U) == 0x14000000U) { // vperm128
                if (!has_ssse3_) { ok = false; break; }
                const uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
                const uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) | (((insn >> 10) & 1U) << 6);
                const uint32_t vb = ((insn >> 11) & 0x1FU) | ((insn & 3U) << 5);
                const uint32_t vc = (insn >> 6) & 7U;
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.movdqu_xmm_cpu(2, kOffVr + vc * 16U);
                e.movdqa_xmm_mem_disp(3, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_0f)));
                e.movdqa_xmm_mem_disp(4, R11, static_cast<int32_t>(offsetof(SimdConsts, mask_1f)));
                e.pand_xmm(2, 4);
                e.movdqa_xmm(4, 2);
                e.pand_xmm(4, 3);
                e.pcmpgtb_xmm(2, 3);
                e.movdqa_xmm(3, 2);
                e.por_xmm(3, 4);
                e.movdqa_xmm_mem_disp(5, R11, static_cast<int32_t>(offsetof(SimdConsts, all_ff)));
                e.pandn_xmm(2, 5);
                e.por_xmm(2, 4);
                e.pshufb_xmm_xmm(0, 3);
                e.pshufb_xmm_xmm(1, 2);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
                break;
            }
            const uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            const uint32_t va = ((insn >> 16) & 0x1FU) | (((insn >> 5) & 1U) << 5) | (((insn >> 10) & 1U) << 6);
            const uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            const uint32_t sub = (insn >> 4) & 0x3DU;
            if (sub == 0x21U) { // vand128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.pand_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x25U) { // vandc128 (va & ~vb)
                e.movdqu_xmm_cpu(0, kOffVr + vb * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + va * 16U);
                e.pandn_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x29U) { // vnor128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.por_xmm(0, 1);
                e.movdqa_xmm_mem_disp(1, R11, static_cast<int32_t>(offsetof(SimdConsts, all_ff)));
                e.pxor_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x2DU) { // vor128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x31U) { // vxor128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.pxor_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x35U) { // vsel128: (va & ~vd) | (vb & vd)
                e.movdqu_xmm_cpu(0, kOffVr + vd * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.movdqu_xmm_cpu(2, kOffVr + va * 16U);
                e.pand_xmm(1, 0);
                e.pandn_xmm(0, 2);
                e.por_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x20U || sub == 0x24U) { // vpkshss128 / vpkshus128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.emit_bswap16_xmm(1, 2, has_ssse3_);
                if (sub == 0x24U) e.packuswb_xmm(0, 1);
                else e.packsswb_xmm(0, 1);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x28U) { // vpkswss128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.emit_bswap32_xmm(0, 2, has_ssse3_);
                e.emit_bswap32_xmm(1, 2, has_ssse3_);
                e.packssdw_xmm(0, 1);
                e.emit_bswap16_xmm(0, 2, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x01U || sub == 0x05U || sub == 0x09U || sub == 0x0DU || sub == 0x11U || sub == 0x15U) {
                // vaddfp128 / vsubfp128 / vmulfp128 / vmaddfp128 / vmaddcfp128 / vnmsubfp128
                e.movdqu_xmm_cpu(0, kOffVr + va * 16U);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.emit_bswap32_xmm(1, 3, has_ssse3_);
                if (sub == 0x01U) e.addps_xmm(0, 1);
                else if (sub == 0x05U) e.subps_xmm(0, 1);
                else if (sub == 0x09U) e.mulps_xmm(0, 1);
                else if (sub == 0x0DU) {
                    e.movdqu_xmm_cpu(2, kOffVr + vd * 16U);
                    e.emit_bswap32_xmm(2, 3, has_ssse3_);
                    e.mulps_xmm(0, 1);
                    e.addps_xmm(0, 2);
                } else if (sub == 0x11U) { // va * vd + vb
                    e.movdqu_xmm_cpu(2, kOffVr + vd * 16U);
                    e.emit_bswap32_xmm(2, 3, has_ssse3_);
                    e.mulps_xmm(0, 2);
                    e.addps_xmm(0, 1);
                } else { // 0x15: -(va * vb - vd)
                    e.movdqu_xmm_cpu(2, kOffVr + vd * 16U);
                    e.emit_bswap32_xmm(2, 3, has_ssse3_);
                    e.mulps_xmm(0, 1);
                    e.subps_xmm(0, 2);
                    e.movdqa_xmm_mem_disp(1, R11, static_cast<int32_t>(offsetof(SimdConsts, sign_f32)));
                    e.xorps_xmm(0, 1);
                }
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else {
                ok = false;
            }
            break;
        }
        case 6: { // VMX128 (vspltisw128, vspltw128, vpermwi128, vrefp128, vrsqrtefp128)
            const uint32_t sub = (insn >> 4) & 0x7FU;
            const uint32_t vd = ((insn >> 21) & 0x1FU) | (((insn >> 2) & 3U) << 5);
            const uint32_t vb = ((insn >> 11) & 0x1FU) | (((insn >> 0) & 3U) << 5);
            if (sub == 0x77U || (insn & 0x000007F3U) == 0x00000770U) { // vspltisw128
                int32_t simm = static_cast<int32_t>(ra);
                if (simm & 0x10) simm |= ~0x1F;
                uint32_t w = static_cast<uint32_t>(simm);
                uint32_t w_be = ((w >> 24) & 0xFFU) | (((w >> 16) & 0xFFU) << 8) |
                                (((w >> 8) & 0xFFU) << 16) | ((w & 0xFFU) << 24);
                uint64_t val64 = (static_cast<uint64_t>(w_be) << 32) | w_be;
                e.mov_r64_imm64(RAX, val64);
                e.mov_cpu_r64(kOffVr + vd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + vd * 16U + 8U, RAX);
            } else if (sub == 0x73U || (insn & 0x000007F3U) == 0x00000730U) { // vspltw128
                const uint32_t lane = (insn >> 16) & 0x3U;
                e.mov_r32_cpu(RAX, kOffVr + vb * 16U + lane * 4U);
                e.mov_r64_imm64(RDX, 0x0000000100000001ULL);
                e.imul_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + vd * 16U, RAX);
                e.mov_cpu_r64(kOffVr + vd * 16U + 8U, RAX);
            } else if ((insn & 0x00000630U) == 0x00000210U) { // vpermwi128
                const uint32_t perm = ((insn >> 16) & 0x1FU) | (((insn >> 6) & 0x7U) << 5);
                const uint8_t s0 = static_cast<uint8_t>((perm >> 6) & 3U);
                const uint8_t s1 = static_cast<uint8_t>((perm >> 4) & 3U);
                const uint8_t s2 = static_cast<uint8_t>((perm >> 2) & 3U);
                const uint8_t s3 = static_cast<uint8_t>(perm & 3U);
                const uint8_t imm8 = static_cast<uint8_t>(s0 | (s1 << 2) | (s2 << 4) | (s3 << 6));
                e.movdqu_xmm_cpu(0, kOffVr + vb * 16U);
                e.pshufd_xmm(0, 0, imm8);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x63U) { // vrefp128
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.emit_bswap32_xmm(1, 3, has_ssse3_);
                e.pxor_xmm(2, 2);
                e.cmpps_xmm(2, 1, 4); // NEQ 0.0f -> 0xFFFFFFFF
                e.movdqa_xmm_mem_disp(0, R11, static_cast<int32_t>(offsetof(SimdConsts, f32_one)));
                e.divps_xmm(0, 1);
                e.andps_xmm(0, 2);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else if (sub == 0x67U) { // vrsqrtefp128
                e.movdqu_xmm_cpu(1, kOffVr + vb * 16U);
                e.emit_bswap32_xmm(1, 3, has_ssse3_);
                e.pxor_xmm(2, 2);
                e.cmpps_xmm(2, 1, 1); // 0.0f < x -> 0xFFFFFFFF
                e.sqrtps_xmm(1, 1);
                e.movdqa_xmm_mem_disp(0, R11, static_cast<int32_t>(offsetof(SimdConsts, f32_one)));
                e.divps_xmm(0, 1);
                e.andps_xmm(0, 2);
                e.emit_bswap32_xmm(0, 3, has_ssse3_);
                e.movdqu_cpu_xmm(kOffVr + vd * 16U, 0);
            } else {
                ok = false;
            }
            break;
        }
        case 14: { // addi
            int32_t simm = sext16(insn);
            if (ra == 0) {
                e.mov_r32_imm32(RAX, static_cast<uint32_t>(simm));
                e.mov_gpr_r64(rd, RAX);
            } else {
                e.mov_r32_gpr(RAX, ra);
                if (simm != 0) e.add_r32_imm32(RAX, simm);
                e.mov_gpr_r64(rd, RAX);
            }
            break;
        }
        case 15: { // addis
            int32_t simm = static_cast<int32_t>(static_cast<uint32_t>(sext16(insn)) << 16);
            if (ra == 0) {
                e.mov_r32_imm32(RAX, static_cast<uint32_t>(simm));
                e.mov_gpr_r64(rd, RAX);
            } else {
                e.mov_r32_gpr(RAX, ra);
                if (simm != 0) e.add_r32_imm32(RAX, simm);
                e.mov_gpr_r64(rd, RAX);
            }
            break;
        }
        case 7: { // mulli
            int32_t simm = sext16(insn);
            e.mov_r64_gpr(RAX, ra);
            e.mov_r64_imm64(RDX, static_cast<uint64_t>(static_cast<int64_t>(simm)));
            e.imul_r64_r64(RAX, RDX);
            e.mov_gpr_r64(rd, RAX);
            break;
        }
        case 8: { // subfic
            int64_t simm = sext16(insn);
            e.mov_r64_imm64(RAX, static_cast<uint64_t>(simm));
            e.mov_r64_gpr(RDX, ra);
            e.sub_r64_r64(RAX, RDX);
            e.setcc(0x3, RCX); // setae (uint64_t(simm) >= gpr[ra])
            e.mov_gpr_r64(rd, RAX);
            e.mov_r64_cpu(RDX, kOffXer);
            e.mov_r64_imm64(R8, ~(1ULL << 29));
            e.and_r64_r64(RDX, R8);
            e.movzx_r32_r8(RCX, RCX);
            e.shl_r32_imm8(RCX, 29);
            e.or_r64_r64(RDX, RCX);
            e.mov_cpu_r64(kOffXer, RDX);
            break;
        }
        case 12: case 13: { // addic / addic.
            int64_t simm = sext16(insn);
            e.mov_r64_gpr(RAX, ra);
            e.mov_r64_imm64(RDX, static_cast<uint64_t>(simm));
            e.add_r64_r64(RAX, RDX);
            e.setcc(0x2, RCX); // setb (carry)
            e.mov_gpr_r64(rd, RAX);
            e.mov_r64_cpu(RDX, kOffXer);
            e.mov_r64_imm64(R8, ~(1ULL << 29));
            e.and_r64_r64(RDX, R8);
            e.movzx_r32_r8(RCX, RCX);
            e.shl_r32_imm8(RCX, 29);
            e.or_r64_r64(RDX, RCX);
            e.mov_cpu_r64(kOffXer, RDX);
            if (op == 13U) e.emit_update_cr0_from_rax();
            break;
        }
        case 24: { // ori
            uint32_t uimm = insn & 0xFFFFU;
            if (uimm == 0U && rd == ra) {
                // nop
            } else {
                e.mov_r32_gpr(RAX, rd);
                if (uimm) e.or_r32_imm32(RAX, uimm);
                e.mov_gpr_r64(ra, RAX);
            }
            break;
        }
        case 25: { // oris
            uint32_t uimm = (insn & 0xFFFFU) << 16;
            e.mov_r32_gpr(RAX, rd);
            if (uimm) e.or_r32_imm32(RAX, uimm);
            e.mov_gpr_r64(ra, RAX);
            break;
        }
        case 26: { // xori
            uint32_t uimm = insn & 0xFFFFU;
            e.mov_r32_gpr(RAX, rd);
            if (uimm) e.xor_r32_imm32(RAX, uimm);
            e.mov_gpr_r64(ra, RAX);
            break;
        }
        case 27: { // xoris
            uint32_t uimm = (insn & 0xFFFFU) << 16;
            e.mov_r32_gpr(RAX, rd);
            if (uimm) e.xor_r32_imm32(RAX, uimm);
            e.mov_gpr_r64(ra, RAX);
            break;
        }
        case 28: { // andi.
            uint32_t uimm = insn & 0xFFFFU;
            e.mov_r32_gpr(RAX, rd);
            e.and_r32_imm32(RAX, uimm);
            e.mov_gpr_r64(ra, RAX);
            e.emit_update_cr0_from_rax();
            break;
        }
        case 29: { // andis.
            uint32_t uimm = (insn & 0xFFFFU) << 16;
            e.mov_r32_gpr(RAX, rd);
            e.and_r32_imm32(RAX, uimm);
            e.mov_gpr_r64(ra, RAX);
            e.emit_update_cr0_from_rax();
            break;
        }
        case 10: { // cmpli
            uint32_t crf = (insn >> 23) & 7U;
            uint32_t uimm = insn & 0xFFFFU;
            bool l = (insn & (1U << 21)) != 0;
            if (l) {
                e.mov_r64_gpr(RAX, ra);
                e.mov_r64_imm64(RDX, uimm);
                e.cmp_r64_r64(RAX, RDX);
            } else {
                e.mov_r32_gpr(RAX, ra);
                e.mov_r32_imm32(RDX, uimm);
                e.cmp_r32_r32(RAX, RDX);
            }
            e.emit_set_crf_unsigned(crf);
            break;
        }
        case 11: { // cmpi
            uint32_t crf = (insn >> 23) & 7U;
            int64_t simm = sext16(insn);
            bool l = (insn & (1U << 21)) != 0;
            if (l) {
                e.mov_r64_gpr(RAX, ra);
                e.mov_r64_imm64(RDX, static_cast<uint64_t>(simm));
                e.cmp_r64_r64(RAX, RDX);
            } else {
                e.mov_r32_gpr(RAX, ra);
                e.mov_r32_imm32(RDX, static_cast<uint32_t>(static_cast<int32_t>(simm)));
                e.cmp_r32_r32(RAX, RDX);
            }
            e.emit_set_crf_signed(crf);
            break;
        }
        case 21: { // rlwinm rA, rS, SH, MB, ME
            uint32_t sh = (insn >> 11) & 0x1FU;
            uint32_t mb = (insn >> 6) & 0x1FU;
            uint32_t me = (insn >> 1) & 0x1FU;
            uint32_t mask = ppc_mask32(mb, me);
            e.mov_r32_gpr(RAX, rd);
            if (sh) e.rol_r32_imm8(RAX, static_cast<uint8_t>(sh));
            e.and_r32_imm32(RAX, mask);
            e.mov_gpr_r64(ra, RAX);
            if (insn & 1U) {
                e.movsxd_r64_r32(RAX, RAX);
                e.emit_update_cr0_from_rax();
            }
            break;
        }
        case 20: { // rlwimi rA, rS, SH, MB, ME
            uint32_t sh = rb;
            uint32_t mb = (insn >> 6) & 0x1FU;
            uint32_t me = (insn >> 1) & 0x1FU;
            uint32_t mask = ppc_mask32(mb, me);
            e.mov_r32_gpr(RAX, rd);
            if (sh) e.rol_r32_imm8(RAX, static_cast<uint8_t>(sh));
            e.and_r32_imm32(RAX, mask);
            e.mov_r32_gpr(RDX, ra);
            e.and_r32_imm32(RDX, ~mask);
            e.or_r64_r64(RAX, RDX);
            e.mov_gpr_r64(ra, RAX);
            if (insn & 1U) e.emit_update_cr0_from_rax();
            break;
        }
        case 30: { // MD/MDS 64-bit rotate (rldicl/rldicr/rldic/rldimi)
            uint32_t sub3 = (insn >> 2) & 7U;
            if (sub3 > 3U) {
                ok = false;
                break;
            }
            uint32_t sh = ((insn >> 11) & 0x1FU) | (((insn >> 1) & 1U) << 5);
            uint32_t m_bit = ((insn >> 6) & 0x1FU) | (((insn >> 5) & 1U) << 5);
            uint64_t mask = 0;
            if (sub3 == 0U) {
                mask = (m_bit == 0U) ? ~0ULL : (~0ULL >> m_bit);
            } else if (sub3 == 1U) {
                mask = (m_bit == 63U) ? ~0ULL : (~0ULL << (63U - m_bit));
            } else {
                uint64_t m1 = (m_bit == 0U) ? ~0ULL : (~0ULL >> m_bit);
                uint64_t m2 = (sh == 0U) ? ~0ULL : (~0ULL << sh);
                mask = m1 & m2;
            }
            e.mov_r64_gpr(RAX, rd);
            if (sh) e.rol_r64_imm8(RAX, static_cast<uint8_t>(sh));
            e.mov_r64_imm64(RDX, mask);
            e.and_r64_r64(RAX, RDX);
            if (sub3 == 3U) { // rldimi
                e.mov_r64_gpr(RCX, ra);
                e.mov_r64_imm64(RDX, ~mask);
                e.and_r64_r64(RCX, RDX);
                e.or_r64_r64(RAX, RCX);
            }
            e.mov_gpr_r64(ra, RAX);
            if (insn & 1U) e.emit_update_cr0_from_rax();
            break;
        }
        case 32: case 33: { // lwz / lwzu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFCU, cur_pc, steps);
            e.mov_r32_mem(RAX, RSI, RDX);
            e.bswap32(RAX);
            e.mov_gpr_r64(rd, RAX);
            if (op == 33 && ra != 0 && ra != rd) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 34: case 35: { // lbz / lbzu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFFU, cur_pc, steps);
            e.mov_r8z_mem(RAX, RSI, RDX);
            e.mov_gpr_r64(rd, RAX);
            if (op == 35 && ra != 0 && ra != rd) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 40: case 41: case 42: { // lhz / lhzu / lha
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFEU, cur_pc, steps);
            e.mov_r16z_mem(RAX, RSI, RDX);
            e.ror16(RAX);
            if (op == 42) e.movsx_r64_r16(RAX, RAX);
            e.mov_gpr_r64(rd, RAX);
            if (op == 41 && ra != 0 && ra != rd) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 36: case 37: { // stw / stwu
            int32_t disp = sext16(insn);
            if (cur_pc == 0x8240981CU) { ok = false; break; }
            emit_addr_lookup(ra, disp, 0xFFCU, cur_pc, steps, true);
            e.mov_r32_gpr(RAX, rd);
            e.bswap32(RAX);
            e.mov_mem_r32(RSI, RDX, RAX);
            if (op == 37 && ra != 0) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 38: case 39: { // stb / stbu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFFU, cur_pc, steps);
            e.mov_r32_gpr(RAX, rd);
            e.mov_mem_r8(RSI, RDX, RAX);
            if (op == 39 && ra != 0) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 44: case 45: { // sth / sthu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFEU, cur_pc, steps);
            e.mov_r32_gpr(RAX, rd);
            e.ror16(RAX);
            e.mov_mem_r16(RSI, RDX, RAX);
            if (op == 45 && ra != 0) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 58: { // ld (ds=0)
            if ((insn & 3U) == 0U) {
                int32_t disp = static_cast<int16_t>(insn & 0xFFFCU);
                emit_addr_lookup(ra, disp, 0xFF8U, cur_pc, steps);
                e.mov_r64_mem(RAX, RSI, RDX);
                e.bswap64(RAX);
                e.mov_gpr_r64(rd, RAX);
            } else {
                ok = false;
            }
            break;
        }
        case 62: { // std (ds=0)
            if ((insn & 3U) == 0U) {
                int32_t disp = static_cast<int16_t>(insn & 0xFFFCU);
                emit_addr_lookup(ra, disp, 0xFF8U, cur_pc, steps);
                e.mov_r64_gpr(RAX, rd);
                e.bswap64(RAX);
                e.mov_mem_r64(RSI, RDX, RAX);
            } else {
                ok = false;
            }
            break;
        }
        case 48: case 49: { // lfs / lfsu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFCU, cur_pc, steps);
            e.mov_r32_mem(RAX, RSI, RDX);
            e.bswap32(RAX);
            e.movd_xmm_r32(0, RAX);
            e.cvtss2sd(0, 0);
            e.movsd_cpu_xmm(kOffFpr + rd * 8U, 0);
            if (op == 49U && ra != 0U) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 50: case 51: { // lfd / lfdu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFF8U, cur_pc, steps);
            e.mov_r64_mem(RAX, RSI, RDX);
            e.bswap64(RAX);
            e.mov_cpu_r64(kOffFpr + rd * 8U, RAX);
            if (op == 51U && ra != 0U) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 52: case 53: { // stfs / stfsu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFFCU, cur_pc, steps);
            e.movsd_xmm_cpu(0, kOffFpr + rd * 8U);
            e.cvtsd2ss(0, 0);
            e.movd_r32_xmm(RAX, 0);
            e.bswap32(RAX);
            e.mov_mem_r32(RSI, RDX, RAX);
            if (op == 53U && ra != 0U) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 54: case 55: { // stfd / stfdu
            int32_t disp = sext16(insn);
            emit_addr_lookup(ra, disp, 0xFF8U, cur_pc, steps);
            e.mov_r64_cpu(RAX, kOffFpr + rd * 8U);
            e.bswap64(RAX);
            e.mov_mem_r64(RSI, RDX, RAX);
            if (op == 55U && ra != 0U) e.mov_gpr_r64(ra, RCX);
            break;
        }
        case 59: { // Single-precision FPU
            const uint32_t xo5 = (insn >> 1) & 0x1FU;
            const uint32_t frd = rd, fra = ra, frb = rb, frc = (insn >> 6) & 0x1FU;
            if (xo5 == 18U || xo5 == 20U || xo5 == 21U || xo5 == 25U ||
                xo5 == 28U || xo5 == 29U || xo5 == 30U || xo5 == 31U) {
                e.movsd_xmm_cpu(0, kOffFpr + fra * 8U);
                e.cvtsd2ss(0, 0);
                if (xo5 == 25U) {
                    e.movsd_xmm_cpu(1, kOffFpr + frc * 8U);
                    e.cvtsd2ss(1, 1);
                    e.mulss(0, 1);
                } else if (xo5 == 28U || xo5 == 29U || xo5 == 30U || xo5 == 31U) {
                    e.movsd_xmm_cpu(1, kOffFpr + frb * 8U);
                    e.cvtsd2ss(1, 1);
                    e.movsd_xmm_cpu(2, kOffFpr + frc * 8U);
                    e.cvtsd2ss(2, 2);
                    e.mulss(0, 2);
                    if (xo5 == 28U || xo5 == 30U) e.subss(0, 1);
                    else e.addss(0, 1);
                    if (xo5 == 30U || xo5 == 31U) {
                        e.pxor_xmm(1, 1);
                        e.subss(1, 0);
                        e.movd_r32_xmm(RAX, 1);
                        e.movd_xmm_r32(0, RAX);
                    }
                } else {
                    e.movsd_xmm_cpu(1, kOffFpr + frb * 8U);
                    e.cvtsd2ss(1, 1);
                    if (xo5 == 18U) e.divss(0, 1);
                    else if (xo5 == 20U) e.subss(0, 1);
                    else e.addss(0, 1);
                }
                e.cvtss2sd(0, 0);
                e.movsd_cpu_xmm(kOffFpr + frd * 8U, 0);
            } else {
                ok = false;
            }
            break;
        }
        case 63: { // Double-precision FPU
            const uint32_t xo10 = (insn >> 1) & 0x3FFU;
            const uint32_t xo5  = (insn >> 1) & 0x1FU;
            const uint32_t frd = rd, fra = ra, frb = rb, frc = (insn >> 6) & 0x1FU;
            if (xo10 == 0U || xo10 == 32U) { // fcmpu / fcmpo
                const uint32_t crf = (insn >> 23) & 7U;
                const uint32_t shift = (7U - crf) * 4U;
                const uint32_t mask = ~(0xFU << shift);
                e.movsd_xmm_cpu(0, kOffFpr + fra * 8U);
                e.movsd_xmm_cpu(1, kOffFpr + frb * 8U);
                e.ucomisd(0, 1);
                size_t jp_nan = e.jcc_rel32(0xA); // jp unordered
                size_t ja_gt  = e.jcc_rel32(0x7); // ja gt
                size_t jb_lt  = e.jcc_rel32(0x2); // jb lt
                e.mov_r32_imm32(RAX, 2U);
                size_t j_eq = e.jmp_rel32();
                e.patch32(jp_nan, static_cast<int32_t>(e.code.size() - (jp_nan + 4)));
                e.mov_r32_imm32(RAX, 1U);
                size_t j_un = e.jmp_rel32();
                e.patch32(ja_gt, static_cast<int32_t>(e.code.size() - (ja_gt + 4)));
                e.mov_r32_imm32(RAX, 4U);
                size_t j_gt = e.jmp_rel32();
                e.patch32(jb_lt, static_cast<int32_t>(e.code.size() - (jb_lt + 4)));
                e.mov_r32_imm32(RAX, 8U);
                const size_t join = e.code.size();
                e.patch32(j_eq, static_cast<int32_t>(join - (j_eq + 4)));
                e.patch32(j_un, static_cast<int32_t>(join - (j_un + 4)));
                e.patch32(j_gt, static_cast<int32_t>(join - (j_gt + 4)));
                if (shift) e.shl_r32_imm8(RAX, static_cast<uint8_t>(shift));
                e.mov_r32_cpu(RCX, kOffCr);
                e.and_r32_imm32(RCX, mask);
                e.emit8(0x09); e.modrm(3, RAX, RCX); // or ecx, eax
                e.mov_cpu_r32(kOffCr, RCX);
            } else if (xo10 == 72U) { // fmr
                e.mov_r64_cpu(RAX, kOffFpr + frb * 8U);
                e.mov_cpu_r64(kOffFpr + frd * 8U, RAX);
            } else if (xo10 == 40U) { // fneg
                e.mov_r64_cpu(RAX, kOffFpr + frb * 8U);
                e.mov_r64_imm64(RDX, 0x8000000000000000ULL);
                e.xor_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffFpr + frd * 8U, RAX);
            } else if (xo10 == 264U) { // fabs
                e.mov_r64_cpu(RAX, kOffFpr + frb * 8U);
                e.mov_r64_imm64(RDX, 0x7FFFFFFFFFFFFFFFULL);
                e.and_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffFpr + frd * 8U, RAX);
            } else if (xo10 == 12U) { // frsp
                e.movsd_xmm_cpu(0, kOffFpr + frb * 8U);
                e.cvtsd2ss(0, 0);
                e.cvtss2sd(0, 0);
                e.movsd_cpu_xmm(kOffFpr + frd * 8U, 0);
            } else if ((insn & 0x20U) == 0U && (xo5 == 18U || xo5 == 20U || xo5 == 21U || xo5 == 25U ||
                       xo5 == 28U || xo5 == 29U || xo5 == 30U || xo5 == 31U)) {
                e.movsd_xmm_cpu(0, kOffFpr + fra * 8U);
                if (xo5 == 25U) {
                    e.movsd_xmm_cpu(1, kOffFpr + frc * 8U);
                    e.mulsd(0, 1);
                } else if (xo5 == 28U || xo5 == 29U || xo5 == 30U || xo5 == 31U) {
                    e.movsd_xmm_cpu(1, kOffFpr + frb * 8U);
                    e.movsd_xmm_cpu(2, kOffFpr + frc * 8U);
                    e.mulsd(0, 2);
                    if (xo5 == 28U || xo5 == 30U) e.subsd(0, 1);
                    else e.addsd(0, 1);
                    if (xo5 == 30U || xo5 == 31U) {
                        e.movq_r64_xmm(RAX, 0);
                        e.mov_r64_imm64(RDX, 0x8000000000000000ULL);
                        e.xor_r64_r64(RAX, RDX);
                        e.movq_xmm_r64(0, RAX);
                    }
                } else {
                    e.movsd_xmm_cpu(1, kOffFpr + frb * 8U);
                    if (xo5 == 18U) e.divsd(0, 1);
                    else if (xo5 == 20U) e.subsd(0, 1);
                    else e.addsd(0, 1);
                }
                e.movsd_cpu_xmm(kOffFpr + frd * 8U, 0);
            } else {
                ok = false;
            }
            break;
        }
        case 31: {
            const uint32_t xo = (insn >> 1) & 0x3FFU;
            switch (xo) {
            case 0: { // cmp
                uint32_t crf = (insn >> 23) & 7U;
                bool l = (insn & (1U << 21)) != 0;
                if (l) {
                    e.mov_r64_gpr(RAX, ra);
                    e.mov_r64_gpr(RDX, rb);
                    e.cmp_r64_r64(RAX, RDX);
                } else {
                    e.mov_r32_gpr(RAX, ra);
                    e.mov_r32_gpr(RDX, rb);
                    e.cmp_r32_r32(RAX, RDX);
                }
                e.emit_set_crf_signed(crf);
                break;
            }
            case 32: { // cmpl
                uint32_t crf = (insn >> 23) & 7U;
                bool l = (insn & (1U << 21)) != 0;
                if (l) {
                    e.mov_r64_gpr(RAX, ra);
                    e.mov_r64_gpr(RDX, rb);
                    e.cmp_r64_r64(RAX, RDX);
                } else {
                    e.mov_r32_gpr(RAX, ra);
                    e.mov_r32_gpr(RDX, rb);
                    e.cmp_r32_r32(RAX, RDX);
                }
                e.emit_set_crf_unsigned(crf);
                break;
            }
            case 266: { // add
                e.mov_r64_gpr(RAX, ra);
                e.mov_r64_gpr(RDX, rb);
                e.add_r64_r64(RAX, RDX);
                e.mov_gpr_r64(rd, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 8: { // subfc
                e.mov_r64_gpr(RAX, rb);
                e.mov_r64_gpr(RDX, ra);
                e.sub_r64_r64(RAX, RDX);
                e.setcc(0x3, RCX); // setae (b >= a)
                e.mov_gpr_r64(rd, RAX);
                e.mov_r64_cpu(RDX, kOffXer);
                e.mov_r64_imm64(R8, ~(1ULL << 29));
                e.and_r64_r64(RDX, R8);
                e.movzx_r32_r8(RCX, RCX);
                e.shl_r32_imm8(RCX, 29);
                e.or_r64_r64(RDX, RCX);
                e.mov_cpu_r64(kOffXer, RDX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 136: case 138: { // subfe / adde
                e.mov_r64_gpr(RAX, rb);
                e.mov_r64_gpr(RDX, ra);
                if (xo == 136U) e.not_r64(RDX);
                e.mov_r64_cpu(RCX, kOffXer);
                e.bt_r64_imm8(RCX, 29);
                e.adc_r64_r64(RAX, RDX);
                e.setcc(0x2, R8); // setb (carry)
                e.mov_gpr_r64(rd, RAX);
                e.mov_r64_imm64(RDX, ~(1ULL << 29));
                e.and_r64_r64(RCX, RDX);
                e.movzx_r32_r8(R8, R8);
                e.shl_r32_imm8(R8, 29);
                e.or_r64_r64(RCX, R8);
                e.mov_cpu_r64(kOffXer, RCX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 19: { // mfcr / mfocrf
                e.mov_r32_cpu(RAX, kOffCr);
                if ((insn & (1U << 20)) != 0U) {
                    const uint32_t fxm = (insn >> 12) & 0xFFU;
                    uint32_t mask = 0U;
                    for (uint32_t i = 0; i < 8U; ++i) {
                        if ((fxm >> i) & 1U) mask |= (0xFU << (i * 4U));
                    }
                    e.and_r32_imm32(RAX, mask);
                }
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 40: { // subf rD, rA, rB
                e.mov_r64_gpr(RAX, rb);
                e.mov_r64_gpr(RDX, ra);
                e.sub_r64_r64(RAX, RDX);
                e.mov_gpr_r64(rd, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 235: { // mullw
                e.mov_r32_gpr(RAX, ra);
                e.movsxd_r64_r32(RAX, RAX);
                e.mov_r32_gpr(RDX, rb);
                e.movsxd_r64_r32(RDX, RDX);
                e.imul_r64_r64(RAX, RDX);
                e.mov_gpr_r64(rd, RAX);
                if (insn & 1U) {
                    e.movsxd_r64_r32(RAX, RAX);
                    e.emit_update_cr0_from_rax();
                }
                break;
            }
            case 28: { // and
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.and_r64_r64(RAX, RDX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 444: { // or
                e.mov_r64_gpr(RAX, rd);
                if (rd != rb) {
                    e.mov_r64_gpr(RDX, rb);
                    e.or_r64_r64(RAX, RDX);
                }
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 316: { // xor
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.xor_r64_r64(RAX, RDX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 476: { // nand
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.and_r64_r64(RAX, RDX);
                e.not_r64(RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 124: { // nor
                e.mov_r64_gpr(RAX, rd);
                if (rd != rb) {
                    e.mov_r64_gpr(RDX, rb);
                    e.or_r64_r64(RAX, RDX);
                }
                e.not_r64(RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 60: { // andc
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.not_r64(RDX);
                e.and_r64_r64(RAX, RDX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 412: { // orc
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.not_r64(RDX);
                e.or_r64_r64(RAX, RDX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 104: { // neg
                e.mov_r64_gpr(RAX, ra);
                e.neg_r64(RAX);
                e.mov_gpr_r64(rd, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 284: { // eqv
                e.mov_r64_gpr(RAX, rd);
                e.mov_r64_gpr(RDX, rb);
                e.xor_r64_r64(RAX, RDX);
                e.not_r64(RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 954: { // extsb
                e.mov_r64_gpr(RAX, rd);
                e.movsx_r64_r8(RAX, RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 922: { // extsh
                e.mov_r64_gpr(RAX, rd);
                e.movsx_r64_r16(RAX, RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 986: { // extsw
                e.mov_r32_gpr(RAX, rd);
                e.movsxd_r64_r32(RAX, RAX);
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 24: { // slw (if sh >= 32 -> 0)
                e.mov_r32_gpr(RCX, rb);
                e.and_r32_imm32(RCX, 0x3FU);
                e.mov_r32_gpr(RAX, rd);
                e.shl_r32_cl(RAX);
                e.cmp_r32_imm32(RCX, 32U);
                size_t j_ok = e.jcc_rel32(0x2); // jb
                e.mov_r32_imm32(RAX, 0U);
                e.patch32(j_ok, static_cast<int32_t>(e.code.size() - (j_ok + 4)));
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 536: { // srw
                e.mov_r32_gpr(RCX, rb);
                e.and_r32_imm32(RCX, 0x3FU);
                e.mov_r32_gpr(RAX, rd);
                e.shr_r32_cl(RAX);
                e.cmp_r32_imm32(RCX, 32U);
                size_t j_ok = e.jcc_rel32(0x2); // jb
                e.mov_r32_imm32(RAX, 0U);
                e.patch32(j_ok, static_cast<int32_t>(e.code.size() - (j_ok + 4)));
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 824: { // srawi
                const uint32_t sh = rb;
                e.mov_r32_gpr(RAX, rd);
                if (sh == 0U) {
                    e.mov_r64_cpu(RDX, kOffXer);
                    e.mov_r64_imm64(R8, ~(1ULL << 29));
                    e.and_r64_r64(RDX, R8);
                    e.mov_cpu_r64(kOffXer, RDX);
                    e.movsxd_r64_r32(RAX, RAX);
                } else {
                    e.mov_r32_r32(RCX, RAX);
                    e.sar_r32_imm8(RAX, static_cast<uint8_t>(sh));
                    e.movsxd_r64_r32(RAX, RAX);
                    e.test_r32_r32(RCX, RCX);
                    e.setcc(0x8, R8); // sets r8b
                    e.test_r32_imm32(RCX, (1U << sh) - 1U);
                    e.setcc(0x5, R9); // setnz r9b
                    e.and_r32_r32(R8, R9);
                    e.movzx_r32_r8(R8, R8);
                    e.shl_r32_imm8(R8, 29);
                    e.mov_r64_cpu(RDX, kOffXer);
                    e.mov_r64_imm64(R9, ~(1ULL << 29));
                    e.and_r64_r64(RDX, R9);
                    e.or_r64_r64(RDX, R8);
                    e.mov_cpu_r64(kOffXer, RDX);
                }
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 26: { // cntlzw
                e.mov_r32_gpr(RDX, rd);
                e.bsr_r32_r32(RAX, RDX);
                size_t j_nz = e.jcc_rel32(0x5); // jnz
                e.mov_r32_imm32(RAX, 32U);
                size_t j_done = e.jmp_rel32();
                e.patch32(j_nz, static_cast<int32_t>(e.code.size() - (j_nz + 4)));
                e.xor_r32_imm32(RAX, 31U);
                e.patch32(j_done, static_cast<int32_t>(e.code.size() - (j_done + 4)));
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 27: { // sld
                e.mov_r32_gpr(RCX, rb);
                e.and_r32_imm32(RCX, 0x7FU);
                e.mov_r64_gpr(RAX, rd);
                e.shl_r64_cl(RAX);
                e.cmp_r32_imm32(RCX, 64U);
                size_t j_ok = e.jcc_rel32(0x2); // jb
                e.mov_r32_imm32(RAX, 0U);
                e.patch32(j_ok, static_cast<int32_t>(e.code.size() - (j_ok + 4)));
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 539: { // srd
                e.mov_r32_gpr(RCX, rb);
                e.and_r32_imm32(RCX, 0x7FU);
                e.mov_r64_gpr(RAX, rd);
                e.shr_r64_cl(RAX);
                e.cmp_r32_imm32(RCX, 64U);
                size_t j_ok = e.jcc_rel32(0x2); // jb
                e.mov_r32_imm32(RAX, 0U);
                e.patch32(j_ok, static_cast<int32_t>(e.code.size() - (j_ok + 4)));
                e.mov_gpr_r64(ra, RAX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 534: { // lwbrx
                emit_addr_lookup_x(ra, rb, 0xFFCU, cur_pc, steps);
                e.mov_r32_mem(RAX, RSI, RDX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 662: { // stwbrx
                emit_addr_lookup_x(ra, rb, 0xFFCU, cur_pc, steps, true);
                e.mov_r32_gpr(RAX, rd);
                e.mov_mem_r32(RSI, RDX, RAX);
                break;
            }
            case 790: { // lhbrx
                emit_addr_lookup_x(ra, rb, 0xFFEU, cur_pc, steps);
                e.mov_r16z_mem(RAX, RSI, RDX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 918: { // sthbrx
                emit_addr_lookup_x(ra, rb, 0xFFEU, cur_pc, steps);
                e.mov_r32_gpr(RAX, rd);
                e.mov_mem_r16(RSI, RDX, RAX);
                break;
            }
            case 6: case 38: { // lvsl / lvsr
                if (ra == 0) {
                    e.mov_r32_gpr(RAX, rb);
                } else {
                    e.mov_r32_gpr(RAX, ra);
                    e.mov_r32_gpr(RDX, rb);
                    e.add_r64_r64(RAX, RDX);
                }
                e.and_r32_imm32(RAX, 15U);
                if (xo == 38U) {
                    e.mov_r32_imm32(RDX, 16U);
                    e.sub_r64_r64(RDX, RAX);
                    e.mov_r32_r32(RAX, RDX);
                }
                e.mov_r64_imm64(RDX, 0x0101010101010101ULL);
                e.imul_r64_r64(RAX, RDX);
                e.mov_r64_imm64(RDX, 0x0706050403020100ULL);
                e.add_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + rd * 16U, RAX);
                e.mov_r64_imm64(RDX, 0x0808080808080808ULL);
                e.add_r64_r64(RAX, RDX);
                e.mov_cpu_r64(kOffVr + rd * 16U + 8U, RAX);
                break;
            }
            case 103: case 359: { // lvx / lvxl
                emit_addr_lookup_x_aligned(ra, rb, ~15U, 0xFF0U, cur_pc, steps);
                e.movdqu_xmm_mem(0, RSI, RDX);
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
                break;
            }
            case 519: case 551: { // lvlx / lvrx
                if (!has_ssse3_) { ok = false; break; }
                if (ra == 0) {
                    e.mov_r32_gpr(RCX, rb);
                } else {
                    e.mov_r32_gpr(RCX, ra);
                    e.mov_r32_gpr(RAX, rb);
                    e.add_r64_r64(RCX, RAX);
                }
                e.mov_r32_r32(R8, RCX);
                e.and_r32_imm32(R8, 15U);
                e.shl_r32_imm8(R8, 4);
                e.and_r32_imm32(RCX, ~15U);
                e.mov_r32_r32(RDX, RCX);
                e.and_r32_imm32(RDX, 0xFFFU);
                e.mov_r32_r32(RAX, RCX);
                e.shr_r32_imm8(RAX, 12);
                e.mov_r64_pagetable(RSI, RAX);
                e.test_r64_r64(RSI, RSI);
                bailouts.push_back({e.jcc_rel32(0x4), cur_pc, steps});
                e.movdqu_xmm_mem(0, RSI, RDX);
                e.pshufb_xmm_mem_idx_disp(0, R11, R8, static_cast<int32_t>(xo == 551U ? offsetof(SimdConsts, lvrx) : offsetof(SimdConsts, lvlx)));
                e.movdqu_cpu_xmm(kOffVr + rd * 16U, 0);
                break;
            }
            case 119: { // lbzux
                emit_addr_lookup_x(ra, rb, 0xFFFU, cur_pc, steps);
                e.mov_r8z_mem(RAX, RSI, RDX);
                e.mov_gpr_r64(rd, RAX);
                if (ra != 0 && ra != rd) e.mov_gpr_r64(ra, RCX);
                break;
            }
            case 792: { // sraw rA, rS, rB
                e.mov_r32_gpr(RCX, rb);
                e.and_r32_imm32(RCX, 0x3FU);
                e.mov_r32_gpr(RAX, rd);
                e.cmp_r32_imm32(RCX, 32U);
                const size_t j_ge32 = e.jcc_rel32(0x3); // jae >=32
                // sh < 32
                e.mov_r32_r32(RDX, RAX);
                e.sar_r32_cl(RAX);
                e.movsxd_r64_r32(RAX, RAX);
                e.mov_r32_imm32(R8, 1U);
                e.shl_r32_cl(R8);
                e.add_r32_imm32(R8, -1);
                e.and_r32_r32(R8, RDX); // lost bits != 0
                e.test_r32_r32(RDX, RDX);
                e.setcc(0x8, R9);  // sets r9b (s < 0)
                e.test_r32_r32(R8, R8);
                e.setcc(0x5, R10); // setnz r10b (lost != 0)
                e.and_r32_r32(R9, R10);
                const size_t j_done = e.jmp_rel32();
                e.patch32(j_ge32, static_cast<int32_t>(e.code.size() - (j_ge32 + 4)));
                // sh >= 32
                e.mov_r32_r32(RDX, RAX);
                e.sar_r32_imm8(RAX, 31);
                e.movsxd_r64_r32(RAX, RAX);
                e.test_r32_r32(RDX, RDX);
                e.setcc(0x8, R9); // sets r9b (s < 0; if s < 0 then s != 0 too)
                e.patch32(j_done, static_cast<int32_t>(e.code.size() - (j_done + 4)));
                e.mov_gpr_r64(ra, RAX);
                e.mov_r64_cpu(RDX, kOffXer);
                e.mov_r64_imm64(R8, ~(1ULL << 29));
                e.and_r64_r64(RDX, R8);
                e.movzx_r32_r8(R9, R9);
                e.and_r32_imm32(R9, 1U);
                e.shl_r32_imm8(R9, 29);
                e.or_r64_r64(RDX, R9);
                e.mov_cpu_r64(kOffXer, RDX);
                if (insn & 1U) e.emit_update_cr0_from_rax();
                break;
            }
            case 231: case 487: { // stvx / stvxl
                emit_addr_lookup_x_aligned(ra, rb, ~15U, 0xFF0U, cur_pc, steps);
                e.movdqu_xmm_cpu(0, kOffVr + rd * 16U);
                e.movdqu_mem_xmm(RSI, RDX, 0);
                break;
            }
            case 199: { // stvewx
                emit_addr_lookup_x_aligned(ra, rb, ~3U, 0xFFCU, cur_pc, steps);
                e.mov_r32_r32(R8, RCX);
                e.and_r32_imm32(R8, 12U);
                e.mov_r32_cpu_idx(RAX, R8, kOffVr + rd * 16U);
                e.mov_mem_r32(RSI, RDX, RAX);
                break;
            }
            case 54: case 86: case 246: case 278: case 598: case 854: case 982: {
                // dcbst / dcbf / dcbtst / dcbt / sync / eieio / icbi (safe no-op)
                break;
            }
            case 1014: { // dcbz / dcbz128 (zero 128-byte aligned line)
                emit_addr_lookup_x_aligned(ra, rb, ~127U, 0xF80U, cur_pc, steps);
                e.pxor_xmm(0, 0);
                for (int32_t off = 0; off < 128; off += 16) {
                    e.movdqu_mem_off_xmm(RSI, RDX, off, 0);
                }
                break;
            }
            case 23: { // lwzx
                emit_addr_lookup_x(ra, rb, 0xFFCU, cur_pc, steps);
                e.mov_r32_mem(RAX, RSI, RDX);
                e.bswap32(RAX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 87: { // lbzx
                emit_addr_lookup_x(ra, rb, 0xFFFU, cur_pc, steps);
                e.mov_r8z_mem(RAX, RSI, RDX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 279: case 343: { // lhzx / lhax
                emit_addr_lookup_x(ra, rb, 0xFFEU, cur_pc, steps);
                e.mov_r16z_mem(RAX, RSI, RDX);
                e.ror16(RAX);
                if (xo == 343) e.movsx_r64_r16(RAX, RAX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 151: { // stwx
                emit_addr_lookup_x(ra, rb, 0xFFCU, cur_pc, steps, true);
                e.mov_r32_gpr(RAX, rd);
                e.bswap32(RAX);
                e.mov_mem_r32(RSI, RDX, RAX);
                break;
            }
            case 215: { // stbx
                emit_addr_lookup_x(ra, rb, 0xFFFU, cur_pc, steps);
                e.mov_r32_gpr(RAX, rd);
                e.mov_mem_r8(RSI, RDX, RAX);
                break;
            }
            case 407: { // sthx
                emit_addr_lookup_x(ra, rb, 0xFFEU, cur_pc, steps);
                e.mov_r32_gpr(RAX, rd);
                e.ror16(RAX);
                e.mov_mem_r16(RSI, RDX, RAX);
                break;
            }
            case 21: { // ldx
                emit_addr_lookup_x(ra, rb, 0xFF8U, cur_pc, steps);
                e.mov_r64_mem(RAX, RSI, RDX);
                e.bswap64(RAX);
                e.mov_gpr_r64(rd, RAX);
                break;
            }
            case 149: { // stdx
                emit_addr_lookup_x(ra, rb, 0xFF8U, cur_pc, steps);
                e.mov_r64_gpr(RAX, rd);
                e.bswap64(RAX);
                e.mov_mem_r64(RSI, RDX, RAX);
                break;
            }
            case 339: { // mfspr
                uint32_t spr = ((insn >> 16) & 0x1FU) | (((insn >> 11) & 0x1FU) << 5);
                if (spr == 8U) { e.mov_r64_cpu(RAX, kOffLr); e.mov_gpr_r64(rd, RAX); }
                else if (spr == 9U) { e.mov_r64_cpu(RAX, kOffCtr); e.mov_gpr_r64(rd, RAX); }
                else if (spr == 1U) { e.mov_r64_cpu(RAX, kOffXer); e.mov_gpr_r64(rd, RAX); }
                else ok = false;
                break;
            }
            case 467: { // mtspr
                uint32_t spr = ((insn >> 16) & 0x1FU) | (((insn >> 11) & 0x1FU) << 5);
                if (spr == 8U) { e.mov_r64_gpr(RAX, rd); e.mov_cpu_r64(kOffLr, RAX); }
                else if (spr == 9U) { e.mov_r64_gpr(RAX, rd); e.mov_cpu_r64(kOffCtr, RAX); }
                else if (spr == 1U) { e.mov_r64_gpr(RAX, rd); e.mov_cpu_r64(kOffXer, RAX); }
                else ok = false;
                break;
            }
            default:
                ok = false;
                break;
            }
            break;
        }
        case 18: { // b / bl
            int32_t li = static_cast<int32_t>(insn & 0x03FFFFFCU);
            if (li & 0x02000000) li |= ~0x03FFFFFF;
            const bool aa = (insn & 2U) != 0U;
            const bool lk = (insn & 1U) != 0U;
            const uint32_t target = aa ? static_cast<uint32_t>(li) : static_cast<uint32_t>(static_cast<int32_t>(cur_pc) + li);
            if (lk) {
                e.mov_r64_imm64(RAX, cur_pc + 4U);
                e.mov_cpu_r64(kOffLr, RAX);
            }
            ++steps;
            emit_exit_imm(target, steps);
            ended_with_branch = true;
            break;
        }
        case 16: { // bc
            uint32_t bo = rd;
            uint32_t bi = ra;
            int32_t bd = static_cast<int16_t>(insn & 0xFFFCU);
            const bool aa = (insn & 2U) != 0U;
            const bool lk = (insn & 1U) != 0U;
            const uint32_t target = aa ? static_cast<uint32_t>(bd) : static_cast<uint32_t>(static_cast<int32_t>(cur_pc) + bd);
            if (lk) {
                e.mov_r64_imm64(RAX, cur_pc + 4U);
                e.mov_cpu_r64(kOffLr, RAX);
            }
            const bool check_ctr = (bo & 4U) == 0U;
            const bool check_cr = (bo & 16U) == 0U;
            if (!check_ctr && !check_cr) {
                ++steps;
                emit_exit_imm(target, steps);
                ended_with_branch = true;
                break;
            }
            ++steps;
            std::vector<size_t> false_jmps;
            if (check_ctr) {
                e.mov_r64_cpu(RAX, kOffCtr);
                e.add_r64_imm32(RAX, -1);
                e.mov_cpu_r64(kOffCtr, RAX);
                e.test_r32_r32(RAX, RAX);
                if (bo & 2U) { // branch if ctr == 0
                    false_jmps.push_back(e.jcc_rel32(0x5)); // jne -> not taken
                } else {        // branch if ctr != 0
                    false_jmps.push_back(e.jcc_rel32(0x4)); // je -> not taken
                }
            }
            if (check_cr) {
                e.mov_r32_cpu(RCX, kOffCr);
                const uint32_t bit = 1U << (31U - bi);
                e.test_r32_imm32(RCX, bit);
                if (bo & 8U) { // branch if CR bit == 1
                    false_jmps.push_back(e.jcc_rel32(0x4)); // jz -> not taken
                } else {       // branch if CR bit == 0
                    false_jmps.push_back(e.jcc_rel32(0x5)); // jnz -> not taken
                }
            }
            emit_exit_imm(target, steps);
            for (size_t jp : false_jmps) {
                e.patch32(jp, static_cast<int32_t>(e.code.size() - (jp + 4)));
            }
            emit_exit_imm(cur_pc + 4U, steps);
            ended_with_branch = true;
            break;
        }
        case 19: {
            const uint32_t xo = (insn >> 1) & 0x3FFU;
            if (xo == 16U || xo == 528U) { // bclr / bcctr
                const uint32_t bo = rd;
                const uint32_t bi = ra;
                const bool lk = (insn & 1U) != 0U;
                const bool check_ctr = (xo == 16U) && ((bo & 4U) == 0U);
                const bool check_cr = (bo & 16U) == 0U;
                if (xo == 16U) {
                    e.mov_r32_cpu(RDX, kOffLr);
                } else {
                    e.mov_r32_cpu(RDX, kOffCtr);
                }
                e.and_r32_imm32(RDX, ~3U);
                if (lk) {
                    e.mov_r64_imm64(RAX, cur_pc + 4U);
                    e.mov_cpu_r64(kOffLr, RAX);
                }
                ++steps;
                std::vector<size_t> false_jmps;
                if (check_ctr) {
                    e.mov_r64_cpu(RAX, kOffCtr);
                    e.add_r64_imm32(RAX, -1);
                    e.mov_cpu_r64(kOffCtr, RAX);
                    e.test_r32_r32(RAX, RAX);
                    false_jmps.push_back(e.jcc_rel32((bo & 2U) ? 0x5 : 0x4));
                }
                if (check_cr) {
                    e.mov_r32_cpu(RCX, kOffCr);
                    e.test_r32_imm32(RCX, 1U << (31U - bi));
                    false_jmps.push_back(e.jcc_rel32((bo & 8U) ? 0x4 : 0x5));
                }
                // RAX = (uint64_t(steps) << 32) | edx
                e.mov_r64_imm64(RAX, static_cast<uint64_t>(steps) << 32);
                e.or_r64_r64(RAX, RDX);
                epilogue_jmps.push_back(e.jmp_rel32());
                if (!false_jmps.empty()) {
                    for (size_t jp : false_jmps) {
                        e.patch32(jp, static_cast<int32_t>(e.code.size() - (jp + 4)));
                    }
                    emit_exit_imm(cur_pc + 4U, steps);
                }
                ended_with_branch = true;
            } else if (xo == 150U) { // isync (safe no-op)
            } else if (xo == 0U) { // mcrf
                const uint32_t src_shift = 28U - (ra >> 2) * 4U;
                const uint32_t dst_shift = 28U - (rd >> 2) * 4U;
                e.mov_r32_cpu(RAX, kOffCr);
                e.mov_r32_r32(RCX, RAX);
                if (src_shift) e.shr_r32_imm8(RAX, static_cast<uint8_t>(src_shift));
                e.and_r32_imm32(RAX, 0xFU);
                if (dst_shift) e.shl_r32_imm8(RAX, static_cast<uint8_t>(dst_shift));
                e.and_r32_imm32(RCX, ~(0xFU << dst_shift));
                e.emit8(0x09); e.modrm(3, RAX, RCX);
                e.mov_cpu_r32(kOffCr, RCX);
            } else if (xo == 33U || xo == 129U || xo == 193U || xo == 225U ||
                       xo == 257U || xo == 289U || xo == 417U || xo == 449U) {
                // crnor/crandc/crxor/crnand/crand/creqv/crorc/cror
                e.mov_r32_cpu(RCX, kOffCr);
                e.mov_r32_r32(RAX, RCX);
                if (31U - ra) e.shr_r32_imm8(RAX, static_cast<uint8_t>(31U - ra));
                e.and_r32_imm32(RAX, 1U);
                e.mov_r32_r32(RDX, RCX);
                if (31U - rb) e.shr_r32_imm8(RDX, static_cast<uint8_t>(31U - rb));
                e.and_r32_imm32(RDX, 1U);
                if (xo == 33U) { // ~(a | b)
                    e.emit8(0x09); e.modrm(3, RDX, RAX); e.xor_r32_imm32(RAX, 1U);
                } else if (xo == 129U) { // a & ~b
                    e.xor_r32_imm32(RDX, 1U); e.and_r32_r32(RAX, RDX);
                } else if (xo == 193U) { // a ^ b
                    e.emit8(0x31); e.modrm(3, RDX, RAX);
                } else if (xo == 225U) { // ~(a & b)
                    e.and_r32_r32(RAX, RDX); e.xor_r32_imm32(RAX, 1U);
                } else if (xo == 257U) { // a & b
                    e.and_r32_r32(RAX, RDX);
                } else if (xo == 289U) { // ~(a ^ b)
                    e.emit8(0x31); e.modrm(3, RDX, RAX); e.xor_r32_imm32(RAX, 1U);
                } else if (xo == 417U) { // a | ~b
                    e.xor_r32_imm32(RDX, 1U); e.emit8(0x09); e.modrm(3, RDX, RAX);
                } else { // 449: a | b
                    e.emit8(0x09); e.modrm(3, RDX, RAX);
                }
                const uint32_t dshift = 31U - rd;
                e.and_r32_imm32(RCX, ~(1U << dshift));
                if (dshift) e.shl_r32_imm8(RAX, static_cast<uint8_t>(dshift));
                e.emit8(0x09); e.modrm(3, RAX, RCX);
                e.mov_cpu_r32(kOffCr, RCX);
            } else {
                ok = false;
            }
            break;
        }
        default:
            ok = false;
            break;
        }

        if (!ok) break;
        if (ended_with_branch) break;
        ++steps;
        cur_pc += 4U;
    }

    if (steps == 0U) return nullptr;

    if (!ended_with_branch) {
        emit_exit_imm(cur_pc, steps);
    }

    for (const auto& bp : bailouts) {
        e.patch32(bp.jcc_pos, static_cast<int32_t>(e.code.size() - (bp.jcc_pos + 4)));
        const uint64_t ret = (static_cast<uint64_t>(bp.steps) << 32) | bp.pc;
        e.mov_r64_imm64(RAX, ret);
        epilogue_jmps.push_back(e.jmp_rel32());
    }

    const size_t epilogue_off = e.code.size();
    for (size_t jp : epilogue_jmps) {
        e.patch32(jp, static_cast<int32_t>(epilogue_off - (jp + 4)));
    }
    e.pop(R13);
    e.pop(R12);
    e.pop(RSI);
    e.ret();

    uint8_t* dst = alloc_code_mem(e.code.size());
    if (!dst) return nullptr;
    std::memcpy(dst, e.code.data(), e.code.size());
#ifdef _WIN32
    FlushInstructionCache(GetCurrentProcess(), dst, e.code.size());
#endif
    return reinterpret_cast<JitBlockFn>(dst);
}

} // namespace x360
