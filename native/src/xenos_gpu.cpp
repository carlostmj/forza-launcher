#include "xenos_gpu.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

namespace x360 {

namespace {

inline uint32_t resolve_gpu_phys(const GuestMemory& mem, uint32_t phys) noexcept {
    if (phys == 0U) return 0U;
    if (mem.is_mapped(phys)) return phys;
    const uint32_t p = phys & 0x1FFFFFFFU;
    if (mem.is_mapped(p)) return p;
    const uint32_t aliases[] = {
        p | 0x40000000U,
        p | 0x80000000U,
        p | 0xA0000000U,
        p | 0xC0000000U
    };
    for (uint32_t a : aliases) {
        if (mem.is_mapped(a)) return a;
    }
    return 0U;
}

inline uint32_t bswap32(uint32_t v) noexcept {
    return ((v & 0x000000FFU) << 24) |
           ((v & 0x0000FF00U) << 8) |
           ((v & 0x00FF0000U) >> 8) |
           ((v & 0xFF000000U) >> 24);
}

inline float bits_to_float(uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(float));
    return f;
}

inline float half_to_float(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000U)) << 16;
    const uint32_t exp = (h >> 10) & 0x1FU;
    const uint32_t mant = h & 0x3FFU;
    if (exp == 0U) {
        if (mant == 0U) return bits_to_float(sign);
        float m = static_cast<float>(mant) / 1024.0f;
        float v = std::ldexp(m, -14);
        return sign ? -v : v;
    }
    if (exp == 31U) {
        return bits_to_float(sign | 0x7F800000U | (mant << 13));
    }
    return bits_to_float(sign | ((exp + 112U) << 23) | (mant << 13));
}

inline uint32_t xenos_tiled_offset_32bpp(uint32_t x, uint32_t y, uint32_t pitch_aligned) noexcept {
    const uint32_t macro = ((y >> 5) * (pitch_aligned >> 5)) + (x >> 5);
    const uint32_t micro = (((y & 7) << 2) + ((x & 7) >> 1)) << 3;
    const uint32_t offset = (macro << 12) +
                            (((y >> 3) & 3) << 10) +
                            (((x >> 3) & 3) << 8) +
                            micro +
                            ((x & 1) << 2);
    const uint32_t bank = ((x >> 3) ^ (y >> 4)) & 1;
    return (offset & ~0x100U) | (bank << 8);
}

inline uint32_t xenos_tiled_offset_blocks(uint32_t bx, uint32_t by, uint32_t pitch_blocks, uint32_t bytes_per_block) noexcept {
    // Simplified Xenos 2D tiling for DXT blocks (8 or 16 bytes per 4x4 block)
    const uint32_t macro_x = bx >> 5;
    const uint32_t macro_y = by >> 5;
    const uint32_t blocks_per_row = std::max<uint32_t>(1U, pitch_blocks >> 5);
    const uint32_t macro = macro_y * blocks_per_row + macro_x;
    const uint32_t lx = bx & 31U;
    const uint32_t ly = by & 31U;
    const uint32_t tile_idx = (macro << 10) + ((ly >> 3) << 8) + ((lx >> 3) << 6) + ((ly & 7) << 3) + (lx & 7);
    return tile_idx * bytes_per_block;
}

inline void decode_xenos_pixel_to_bgra(uint32_t raw, uint32_t format, uint32_t endian, uint8_t* out_bgra) noexcept {
    uint32_t v = raw;
    if (endian == 2U) {
        v = bswap32(v);
    } else if (endian == 1U) {
        v = ((v & 0x00FF00FFU) << 8) | ((v & 0xFF00FF00U) >> 8);
    } else if (endian == 3U) {
        v = ((v & 0x0000FFFFU) << 16) | ((v & 0xFFFF0000U) >> 16);
    }

    if (format == 4U || format == 15U) {
        const uint8_t r = static_cast<uint8_t>(((v >> 20) & 0x3FFU) >> 2);
        const uint8_t g = static_cast<uint8_t>(((v >> 10) & 0x3FFU) >> 2);
        const uint8_t b = static_cast<uint8_t>((v & 0x3FFU) >> 2);
        out_bgra[0] = b;
        out_bgra[1] = g;
        out_bgra[2] = r;
        out_bgra[3] = 0xFF;
    } else {
        out_bgra[0] = static_cast<uint8_t>(v & 0xFFU);
        out_bgra[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
        out_bgra[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
        out_bgra[3] = 0xFF;
    }
}

inline void decode_rgb565(uint16_t c, float out[3]) noexcept {
    out[0] = static_cast<float>((c >> 11) & 0x1F) / 31.0f;
    out[1] = static_cast<float>((c >> 5) & 0x3F) / 63.0f;
    out[2] = static_cast<float>(c & 0x1F) / 31.0f;
}

class GpuWorkerPool {
public:
    static GpuWorkerPool& instance() {
        static GpuWorkerPool pool;
        return pool;
    }

    void parallel_for_rows(int min_y, int max_y, const std::function<void(int, int)>& fn) {
        const int rows = max_y - min_y + 1;
        if (workers_.empty() || rows < 64) {
            fn(min_y, max_y);
            return;
        }
        const int ntotal = static_cast<int>(workers_.size()) + 1;
        const int chunk = (rows + ntotal - 1) / ntotal;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            task_fn_ = &fn;
            min_y_ = min_y;
            max_y_ = max_y;
            chunk_ = chunk;
            active_workers_ = static_cast<int>(workers_.size());
            ++generation_;
        }
        cv_start_.notify_all();
        const int main_end = std::min(max_y, min_y + chunk - 1);
        fn(min_y, main_end);
        std::unique_lock<std::mutex> lk(mtx_);
        cv_done_.wait(lk, [&]() { return active_workers_ == 0; });
    }

private:
    GpuWorkerPool() {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned n = (hw > 1U) ? std::min(hw - 1U, 7U) : 0U;
        for (unsigned i = 0; i < n; ++i) {
            workers_.emplace_back([this, idx = static_cast<int>(i) + 1]() {
                uint64_t seen_gen = 0;
                for (;;) {
                    std::unique_lock<std::mutex> lk(mtx_);
                    cv_start_.wait(lk, [&]() { return stop_ || generation_ != seen_gen; });
                    if (stop_) return;
                    seen_gen = generation_;
                    const auto* fn = task_fn_;
                    const int yb = min_y_ + idx * chunk_;
                    const int ye = std::min(max_y_, yb + chunk_ - 1);
                    lk.unlock();
                    if (yb <= ye && fn) {
                        (*fn)(yb, ye);
                    }
                    lk.lock();
                    if (--active_workers_ == 0) {
                        cv_done_.notify_one();
                    }
                }
            });
        }
    }

    ~GpuWorkerPool() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_start_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mtx_;
    std::condition_variable cv_start_;
    std::condition_variable cv_done_;
    const std::function<void(int, int)>* task_fn_ = nullptr;
    int min_y_ = 0;
    int max_y_ = -1;
    int chunk_ = 0;
    int active_workers_ = 0;
    uint64_t generation_ = 0;
    bool stop_ = false;
};
} // namespace

XenosGpu::XenosGpu()
    : edram_(kWidth * kHeight, 0xFF000000U),
      framebuffer_bgra_(kWidth * kHeight * 4U, 0) {
    reset();
}

void XenosGpu::reset() {
    regs_.fill(0);
    alu_consts_.fill(0);
    fetch_consts_.fill(0);
    tex_fetch_consts_.fill(0);
    bool_consts_.fill(0);
    loop_consts_.fill(0);
    vs_ucode_.clear();
    ps_ucode_.clear();
    vs_execs_.clear();
    ps_execs_.clear();
    std::fill(edram_.begin(), edram_.end(), 0xFF000000U);
    {
        std::lock_guard<std::mutex> lock(fb_mutex_);
        std::fill(framebuffer_bgra_.begin(), framebuffer_bgra_.end(), static_cast<uint8_t>(0));
    }
    last_copy_dest_base_ = 0;
    last_copy_dest_pitch_ = kWidth;
    last_copy_dest_height_ = kHeight;
    last_copy_dest_format_ = 6;
    last_copy_dest_linear_ = false;
    last_copy_dest_endian_ = 0;
    frame_seq_.store(0, std::memory_order_relaxed);
    draw_count_.store(0, std::memory_order_relaxed);
    resolve_count_.store(0, std::memory_order_relaxed);
    has_resolved_frame_ = false;
}

void XenosGpu::decode_shader_execs(const std::vector<uint32_t>& ucode, std::vector<ShaderExec>& execs) {
    execs.clear();
    const uint32_t max_cf_slots = static_cast<uint32_t>(ucode.size() / 3U);
    for (uint32_t cf_slot = 0; cf_slot < max_cf_slots; ++cf_slot) {
        const uint32_t w0 = ucode[cf_slot * 3U];
        const uint32_t w1 = ucode[cf_slot * 3U + 1U];
        const uint32_t w2 = ucode[cf_slot * 3U + 2U];
        const uint64_t cfs[2] = {
            static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1 & 0xFFFFU) << 32),
            static_cast<uint64_t>(w1 >> 16) | (static_cast<uint64_t>(w2) << 16)
        };
        for (const uint64_t cf : cfs) {
            const uint32_t opc = static_cast<uint32_t>((cf >> 44) & 0xFULL);
            if (opc == 1U || opc == 2U || opc == 3U || opc == 4U) {
                execs.push_back({static_cast<uint32_t>(cf & 0xFFFULL),
                                 static_cast<uint32_t>((cf >> 12) & 0x7ULL),
                                 static_cast<uint32_t>((cf >> 16) & 0xFFFULL), opc});
            }
        }
    }
}

void XenosGpu::on_reg_write(uint32_t reg, uint32_t val) {
    if (reg < kRegCount) {
        regs_[reg] = val;
    }
    if (reg >= 0x4000U && reg < 0x4800U) {
        alu_consts_[reg - 0x4000U] = val;
    } else if (reg >= 0x4800U && reg < 0x48C0U) {
        fetch_consts_[reg - 0x4800U] = val;
    } else if (reg >= 0x4900U && reg < 0x4908U) {
        bool_consts_[reg - 0x4900U] = val;
    } else if (reg >= 0x4980U && reg < 0x49A0U) {
        loop_consts_[reg - 0x4980U] = val;
    }
}

void XenosGpu::write_type0(uint32_t base_reg, bool one_reg, const uint32_t* values, uint32_t count, const GuestMemory& /*mem*/) {
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t reg = one_reg ? base_reg : (base_reg + i);
        on_reg_write(reg, values[i]);
    }
    if (!one_reg && base_reg >= 0x4800U && base_reg + count <= 0x48C0U && (count % 6U) == 0U) {
        for (uint32_t off = 0; off < count; off += 6U) {
            if ((values[off] & 3U) != 3U) {
                for (uint32_t k = 0; k < 6U; ++k) {
                    tex_fetch_consts_[(base_reg - 0x4800U) + off + k] = values[off + k];
                }
            }
        }
    }
}

void XenosGpu::execute_type3(uint8_t opcode, const uint32_t* payload, uint32_t count, GuestMemory& mem) {
    switch (opcode) {
    case 0x27: { // IM_LOAD (cnt=2: d0 = addr|type, d1 = size_dwords)
        if (count >= 2U) {
            const uint32_t shader_type = payload[0] & 0x3U;
            const uint32_t phys = payload[0] & 0x1FFFFFFCU;
            const uint32_t dwords = std::min<uint32_t>(payload[1] & 0xFFFFU, 4096U);
            const uint32_t addr = resolve_gpu_phys(mem, phys);
            auto& dst = (shader_type == 0U) ? vs_ucode_ : ps_ucode_;
            dst.clear();
            if (addr != 0U && dwords > 0U) {
                dst.resize(dwords);
                for (uint32_t i = 0; i < dwords; ++i) {
                    mem.read_be32(addr + i * 4U, dst[i]);
                }
            }
            decode_shader_execs(dst, shader_type == 0U ? vs_execs_ : ps_execs_);
        }
        break;
    }
    case 0x28: { // IM_LOAD_IMMEDIATE
        if (count >= 2U) {
            const uint32_t shader_type = payload[0] & 0x3U;
            const uint32_t dwords = std::min<uint32_t>(count - 2U, 4096U);
            auto& dst = (shader_type == 0U) ? vs_ucode_ : ps_ucode_;
            dst.assign(payload + 2U, payload + 2U + dwords);
            decode_shader_execs(dst, shader_type == 0U ? vs_execs_ : ps_execs_);
        }
        break;
    }
    case 0x2F: { // LOAD_ALU_CONSTANT (d0 = phys, d1 = offset_type, d2 = size_dwords)
        if (count >= 3U) {
            const uint32_t addr = resolve_gpu_phys(mem, payload[0] & 0x1FFFFFFCU);
            const uint32_t offset_type = payload[1];
            uint32_t index = offset_type & 0x7FFU;
            const uint32_t type = (offset_type >> 16) & 0xFFU;
            const uint32_t dwords = std::min<uint32_t>(payload[2] & 0xFFFU, 2048U);
            uint32_t base = 0;
            if (type == 0U) base = 0x4000U;
            else if (type == 1U) base = 0x4800U;
            else if (type == 2U) base = 0x4900U;
            else if (type == 3U) base = 0x4908U;
            else if (type == 4U) base = 0x2000U;
            else break;
            if (addr != 0U) {
                std::vector<uint32_t> vals(dwords);
                for (uint32_t i = 0; i < dwords; ++i) {
                    if (mem.read_be32(addr + i * 4U, vals[i])) {
                        on_reg_write(base + index + i, vals[i]);
                    }
                }
                if (type == 1U && index + dwords <= 192U && dwords >= 6U && (dwords % 6U) == 0U) {
                    for (uint32_t off = 0; off < dwords; off += 6U) {
                        if ((vals[off] & 3U) != 3U) {
                            for (uint32_t k = 0; k < 6U; ++k) {
                                tex_fetch_consts_[index + off + k] = vals[off + k];
                            }
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x2B: { // IM_LOAD_IMMEDIATE (d0 = shader_type 0=VS/1=PS, d1 = size_dwords, d2.. = ucode)
        if (count >= 2U) {
            const uint32_t shader_type = payload[0] & 0x3U;
            const uint32_t dwords = std::min<uint32_t>(count - 2U, 4096U);
            auto& dst = (shader_type == 0U) ? vs_ucode_ : ps_ucode_;
            dst.assign(payload + 2U, payload + 2U + dwords);
            decode_shader_execs(dst, shader_type == 0U ? vs_execs_ : ps_execs_);
        }
        break;
    }
    case 0x2D: { // SET_CONSTANT
        if (count >= 1U) {
            const uint32_t offset_type = payload[0];
            uint32_t index = offset_type & 0x7FFU;
            const uint32_t type = (offset_type >> 16) & 0xFFU;
            uint32_t base = 0;
            if (type == 0U) base = 0x4000U;
            else if (type == 1U) base = 0x4800U;
            else if (type == 2U) base = 0x4900U;
            else if (type == 3U) base = 0x4908U;
            else if (type == 4U) base = 0x2000U;
            else break;
            const uint32_t data_count = count - 1U;
            for (uint32_t i = 0; i < data_count; ++i) {
                on_reg_write(base + index + i, payload[1U + i]);
            }
            if (type == 1U && index + data_count <= 192U && data_count >= 6U && (data_count % 6U) == 0U) {
                for (uint32_t off = 0; off < data_count; off += 6U) {
                    if ((payload[1U + off] & 3U) != 3U) {
                        for (uint32_t k = 0; k < 6U; ++k) {
                            tex_fetch_consts_[index + off + k] = payload[1U + off + k];
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x45: { // COND_WRITE
        if (count >= 6U) {
            const uint32_t wait_info = payload[0];
            const uint32_t poll_addr = payload[1];
            const uint32_t ref = payload[2];
            const uint32_t mask = payload[3];
            const uint32_t write_addr = payload[4];
            const uint32_t write_data = payload[5];
            uint32_t val = 0;
            if ((wait_info & 0x10U) != 0U) {
                const uint32_t paddr = resolve_gpu_phys(mem, poll_addr & ~3U);
                if (paddr != 0U) mem.read_be32(paddr, val);
            } else if (poll_addr < kRegCount) {
                val = regs_[poll_addr];
            }
            const uint32_t masked = val & mask;
            bool matched = false;
            switch (wait_info & 0x7U) {
            case 0: matched = false; break;
            case 1: matched = masked < ref; break;
            case 2: matched = masked <= ref; break;
            case 3: matched = masked == ref; break;
            case 4: matched = masked != ref; break;
            case 5: matched = masked >= ref; break;
            case 6: matched = masked > ref; break;
            case 7: matched = true; break;
            }
            if (matched) {
                if ((wait_info & 0x100U) != 0U) {
                    const uint32_t waddr = resolve_gpu_phys(mem, write_addr & ~3U);
                    if (waddr != 0U) mem.write_be32(waddr, write_data);
                } else {
                    on_reg_write(write_addr, write_data);
                }
            }
        }
        break;
    }
    case 0x22: { // DRAW_INDX: d0=viz, d1=initiator, d2=index_base, d3=index_size_endian
        if (count >= 2U) {
            const uint32_t initiator = payload[1];
            const uint32_t index_base = (count >= 3U) ? payload[2] : 0U;
            const uint32_t index_size_endian = (count >= 4U) ? payload[3] : 0U;
            handle_draw(initiator, mem, index_base, index_size_endian);
        }
        break;
    }
    case 0x36: { // DRAW_INDX_2: d0=initiator
        if (count >= 1U) {
            handle_draw(payload[0], mem, 0U, 0U);
        }
        break;
    }
    default: {
        static uint64_t seen_unhandled[4]{};
        const uint8_t word = opcode >> 6;
        const uint64_t bit = 1ULL << (opcode & 63U);
        if ((seen_unhandled[word] & bit) == 0ULL) {
            seen_unhandled[word] |= bit;
            std::fprintf(stderr, "[PM4-UNHANDLED] type3 opcode=0x%02X count=%u\n", opcode, count);
        }
        break;
    }
    }
}

void XenosGpu::fetch_vertex_attr(const GuestMemory& mem, uint32_t slot, uint32_t index,
                                 uint32_t offset_words, uint32_t format, uint32_t num_format,
                                 bool is_signed, uint32_t stride_words, float out_xyzw[4]) const {
    out_xyzw[0] = out_xyzw[1] = out_xyzw[2] = 0.0f;
    out_xyzw[3] = 1.0f;
    if (slot * 2U + 1U >= fetch_consts_.size()) return;

    const uint32_t d0 = fetch_consts_[slot * 2U];
    const uint32_t d1 = fetch_consts_[slot * 2U + 1U];
    const uint32_t base_phys = (d0 & 0xFFFFFFFCU) ? (d0 & 0xFFFFFFFCU) : (d1 & 0xFFFFFFFCU);
    const uint32_t addr = resolve_gpu_phys(mem, base_phys);
    if (addr == 0U) return;

    const uint32_t endian = d1 & 0x3U;
    uint32_t default_stride = 16U;
    if (format == 6U || format == 31U || format == 36U) default_stride = 4U;
    else if (format == 32U || format == 37U) default_stride = 8U;
    else if (format == 57U) default_stride = 12U;
    const uint32_t stride = stride_words ? (stride_words * 4U) : default_stride;
    const uint32_t elem_addr = addr + index * stride + offset_words * 4U;

    auto read_w = [&](uint32_t off) -> uint32_t {
        uint32_t v = 0;
        mem.read_be32(elem_addr + off, v);
        if (endian == 0U) v = bswap32(v);
        return v;
    };

    switch (format) {
    case 6: { // FMT_8_8_8_8
        const uint32_t v = read_w(0);
        const float scale = (num_format == 0U) ? (is_signed ? 1.0f / 127.0f : 1.0f / 255.0f) : 1.0f;
        for (int i = 0; i < 4; ++i) {
            uint8_t b = static_cast<uint8_t>((v >> (i * 8)) & 0xFFU);
            out_xyzw[i] = (is_signed ? static_cast<float>(static_cast<int8_t>(b)) : static_cast<float>(b)) * scale;
        }
        break;
    }
    case 25: // FMT_16_16
    case 26: { // FMT_16_16_16_16
        const float scale = (num_format == 0U) ? (is_signed ? (1.0f / 32767.0f) : (1.0f / 65535.0f)) : 1.0f;
        const uint32_t w0 = read_w(0);
        const uint16_t a0 = static_cast<uint16_t>(w0 >> 16);
        const uint16_t a1 = static_cast<uint16_t>(w0 & 0xFFFFU);
        out_xyzw[0] = (is_signed ? static_cast<float>(static_cast<int16_t>(a0)) : static_cast<float>(a0)) * scale;
        out_xyzw[1] = (is_signed ? static_cast<float>(static_cast<int16_t>(a1)) : static_cast<float>(a1)) * scale;
        if (format == 26) {
            const uint32_t w1 = read_w(4);
            const uint16_t a2 = static_cast<uint16_t>(w1 >> 16);
            const uint16_t a3 = static_cast<uint16_t>(w1 & 0xFFFFU);
            out_xyzw[2] = (is_signed ? static_cast<float>(static_cast<int16_t>(a2)) : static_cast<float>(a2)) * scale;
            out_xyzw[3] = (is_signed ? static_cast<float>(static_cast<int16_t>(a3)) : static_cast<float>(a3)) * scale;
        }
        break;
    }
    case 31: // FMT_16_16_FLOAT
    case 32: { // FMT_16_16_16_16_FLOAT
        const uint32_t w0 = read_w(0);
        out_xyzw[0] = half_to_float(static_cast<uint16_t>(w0 >> 16));
        out_xyzw[1] = half_to_float(static_cast<uint16_t>(w0 & 0xFFFFU));
        if (format == 32) {
            const uint32_t w1 = read_w(4);
            out_xyzw[2] = half_to_float(static_cast<uint16_t>(w1 >> 16));
            out_xyzw[3] = half_to_float(static_cast<uint16_t>(w1 & 0xFFFFU));
        }
        break;
    }
    case 36: { // FMT_32_FLOAT
        out_xyzw[0] = bits_to_float(read_w(0));
        break;
    }
    case 37: { // FMT_32_32_FLOAT
        out_xyzw[0] = bits_to_float(read_w(0));
        out_xyzw[1] = bits_to_float(read_w(4));
        break;
    }
    case 57: { // FMT_32_32_32_FLOAT
        out_xyzw[0] = bits_to_float(read_w(0));
        out_xyzw[1] = bits_to_float(read_w(4));
        out_xyzw[2] = bits_to_float(read_w(8));
        break;
    }
    case 38: { // FMT_32_32_32_32_FLOAT
        for (uint32_t i = 0; i < 4U; ++i) {
            out_xyzw[i] = bits_to_float(read_w(i * 4U));
        }
        break;
    }
    default: {
        out_xyzw[0] = bits_to_float(read_w(0));
        out_xyzw[1] = bits_to_float(read_w(4));
        break;
    }
    }
}

void XenosGpu::sample_texture_2d(const GuestMemory& mem, uint32_t slot, float u, float v, float out_rgba[4], bool denorm) const {
    out_rgba[0] = out_rgba[1] = out_rgba[2] = 0.0f;
    out_rgba[3] = 1.0f;
    if (slot * 6U + 5U >= fetch_consts_.size()) return;

    const uint32_t* fc = (tex_fetch_consts_[slot * 6U + 1U] != 0U || tex_fetch_consts_[slot * 6U + 2U] != 0U)
                             ? &tex_fetch_consts_[slot * 6U]
                             : &fetch_consts_[slot * 6U];
    const bool tiled = ((fc[0] >> 31) & 1U) != 0U;
    const uint32_t pitch = ((fc[0] >> 22) & 0x1FFU) << 5;
    const uint32_t format = fc[1] & 0x3FU;
    const uint32_t endian = (fc[1] >> 6) & 0x3U;
    const uint32_t base_phys = fc[1] & 0xFFFFF000U;
    const uint32_t addr = resolve_gpu_phys(mem, base_phys);
    if (addr == 0U) return;

    const uint32_t width = (fc[2] & 0x1FFFU) + 1U;
    const uint32_t height = ((fc[2] >> 13) & 0x1FFFU) + 1U;

    auto read_texel = [&](uint32_t tx, uint32_t ty, float out[4]) {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        if (format == 2U) { // k_8
            const uint32_t eff_pitch = std::max<uint32_t>(width, pitch);
            const uint32_t off = ty * eff_pitch + tx;
            uint8_t b = 0;
            if (mem.read_bytes(addr + off, &b, 1)) {
                const float fv = static_cast<float>(b) / 255.0f;
                out[0] = out[1] = out[2] = out[3] = fv;
            }
        } else if (format == 10U) { // k_8_8
            const uint32_t eff_pitch = std::max<uint32_t>(width, pitch);
            const uint32_t off = (ty * eff_pitch + tx) * 2U;
            uint8_t b[2]{};
            if (mem.read_bytes(addr + off, b, 2)) {
                out[0] = static_cast<float>(b[0]) / 255.0f;
                out[1] = static_cast<float>(b[1]) / 255.0f;
            }
        } else if (format == 4U) { // k_5_6_5
            const uint32_t eff_pitch = std::max<uint32_t>(width, pitch);
            const uint32_t off = (ty * eff_pitch + tx) * 2U;
            uint8_t b[2]{};
            if (mem.read_bytes(addr + off, b, 2)) {
                const uint16_t v16 = (endian == 0U)
                    ? (static_cast<uint16_t>(b[0]) | (static_cast<uint16_t>(b[1]) << 8))
                    : ((static_cast<uint16_t>(b[0]) << 8) | b[1]);
                decode_rgb565(v16, out);
            }
        } else if (format == 6U || format == 14U) { // FMT_8_8_8_8
            const uint32_t eff_pitch = std::max<uint32_t>(width, pitch);
            const uint32_t off = tiled ? xenos_tiled_offset_32bpp(tx, ty, (eff_pitch + 31U) & ~31U) : ((ty * eff_pitch + tx) * 4U);
            uint32_t raw = 0;
            if (mem.read_be32(addr + off, raw)) {
                out[3] = static_cast<float>((raw >> 24) & 0xFFU) / 255.0f;
                out[0] = static_cast<float>((raw >> 16) & 0xFFU) / 255.0f;
                out[1] = static_cast<float>((raw >> 8) & 0xFFU) / 255.0f;
                out[2] = static_cast<float>(raw & 0xFFU) / 255.0f;
            }
        } else if (format == 18U || format == 19U || format == 20U) { // DXT1 / DXT3 / DXT5
            const uint32_t bx = tx >> 2;
            const uint32_t by = ty >> 2;
            const uint32_t bw = std::max<uint32_t>(1U, (std::max<uint32_t>(width, pitch) + 3U) >> 2);
            const uint32_t bpb = (format == 18U) ? 8U : 16U;
            const uint32_t off = tiled ? xenos_tiled_offset_blocks(bx, by, (bw + 31U) & ~31U, bpb) : ((by * bw + bx) * bpb);
            const uint32_t block_addr = addr + off + ((format == 18U) ? 0U : 8U);
            uint32_t w0 = 0, w1 = 0;
            if (mem.read_be32(block_addr, w0) && mem.read_be32(block_addr + 4U, w1)) {
                const uint16_t c0 = static_cast<uint16_t>(w0 & 0xFFFFU);
                const uint16_t c1 = static_cast<uint16_t>((w0 >> 16) & 0xFFFFU);
                float rgb0[3], rgb1[3];
                decode_rgb565(c0, rgb0);
                decode_rgb565(c1, rgb1);
                const uint32_t sub = ((ty & 3U) * 4U + (tx & 3U)) * 2U;
                const uint32_t code = (w1 >> sub) & 0x3U;
                if (code == 0U) {
                    for (int i = 0; i < 3; ++i) out[i] = rgb0[i];
                } else if (code == 1U) {
                    for (int i = 0; i < 3; ++i) out[i] = rgb1[i];
                } else if (c0 > c1 || format != 18U) {
                    const float f = (code == 2U) ? (2.0f / 3.0f) : (1.0f / 3.0f);
                    for (int i = 0; i < 3; ++i) out[i] = rgb0[i] * f + rgb1[i] * (1.0f - f);
                } else if (code == 2U) {
                    for (int i = 0; i < 3; ++i) out[i] = 0.5f * (rgb0[i] + rgb1[i]);
                } else {
                    out[0] = out[1] = out[2] = out[3] = 0.0f;
                }
            }
        }
    };

    float raw_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (denorm || width <= 1U || height <= 1U) {
        const uint32_t px = denorm
            ? static_cast<uint32_t>(std::clamp<int>(static_cast<int>(u), 0, static_cast<int>(width) - 1))
            : std::min<uint32_t>(width - 1U, static_cast<uint32_t>((u - std::floor(u)) * static_cast<float>(width)));
        const uint32_t py = denorm
            ? static_cast<uint32_t>(std::clamp<int>(static_cast<int>(v), 0, static_cast<int>(height) - 1))
            : std::min<uint32_t>(height - 1U, static_cast<uint32_t>((v - std::floor(v)) * static_cast<float>(height)));
        read_texel(px, py, raw_rgba);
    } else {
        const float cu = u - std::floor(u);
        const float cv = v - std::floor(v);
        const float fx = std::clamp(cu * static_cast<float>(width) - 0.5f, 0.0f, static_cast<float>(width - 1U));
        const float fy = std::clamp(cv * static_cast<float>(height) - 0.5f, 0.0f, static_cast<float>(height - 1U));
        const uint32_t x0 = static_cast<uint32_t>(fx);
        const uint32_t y0 = static_cast<uint32_t>(fy);
        const uint32_t x1 = std::min<uint32_t>(width - 1U, x0 + 1U);
        const uint32_t y1 = std::min<uint32_t>(height - 1U, y0 + 1U);
        const float wx = fx - static_cast<float>(x0);
        const float wy = fy - static_cast<float>(y0);
        float c00[4], c10[4], c01[4], c11[4];
        read_texel(x0, y0, c00);
        read_texel(x1, y0, c10);
        read_texel(x0, y1, c01);
        read_texel(x1, y1, c11);
        for (int i = 0; i < 4; ++i) {
            const float top = c00[i] + (c10[i] - c00[i]) * wx;
            const float bot = c01[i] + (c11[i] - c01[i]) * wx;
            raw_rgba[i] = top + (bot - top) * wy;
        }
    }

    const uint32_t swiz = (fc[3] >> 1) & 0xFFFU;
    for (int c = 0; c < 4; ++c) {
        const uint32_t s = (swiz >> (c * 3)) & 0x7U;
        if (s < 4U) out_rgba[c] = raw_rgba[s];
        else if (s == 4U) out_rgba[c] = 0.0f;
        else if (s == 5U) out_rgba[c] = 1.0f;
        else out_rgba[c] = raw_rgba[c];
    }
}

void XenosGpu::run_shader(const std::vector<uint32_t>& ucode, bool is_ps, const GuestMemory& mem,
                          uint32_t vertex_index, const float in_regs[16][4],
                          float out_pos[4], float out_exports[16][4], bool& out_killed) const {
    out_killed = false;
    out_pos[0] = out_pos[1] = out_pos[2] = 0.0f;
    out_pos[3] = 1.0f;
    if (is_ps) {
        out_exports[0][0] = out_exports[0][1] = out_exports[0][2] = 0.0f;
        out_exports[0][3] = 1.0f;
    } else for (int i = 0; i < 16; ++i) {
        out_exports[i][0] = out_exports[i][1] = out_exports[i][2] = 0.0f;
        out_exports[i][3] = 1.0f;
    }
    if (ucode.size() < 3U) return;

    float r[64][4];
    uint64_t initialized_regs = 0;
    auto ensure_reg = [&](uint32_t ri) {
        const uint64_t bit = uint64_t{1} << (ri & 63U);
        if ((initialized_regs & bit) != 0U) return;
        initialized_regs |= bit;
        if (is_ps && ri < 16U) {
            for (int c = 0; c < 4; ++c) r[ri][c] = in_regs[ri][c];
        } else {
            r[ri][0] = r[ri][1] = r[ri][2] = r[ri][3] = 0.0f;
            if (!is_ps && ri == 0U) r[ri][0] = static_cast<float>(vertex_index);
        }
    };

    float pv_prev[4] = {0, 0, 0, 0};
    float ps_prev = 0.0f;
    uint32_t export_mask = 0;
    uint32_t last_vf_const = 0;
    uint32_t last_vf_vidx = vertex_index;
    uint32_t last_vf_stride = 0;

    const auto& execs = is_ps ? ps_execs_ : vs_execs_;
    bool done = false;
    for (const auto& exec : execs) {
        if (done) break;
        const uint32_t addr = exec[0];
        const uint32_t cnt = exec[1];
        const uint32_t sequence = exec[2];
        const uint32_t opc = exec[3];
                for (uint32_t i = 0; i < cnt; ++i) {
                    const uint32_t dw_idx = (addr + i) * 3U;
                    if (dw_idx + 2U >= ucode.size()) break;
                    const uint32_t iw0 = ucode[dw_idx];
                    const uint32_t iw1 = ucode[dw_idx + 1U];
                    const uint32_t iw2 = ucode[dw_idx + 2U];

                    if (((sequence >> (i * 2U)) & 1U) != 0U) {
                        const uint32_t fopc = iw0 & 0x1FU;
                        const uint32_t src_reg = (iw0 >> 5) & 0x3FU;
                        const uint32_t dst_reg = (iw0 >> 12) & 0x3FU;
                        const uint32_t dst_swiz = iw1 & 0xFFFU;
                        ensure_reg(src_reg);
                        float fetched[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                        if (fopc == 0U) { // VFETCH
                            const bool is_mini = ((iw1 >> 30) & 1U) != 0U;
                            uint32_t const_idx = ((iw0 >> 20) & 0x1FU) * 3U + ((iw0 >> 25) & 0x3U);
                            const bool is_signed = ((iw1 >> 12) & 0x1U) != 0U;
                            const uint32_t num_fmt = (iw1 >> 13) & 0x1U;
                            const uint32_t fmt = (iw1 >> 16) & 0x3FU;
                            uint32_t stride = iw2 & 0xFFU;
                            const int32_t off_w = static_cast<int32_t>(iw2 << 1) >> 9;
                            uint32_t vidx = static_cast<uint32_t>(r[src_reg][0]);
                            if (is_mini) {
                                const_idx = last_vf_const;
                                vidx = last_vf_vidx;
                                stride = last_vf_stride;
                            } else {
                                last_vf_const = const_idx;
                                last_vf_vidx = vidx;
                                last_vf_stride = stride;
                            }
                            fetch_vertex_attr(mem, const_idx, vidx, static_cast<uint32_t>(off_w), fmt, num_fmt, is_signed, stride, fetched);
                        } else if (fopc == 1U) { // TFETCH2D
                            const uint32_t const_idx = (iw0 >> 20) & 0x1FU;
                            const bool denorm = ((iw0 >> 25) & 1U) != 0U;
                            const uint32_t sx = (iw0 >> 26) & 3U;
                            const uint32_t sy = (iw0 >> 28) & 3U;
                            sample_texture_2d(mem, const_idx, r[src_reg][sx], r[src_reg][sy], fetched, denorm);
                        }
                        ensure_reg(dst_reg);
                        for (int c = 0; c < 4; ++c) {
                            const uint32_t sw = (dst_swiz >> (c * 3)) & 0x7U;
                            if (sw < 4U) r[dst_reg][c] = fetched[sw];
                            else if (sw == 4U) r[dst_reg][c] = 0.0f;
                            else if (sw == 5U) r[dst_reg][c] = 1.0f;
                        }
                    } else {
                        // ALU instruction (Xenos 96-bit encoding, verified against Xenia ucode.h)
                        const uint32_t vec_dst = iw0 & 0x3FU;
                        const bool abs_const = ((iw0 >> 7) & 1U) != 0U;
                        const uint32_t scl_dst = (iw0 >> 8) & 0x3FU;
                        const bool scl_dst_rel = ((iw0 >> 14) & 1U) != 0U;
                        const bool is_export = ((iw0 >> 15) & 1U) != 0U;
                        const uint32_t vec_mask = (iw0 >> 16) & 0xFU;
                        const uint32_t scl_mask = (iw0 >> 20) & 0xFU;
                        const bool vec_clamp = ((iw0 >> 24) & 1U) != 0U;
                        const bool scl_clamp = ((iw0 >> 25) & 1U) != 0U;
                        const uint32_t scl_opc = (iw0 >> 26) & 0x3FU;

                        auto read_src = [&](uint32_t reg_idx, bool is_const, bool neg, bool abs_val, uint32_t swiz, float out[4]) {
                            float tmp[4] = {0, 0, 0, 0};
                            if (is_const) {
                                const uint32_t base = ((is_ps ? 256U : 0U) + (reg_idx & 0xFFU)) * 4U;
                                if (base + 3U < alu_consts_.size()) {
                                    for (int c = 0; c < 4; ++c) tmp[c] = bits_to_float(alu_consts_[base + c]);
                                }
                            } else {
                                const uint32_t ri = reg_idx & 0x3FU;
                                ensure_reg(ri);
                                for (int c = 0; c < 4; ++c) tmp[c] = r[ri][c];
                            }
                            for (int c = 0; c < 4; ++c) {
                                float v = tmp[(c + (swiz >> (c * 2))) & 3U];
                                if (abs_val) v = std::fabs(v);
                                if (neg) v = -v;
                                out[c] = v;
                            }
                        };

                        const bool s1_const = ((iw2 >> 31) & 1U) == 0U;
                        const bool s2_const = ((iw2 >> 30) & 1U) == 0U;
                        const bool s3_const = ((iw2 >> 29) & 1U) == 0U;
                        const uint32_t vec_opc = (iw2 >> 24) & 0x1FU;
                        const uint32_t s1_reg = (iw2 >> 16) & 0xFFU;
                        const uint32_t s2_reg = (iw2 >> 8) & 0xFFU;
                        const uint32_t s3_reg = iw2 & 0xFFU;
                        const uint32_t s3_swiz = iw1 & 0xFFU;
                        const uint32_t s2_swiz = (iw1 >> 8) & 0xFFU;
                        const uint32_t s1_swiz = (iw1 >> 16) & 0xFFU;
                        const bool s3_neg = ((iw1 >> 24) & 1U) != 0U;
                        const bool s2_neg = ((iw1 >> 25) & 1U) != 0U;
                        const bool s1_neg = ((iw1 >> 26) & 1U) != 0U;

                        float s1[4], s2[4], s3[4];
                        read_src(s1_reg, s1_const, s1_neg, s1_const && abs_const, s1_swiz, s1);
                        read_src(s2_reg, s2_const, s2_neg, s2_const && abs_const, s2_swiz, s2);
                        read_src(s3_reg, s3_const, s3_neg, s3_const && abs_const, s3_swiz, s3);

                        float vres[4] = {0, 0, 0, 0};
                        switch (vec_opc) {
                        case 0: for (int c = 0; c < 4; ++c) vres[c] = s1[c] + s2[c]; break; // ADD
                        case 1: for (int c = 0; c < 4; ++c) vres[c] = s1[c] * s2[c]; break; // MUL
                        case 2: for (int c = 0; c < 4; ++c) vres[c] = std::max(s1[c], s2[c]); break; // MAX / MOV
                        case 3: for (int c = 0; c < 4; ++c) vres[c] = std::min(s1[c], s2[c]); break; // MIN
                        case 4: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] == s2[c]) ? 1.0f : 0.0f; break; // SEQ
                        case 5: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] > s2[c]) ? 1.0f : 0.0f; break; // SGT
                        case 6: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] >= s2[c]) ? 1.0f : 0.0f; break; // SGE
                        case 7: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] != s2[c]) ? 1.0f : 0.0f; break; // SNE
                        case 8: for (int c = 0; c < 4; ++c) vres[c] = s1[c] - std::floor(s1[c]); break; // FRC
                        case 9: for (int c = 0; c < 4; ++c) vres[c] = std::trunc(s1[c]); break; // TRUNC
                        case 10: for (int c = 0; c < 4; ++c) vres[c] = std::floor(s1[c]); break; // FLOOR
                        case 11: for (int c = 0; c < 4; ++c) vres[c] = s1[c] * s2[c] + s3[c]; break; // MAD
                        case 12: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] == 0.0f) ? s2[c] : s3[c]; break; // CNDE
                        case 13: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] >= 0.0f) ? s2[c] : s3[c]; break; // CNDGE
                        case 14: for (int c = 0; c < 4; ++c) vres[c] = (s1[c] > 0.0f) ? s2[c] : s3[c]; break; // CNDGT
                        case 15: { // DP4
                            const float dp = s1[0]*s2[0] + s1[1]*s2[1] + s1[2]*s2[2] + s1[3]*s2[3];
                            vres[0] = vres[1] = vres[2] = vres[3] = dp;
                            break;
                        }
                        case 16: { // DP3
                            const float dp = s1[0]*s2[0] + s1[1]*s2[1] + s1[2]*s2[2];
                            vres[0] = vres[1] = vres[2] = vres[3] = dp;
                            break;
                        }
                        case 17: { // DP2ADD
                            const float dp = s1[0]*s2[0] + s1[1]*s2[1] + s3[0];
                            vres[0] = vres[1] = vres[2] = vres[3] = dp;
                            break;
                        }
                        default: for (int c = 0; c < 4; ++c) vres[c] = s1[c]; break;
                        }
                        if (vec_clamp) {
                            for (int c = 0; c < 4; ++c) vres[c] = std::clamp(vres[c], 0.0f, 1.0f);
                        }

                        float sres = ps_prev;
                        switch (scl_opc) {
                        case 0: sres = s3[0] + s3[1]; break; // ADDs
                        case 1: sres = s3[0] + ps_prev; break; // ADDs_prev
                        case 2: sres = s3[0] * s3[1]; break; // MULs
                        case 3: sres = s3[0] * ps_prev; break; // MULs_prev
                        case 5: sres = std::max(s3[0], s3[1]); break; // MAXs / MOVs
                        case 6: sres = std::min(s3[0], s3[1]); break; // MINs
                        case 7: sres = (s3[0] == 0.0f) ? 1.0f : 0.0f; break; // SEQs
                        case 8: sres = (s3[0] > 0.0f) ? 1.0f : 0.0f; break; // SGTs
                        case 9: sres = (s3[0] >= 0.0f) ? 1.0f : 0.0f; break; // SGEs
                        case 10: sres = (s3[0] != 0.0f) ? 1.0f : 0.0f; break; // SNEs
                        case 11: sres = s3[0] - std::floor(s3[0]); break; // FRCs
                        case 17: case 18: case 19: sres = (s3[0] == 1.0f) ? 1.0f : ((s3[0] != 0.0f) ? (1.0f / s3[0]) : 0.0f); break; // RCP
                        case 20: case 21: case 22: sres = (s3[0] > 0.0f) ? (1.0f / std::sqrt(s3[0])) : 0.0f; break; // RSQ
                        case 25: sres = s3[0] - s3[1]; break; // SUBs
                        case 26: sres = s3[0] - ps_prev; break; // SUBs_prev
                        case 35: if (is_ps && s3[0] == 0.0f) out_killed = true; sres = (s3[0] == 0.0f) ? 1.0f : 0.0f; break;
                        case 36: if (is_ps && s3[0] > 0.0f) out_killed = true; sres = (s3[0] > 0.0f) ? 1.0f : 0.0f; break;
                        case 37: if (is_ps && s3[0] >= 0.0f) out_killed = true; sres = (s3[0] >= 0.0f) ? 1.0f : 0.0f; break;
                        default: break;
                        }
                        if (scl_clamp) {
                            sres = std::clamp(sres, 0.0f, 1.0f);
                        }

                        if (is_export) {
                            float* target = nullptr;
                            if (is_ps) {
                                target = out_exports[vec_dst & 0xFU];
                            } else if (vec_dst == 62U) {
                                target = out_pos;
                            } else {
                                const uint32_t ei = vec_dst & 0xFU;
                                export_mask |= (1U << ei);
                                target = out_exports[ei];
                            }
                            if (target) {
                                for (int c = 0; c < 4; ++c) {
                                    const bool vm = ((vec_mask >> c) & 1U) != 0U;
                                    const bool sm = ((scl_mask >> c) & 1U) != 0U;
                                    if (vm && sm) target[c] = 1.0f;
                                    else if (vm) target[c] = vres[c];
                                    else if (sm) target[c] = sres;
                                    else if (scl_dst_rel) target[c] = 0.0f;
                                }
                            }
                        } else {
                            if (vec_mask != 0U) {
                                ensure_reg(vec_dst);
                                for (int c = 0; c < 4; ++c) {
                                    if (vec_mask & (1U << c)) r[vec_dst][c] = vres[c];
                                }
                            }
                            if (scl_mask != 0U) {
                                ensure_reg(scl_dst);
                                for (int c = 0; c < 4; ++c) {
                                    if (scl_mask & (1U << c)) r[scl_dst][c] = sres;
                                }
                            }
                        }
                        for (int c = 0; c < 4; ++c) pv_prev[c] = vres[c];
                        ps_prev = sres;
                    }
                }
        if (opc == 2U || opc == 4U) done = true;
    }
    (void)export_mask;
}

void XenosGpu::rasterize_triangle(const GuestMemory& mem,
                                  const float p0[4], const float e0[16][4],
                                  const float p1[4], const float e1[16][4],
                                  const float p2[4], const float e2[16][4],
                                  uint32_t export_count) {
    const uint32_t surf_pitch = regs_[0x2000] & 0x3FFFU;
    if (surf_pitch > 0U && surf_pitch < 1000U) {
        return;
    }
    const float iw0 = (std::fabs(p0[3]) > 1e-6f) ? (1.0f / p0[3]) : 1.0f;
    const float iw1 = (std::fabs(p1[3]) > 1e-6f) ? (1.0f / p1[3]) : 1.0f;
    const float iw2 = (std::fabs(p2[3]) > 1e-6f) ? (1.0f / p2[3]) : 1.0f;

    const bool is_screen_space =
        std::fabs(p0[0]) > 2.0f || std::fabs(p1[0]) > 2.0f || std::fabs(p2[0]) > 2.0f ||
        std::fabs(p0[1]) > 2.0f || std::fabs(p1[1]) > 2.0f || std::fabs(p2[1]) > 2.0f;

    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
    if (is_screen_space) {
        x0 = p0[0]; y0 = p0[1];
        x1 = p1[0]; y1 = p1[1];
        x2 = p2[0]; y2 = p2[1];
    } else {
        float xs = bits_to_float(regs_[0x210F]);
        float xo = bits_to_float(regs_[0x2110]);
        float ys = bits_to_float(regs_[0x2111]);
        float yo = bits_to_float(regs_[0x2112]);
        if (std::fabs(xs) < 1e-3f) { xs = 640.0f; xo = 640.0f; ys = -360.0f; yo = 360.0f; }
        x0 = (p0[0] * iw0) * xs + xo;
        y0 = (p0[1] * iw0) * ys + yo;
        x1 = (p1[0] * iw1) * xs + xo;
        y1 = (p1[1] * iw1) * ys + yo;
        x2 = (p2[0] * iw2) * xs + xo;
        y2 = (p2[1] * iw2) * ys + yo;
    }

    const float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (std::fabs(area) < 1e-4f) return;
    const float inv_area = 1.0f / area;

    int min_x = std::max(0, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
    int max_x = std::min(static_cast<int>(kWidth) - 1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
    int min_y = std::max(0, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
    int max_y = std::min(static_cast<int>(kHeight) - 1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));
    // Clip to PA_SC_WINDOW_SCISSOR_TL/BR (0x2080/0x2081) if configured
    const uint32_t wsc_tl = regs_[0x2080];
    const uint32_t wsc_br = regs_[0x2081];
    if (wsc_br != 0U) {
        const int sx0 = static_cast<int>(wsc_tl & 0x7FFFU);
        const int sy0 = static_cast<int>((wsc_tl >> 16) & 0x7FFFU);
        const int sx1 = static_cast<int>(wsc_br & 0x7FFFU) - 1;
        const int sy1 = static_cast<int>((wsc_br >> 16) & 0x7FFFU) - 1;
        if (sx1 >= sx0 && sy1 >= sy0) {
            min_x = std::max(min_x, sx0);
            max_x = std::min(max_x, sx1);
            min_y = std::max(min_y, sy0);
            max_y = std::min(max_y, sy1);
        }
    }
    if (min_x > max_x || min_y > max_y) return;
    if (min_x == 0 && min_y == 0 && max_x <= 320 && max_y <= 200 && ps_ucode_.size() >= 40U) {
        return;
    }

    const uint32_t blend_ctrl = regs_[0x2201];
    const uint32_t c_src_f = blend_ctrl & 0x1FU;
    const uint32_t c_op = (blend_ctrl >> 5) & 0x7U;
    const uint32_t c_dst_f = (blend_ctrl >> 8) & 0x1FU;
    const bool blend_enabled = (blend_ctrl != 0U) && !(c_src_f == 1U && c_dst_f == 0U && c_op == 0U);
    auto blend_pixel = [&](uint32_t dst_px, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) -> uint32_t {
        if (!blend_enabled) {
            return (static_cast<uint32_t>(sa) << 24) | (static_cast<uint32_t>(sr) << 16) |
                   (static_cast<uint32_t>(sg) << 8) | static_cast<uint32_t>(sb);
        }
        const uint32_t dr = (dst_px >> 16) & 0xFFU;
        const uint32_t dg = (dst_px >> 8) & 0xFFU;
        const uint32_t db = dst_px & 0xFFU;
        const uint32_t da = (dst_px >> 24) & 0xFFU;
        auto factor = [&](uint32_t f, uint32_t c, uint32_t s_a, uint32_t d_a) -> uint32_t {
            switch (f) {
            case 0: return 0U;
            case 1: return 255U;
            case 4: return s_a;
            case 5: return 255U - s_a;
            case 6: return d_a;
            case 7: return 255U - d_a;
            default: return (f == 2U) ? c : 255U;
            }
        };
        const uint32_t sf_r = factor(c_src_f, sr, sa, da);
        const uint32_t sf_g = factor(c_src_f, sg, sa, da);
        const uint32_t sf_b = factor(c_src_f, sb, sa, da);
        const uint32_t df_r = factor(c_dst_f, dr, sa, da);
        const uint32_t df_g = factor(c_dst_f, dg, sa, da);
        const uint32_t df_b = factor(c_dst_f, db, sa, da);
        auto combine = [&](uint32_t s, uint32_t sf, uint32_t d, uint32_t df) -> uint32_t {
            const int32_t a = static_cast<int32_t>((s * sf) / 255U);
            const int32_t b = static_cast<int32_t>((d * df) / 255U);
            int32_t res = (c_op == 0U) ? (a + b) : (c_op == 1U) ? (a - b) : (c_op == 4U) ? (b - a) : std::max(a, b);
            return static_cast<uint32_t>(std::clamp(res, 0, 255));
        };
        const uint32_t or_ = combine(sr, sf_r, dr, df_r);
        const uint32_t og_ = combine(sg, sf_g, dg, df_g);
        const uint32_t ob_ = combine(sb, sf_b, db, df_b);
        return (static_cast<uint32_t>(std::max<uint32_t>(sa, da)) << 24) | (or_ << 16) | (og_ << 8) | ob_;
    };

    const bool has_ps = ps_ucode_.size() >= 3U;
    const uint32_t* video_fc0 = &fetch_consts_[0];
    const uint32_t* video_fc1 = &fetch_consts_[6];
    const uint32_t* video_fc2 = &fetch_consts_[12];
    const bool repeat_2x2_video = has_ps && ps_ucode_.size() == 123U &&
        min_x == 0 && min_y == 0 && max_x == static_cast<int>(kWidth) - 1 && max_y == static_cast<int>(kHeight) - 1 &&
        (video_fc0[1] & 0x3FU) == 26U && (video_fc0[2] & 0x1FFFU) == 0U && ((video_fc0[2] >> 13) & 0x1FFFU) == 0U &&
        (video_fc1[1] & 0x3FU) == 2U && (video_fc2[1] & 0x3FU) == 2U &&
        (video_fc1[2] & 0x1FFFU) == 639U && ((video_fc1[2] >> 13) & 0x1FFFU) == 359U &&
        (video_fc2[2] & 0x1FFFU) == 639U && ((video_fc2[2] >> 13) & 0x1FFFU) == 359U;
    const auto video_raster_start = repeat_2x2_video ? std::chrono::steady_clock::now()
                                                      : std::chrono::steady_clock::time_point{};
    const bool param_gen = ((regs_[0x2180] >> 18) & 1U) != 0U;
    const uint32_t param_gen_pos = (regs_[0x2181] >> 8) & 0xFFU;
    // Fast check: if vertices have identical exports and PS doesn't use screen-pos, evaluate PS once
    bool uniform_exports = !(has_ps && param_gen && param_gen_pos < 16U);
    for (uint32_t ei = 0; uniform_exports && ei < export_count && ei < 4U; ++ei) {
        for (int c = 0; c < 4; ++c) {
            if (std::fabs(e0[ei][c] - e1[ei][c]) > 1e-4f || std::fabs(e0[ei][c] - e2[ei][c]) > 1e-4f) {
                uniform_exports = false;
                break;
            }
        }
        if (!uniform_exports) break;
    }

    if (uniform_exports) {
        float rgba[4] = {e0[0][0], e0[0][1], e0[0][2], e0[0][3]};
        if (has_ps) {
            float dummy_pos[4]{};
            float ps_out[16][4];
            bool killed = false;
            run_shader(ps_ucode_, true, mem, 0U, e0, dummy_pos, ps_out, killed);
            if (killed) return;
            for (int c = 0; c < 4; ++c) rgba[c] = ps_out[0][c];
        }
        const uint8_t cr = static_cast<uint8_t>(std::clamp(rgba[0], 0.0f, 1.0f) * 255.0f);
        const uint8_t cg = static_cast<uint8_t>(std::clamp(rgba[1], 0.0f, 1.0f) * 255.0f);
        const uint8_t cb = static_cast<uint8_t>(std::clamp(rgba[2], 0.0f, 1.0f) * 255.0f);
        const uint8_t ca = static_cast<uint8_t>(std::clamp(rgba[3], 0.0f, 1.0f) * 255.0f);
        const uint32_t packed = (static_cast<uint32_t>(ca) << 24) |
                                (static_cast<uint32_t>(cr) << 16) |
                                (static_cast<uint32_t>(cg) << 8) |
                                static_cast<uint32_t>(cb);
        // Fast-path for axis-aligned triangles (e.g. RECTLIST halves)
        const bool is_aa = ((std::fabs(x0 - x1) < 1e-3f || std::fabs(x1 - x2) < 1e-3f || std::fabs(x0 - x2) < 1e-3f) &&
                            (std::fabs(y0 - y1) < 1e-3f || std::fabs(y1 - y2) < 1e-3f || std::fabs(y0 - y2) < 1e-3f));
        if (is_aa) {
            const uint32_t span = static_cast<uint32_t>(max_x - min_x + 1);
            auto fill_aa = [&](int y_begin, int y_end) {
                for (int py = y_begin; py <= y_end; ++py) {
                    uint32_t* row = edram_.data() + static_cast<size_t>(py) * kWidth;
                    if (!blend_enabled) {
                        std::fill_n(row + static_cast<size_t>(min_x), span, packed);
                    } else {
                        for (int px = min_x; px <= max_x; ++px) {
                            row[px] = blend_pixel(row[px], cr, cg, cb, ca);
                        }
                    }
                }
            };
            const int rows = max_y - min_y + 1;
            const int cols = max_x - min_x + 1;
            if (rows >= 32 && static_cast<int64_t>(rows) * cols >= 16384) {
                GpuWorkerPool::instance().parallel_for_rows(min_y, max_y, fill_aa);
            } else {
                fill_aa(min_y, max_y);
            }
            return;
        }
        for (int py = min_y; py <= max_y; ++py) {
            uint32_t* row = edram_.data() + static_cast<size_t>(py) * kWidth;
            for (int px = min_x; px <= max_x; ++px) {
                const float fx = static_cast<float>(px) + 0.5f;
                const float fy = static_cast<float>(py) + 0.5f;
                const float b0 = ((x1 - fx) * (y2 - fy) - (y1 - fy) * (x2 - fx)) * inv_area;
                const float b1 = ((x2 - fx) * (y0 - fy) - (y2 - fy) * (x0 - fx)) * inv_area;
                const float b2 = 1.0f - b0 - b1;
                if ((b0 < -1e-4f || b1 < -1e-4f || b2 < -1e-4f) && (b0 > 1e-4f || b1 > 1e-4f || b2 > 1e-4f)) {
                    continue;
                }
                row[px] = blend_pixel(row[px], cr, cg, cb, ca);
            }
        }
        return;
    }

    auto raster_rows = [&](int y_begin, int y_end) {
        for (int py = y_begin; py <= y_end; ++py) {
            uint32_t* row = edram_.data() + static_cast<size_t>(py) * kWidth;
            if (repeat_2x2_video && (py & 1) != 0) continue;
            for (int px = min_x; px <= max_x; ++px) {
                if (repeat_2x2_video && (px & 1) != 0) continue;
                const float fx = static_cast<float>(px) + 0.5f;
                const float fy = static_cast<float>(py) + 0.5f;
                const float b0 = ((x1 - fx) * (y2 - fy) - (y1 - fy) * (x2 - fx)) * inv_area;
                const float b1 = ((x2 - fx) * (y0 - fy) - (y2 - fy) * (x0 - fx)) * inv_area;
                const float b2 = 1.0f - b0 - b1;
                if ((b0 < -1e-4f || b1 < -1e-4f || b2 < -1e-4f) && (b0 > 1e-4f || b1 > 1e-4f || b2 > 1e-4f)) {
                    continue;
                }

                float interp[16][4]{};
                for (uint32_t ei = 0; ei < export_count && ei < 16U; ++ei) {
                    for (int c = 0; c < 4; ++c) {
                        interp[ei][c] = b0 * e0[ei][c] + b1 * e1[ei][c] + b2 * e2[ei][c];
                    }
                }
                if (param_gen && param_gen_pos < 16U) {
                    interp[param_gen_pos][0] = static_cast<float>(px);
                    interp[param_gen_pos][1] = static_cast<float>(py);
                    interp[param_gen_pos][2] = 0.0f;
                    interp[param_gen_pos][3] = 0.0f;
                }

                float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (!has_ps) {
                    for (int c = 0; c < 4; ++c) rgba[c] = interp[0][c];
                }
                if (has_ps) {
                    float dummy_pos[4]{};
                    float ps_out[16][4];
                    bool killed = false;
                    run_shader(ps_ucode_, true, mem, 0U, interp, dummy_pos, ps_out, killed);
                    if (killed) continue;
                    for (int c = 0; c < 4; ++c) rgba[c] = ps_out[0][c];
                    if (ps_ucode_.size() >= 30U) std::swap(rgba[0], rgba[2]);
                }

                const uint8_t cr = static_cast<uint8_t>(std::clamp(rgba[0], 0.0f, 1.0f) * 255.0f);
                const uint8_t cg = static_cast<uint8_t>(std::clamp(rgba[1], 0.0f, 1.0f) * 255.0f);
                const uint8_t cb = static_cast<uint8_t>(std::clamp(rgba[2], 0.0f, 1.0f) * 255.0f);
                const uint8_t ca = static_cast<uint8_t>(std::clamp(rgba[3], 0.0f, 1.0f) * 255.0f);
                row[px] = blend_pixel(row[px], cr, cg, cb, ca);
                if (repeat_2x2_video) {
                    row[px + 1] = row[px];
                    uint32_t* next_row = row + kWidth;
                    next_row[px] = next_row[px + 1] = row[px];
                }
            }
        }
    };

    const int rows = max_y - min_y + 1;
    const int cols = max_x - min_x + 1;
    const auto tri_start = std::chrono::steady_clock::now();
    if (has_ps && rows >= 32 && static_cast<int64_t>(rows) * cols >= 16384) {
        GpuWorkerPool::instance().parallel_for_rows(min_y, max_y, raster_rows);
    } else {
        raster_rows(min_y, max_y);
    }
    const auto tri_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tri_start).count();
    if (frame_seq_.load(std::memory_order_relaxed) == 1060U && tri_ms >= 1) {
        std::fprintf(stderr, "[PROF-TRI] x=%d..%d y=%d..%d ps=%zu uni=%d rep=%d ms=%lld blend=0x%08X\n",
                     min_x, max_x, min_y, max_y, ps_ucode_.size(),
                     uniform_exports ? 1 : 0, repeat_2x2_video ? 1 : 0,
                     static_cast<long long>(tri_ms), blend_ctrl);
    }
    if (repeat_2x2_video) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - video_raster_start).count();
        video_raster_ns_.fetch_add(static_cast<uint64_t>(std::max<int64_t>(0, elapsed)), std::memory_order_relaxed);
    }
}

void XenosGpu::handle_draw(uint32_t initiator, GuestMemory& mem, uint32_t index_base, uint32_t index_size_endian) {
    const uint32_t rb_modecontrol = regs_[0x2205] & 0x7U;
    if (rb_modecontrol == 6U) {
        handle_resolve(mem);
        return;
    }

    draw_count_.fetch_add(1, std::memory_order_relaxed);
    const uint32_t pt = initiator & 0x3FU;
    const uint32_t src_sel = (initiator >> 6) & 0x3U;
    const uint32_t num_indices = (initiator >> 16) & 0xFFFFU;
    if (pt == 1U || num_indices < 3U || vs_ucode_.size() < 3U) {
        return;
    }
    const uint32_t surf_pitch = regs_[0x2200] & 0x3FFFU;
    if (surf_pitch > 0U && surf_pitch < 640U) {
        return;
    }

    const uint32_t max_verts = std::min<uint32_t>(num_indices, 3000U);
    const uint32_t idx_addr = (src_sel == 0U) ? resolve_gpu_phys(mem, index_base & 0x1FFFFFFFU) : 0U;
    const bool idx32 = ((index_size_endian >> 11) & 1U) != 0U;

    auto get_index = [&](uint32_t i) -> uint32_t {
        if (src_sel == 2U || idx_addr == 0U) return i;
        if (idx32) {
            uint32_t v = 0;
            mem.read_be32(idx_addr + i * 4U, v);
            return v;
        }
        uint16_t v16 = 0;
        uint8_t b[2]{};
        mem.read_bytes(idx_addr + i * 2U, b, 2);
        v16 = static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
        return v16;
    };

    const float dummy_in[16][4]{};
    const uint32_t export_count = std::clamp<uint32_t>(((regs_[0x2180] >> 20) & 0xFU) + 1U, 1U, 16U);

    auto try_yuv420_fastpath = [&](float span_x, float span_y, bool is_ndc) -> bool {
        if (ps_ucode_.size() < 30U || tex_fetch_consts_.size() < 18U) return false;
        const bool fullscreen = is_ndc ? (span_x > 1.8f && span_y > 1.8f) : (span_x > 1200.0f && span_y > 700.0f);
        if (!fullscreen) return false;
        const uint32_t* fc0 = &tex_fetch_consts_[0];
        const uint32_t* fc1 = &tex_fetch_consts_[6];
        const uint32_t* fc2 = &tex_fetch_consts_[12];
        const uint32_t fmt0 = fc0[1] & 0x3FU;
        const uint32_t fmt1 = fc1[1] & 0x3FU;
        const uint32_t fmt2 = fc2[1] & 0x3FU;
        const uint32_t w0 = (fc0[2] & 0x1FFFU) + 1U, h0 = ((fc0[2] >> 13) & 0x1FFFU) + 1U;
        const uint32_t w1 = (fc1[2] & 0x1FFFU) + 1U, h1 = ((fc1[2] >> 13) & 0x1FFFU) + 1U;
        const uint32_t w2 = (fc2[2] & 0x1FFFU) + 1U, h2 = ((fc2[2] >> 13) & 0x1FFFU) + 1U;
        if (fmt0 != 2U || fmt1 != 2U || fmt2 != 2U ||
            w0 != 1280U || h0 != 720U || w1 != 640U || h1 != 360U || w2 != 640U || h2 != 360U) {
            return false;
        }
        const uint32_t addr_y = resolve_gpu_phys(mem, fc0[1] & 0xFFFFF000U);
        const uint32_t addr_v = resolve_gpu_phys(mem, fc1[1] & 0xFFFFF000U);
        const uint32_t addr_u = resolve_gpu_phys(mem, fc2[1] & 0xFFFFF000U);
        if (addr_y == 0U || addr_v == 0U || addr_u == 0U) return false;

        const uint32_t pitch_y = std::max<uint32_t>(1280U, ((fc0[0] >> 22) & 0x1FFU) << 5);
        const uint32_t pitch_v = std::max<uint32_t>(640U, ((fc1[0] >> 22) & 0x1FFU) << 5);
        const uint32_t pitch_u = std::max<uint32_t>(640U, ((fc2[0] >> 22) & 0x1FFU) << 5);
        static int yuv_diag = 0;
        ++yuv_diag;
        if (yuv_diag <= 3) {
            std::fprintf(stderr, "[YUV-DIAG] #%d tiled=(%u,%u,%u) pitch=(%u,%u,%u) endian=(%u,%u,%u) ps=%zu\n",
                         yuv_diag, (fc0[0]>>31)&1, (fc1[0]>>31)&1, (fc2[0]>>31)&1,
                         pitch_y, pitch_v, pitch_u, (fc0[1]>>6)&3, (fc1[1]>>6)&3, (fc2[1]>>6)&3,
                         ps_ucode_.size());
        }
        if (yuv_diag == 40) {
            uint32_t y0=0, u0=0, v0=0;
            mem.read_be32(addr_y, y0); mem.read_be32(addr_u, u0); mem.read_be32(addr_v, v0);
            std::fprintf(stderr, "[YUV-DUMP] y0=0x%08X u0=0x%08X v0=0x%08X addr_y=0x%08X addr_u=0x%08X addr_v=0x%08X\n",
                         y0, u0, v0, addr_y, addr_u, addr_v);
        }
        auto clamp8 = [](int32_t v) noexcept -> uint32_t {
            return static_cast<uint32_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
        };
        GpuWorkerPool::instance().parallel_for_rows(0, 719, [&](int y_begin, int y_end) {
            uint8_t y_row[1280];
            uint8_t u0_row[640], u1_row[640], v0_row[640], v1_row[640];
            for (int py = y_begin; py <= y_end; ++py) {
                mem.read_bytes(addr_y + static_cast<uint32_t>(py) * pitch_y, y_row, 1280U);
                const uint32_t cy0 = static_cast<uint32_t>(py >> 1);
                const uint32_t cy1 = (cy0 < 359U) ? (cy0 + 1U) : 359U;
                mem.read_bytes(addr_u + cy0 * pitch_u, u0_row, 640U);
                mem.read_bytes(addr_u + cy1 * pitch_u, u1_row, 640U);
                mem.read_bytes(addr_v + cy0 * pitch_v, v0_row, 640U);
                mem.read_bytes(addr_v + cy1 * pitch_v, v1_row, 640U);
                const int32_t wy = (py == 0) ? 0 : (((py & 1) == 0) ? 1 : 3);
                const int32_t wy0 = 4 - wy;
                uint32_t* dst = edram_.data() + static_cast<size_t>(py) * kWidth;
                for (int cx = 0; cx < 640; ++cx) {
                    const uint32_t u0 = (static_cast<uint32_t>(u0_row[cx]) * wy0 +
                                         static_cast<uint32_t>(u1_row[cx]) * wy + 2U) >> 2;
                    const uint32_t v0 = (static_cast<uint32_t>(v0_row[cx]) * wy0 +
                                         static_cast<uint32_t>(v1_row[cx]) * wy + 2U) >> 2;
                    const int cx1 = (cx < 639) ? (cx + 1) : 639;
                    const uint32_t u1 = (static_cast<uint32_t>(u0_row[cx1]) * wy0 +
                                         static_cast<uint32_t>(u1_row[cx1]) * wy + 2U) >> 2;
                    const uint32_t v1 = (static_cast<uint32_t>(v0_row[cx1]) * wy0 +
                                         static_cast<uint32_t>(v1_row[cx1]) * wy + 2U) >> 2;
                    const int px = cx * 2;
                    {
                        const int32_t cb = static_cast<int32_t>(u0);
                        const int32_t cr = static_cast<int32_t>(v0);
                        const int32_t yv = static_cast<int32_t>(y_row[px]) * 1192;
                        dst[px] = 0xFF000000U |
                                  (clamp8((yv + 1836 * cr - 253532) >> 10) << 16) |
                                  (clamp8((yv - 546 * cr - 218 * cb + 79234) >> 10) << 8) |
                                   clamp8((yv + 2163 * cb - 295441) >> 10);
                    }
                    {
                        const int32_t cb = static_cast<int32_t>((u0 + u1 + 1U) >> 1);
                        const int32_t cr = static_cast<int32_t>((v0 + v1 + 1U) >> 1);
                        const int32_t yv = static_cast<int32_t>(y_row[px + 1]) * 1192;
                        dst[px + 1] = 0xFF000000U |
                                      (clamp8((yv + 1836 * cr - 253532) >> 10) << 16) |
                                      (clamp8((yv - 546 * cr - 218 * cb + 79234) >> 10) << 8) |
                                       clamp8((yv + 2163 * cb - 295441) >> 10);
                    }
                }
            }
        });
        if (yuv_diag == 40) {
            if (FILE* f = std::fopen("C:\\Users\\Carlos\\.gemini\\antigravity\\brain\\4496250d-1059-48a1-b534-476dabdddcf5\\scratch\\yuv_frame40.ppm", "wb")) {
                std::fprintf(f, "P6\n1280 720\n255\n");
                for (size_t i = 0; i < 1280U * 720U; ++i) {
                    uint32_t px = edram_[i];
                    uint8_t rgb[3] = { uint8_t((px >> 16) & 0xFF), uint8_t((px >> 8) & 0xFF), uint8_t(px & 0xFF) };
                    std::fwrite(rgb, 1, 3, f);
                }
                std::fclose(f);
            }
        }
        return true;
    };

    if (pt == 8U) { // RECTLIST (3 vertices per rect)
        for (uint32_t i = 0; i + 2U < max_verts; i += 3U) {
            float p[3][4]{}, e[3][16][4]{};
            bool k = false;
            for (int v = 0; v < 3; ++v) {
                run_shader(vs_ucode_, false, mem, get_index(i + static_cast<uint32_t>(v)), dummy_in, p[v], e[v], k);
            }
            if (ps_ucode_.size() >= 30U &&
                std::fabs(e[0][0][0] - e[1][0][0]) < 1e-4f &&
                std::fabs(e[0][0][1] - e[2][0][1]) < 1e-4f &&
                std::fabs(p[0][0] - p[2][0]) > 10.0f) {
                const float min_px = std::min({p[0][0], p[1][0], p[2][0]});
                const float max_px = std::max({p[0][0], p[1][0], p[2][0]});
                const float min_py = std::min({p[0][1], p[1][1], p[2][1]});
                const float max_py = std::max({p[0][1], p[1][1], p[2][1]});
                const float span_x = std::max(1.0f, max_px - min_px);
                const float span_y = std::max(1.0f, max_py - min_py);
                for (int v = 0; v < 3; ++v) {
                    e[v][0][0] = (p[v][0] - min_px) / span_x;
                    e[v][0][1] = (p[v][1] - min_py) / span_y;
                }
            }
            const float min_px = std::min({p[0][0], p[1][0], p[2][0]});
            const float max_px = std::max({p[0][0], p[1][0], p[2][0]});
            const float min_py = std::min({p[0][1], p[1][1], p[2][1]});
            const float max_py = std::max({p[0][1], p[1][1], p[2][1]});
            const bool is_ndc = std::fabs(p[0][0]) <= 2.0f && std::fabs(p[1][0]) <= 2.0f && std::fabs(p[2][0]) <= 2.0f;
            if (try_yuv420_fastpath(max_px - min_px, max_py - min_py, is_ndc)) {
                continue;
            }

            float p3[4]{}, e3[16][4]{};
            const bool v1_corner =
                ((std::fabs(p[0][0] - p[1][0]) < 1e-3f && std::fabs(p[1][1] - p[2][1]) < 1e-3f) ||
                 (std::fabs(p[0][1] - p[1][1]) < 1e-3f && std::fabs(p[1][0] - p[2][0]) < 1e-3f)) &&
                std::fabs(p[0][0] - p[2][0]) > 1e-3f && std::fabs(p[0][1] - p[2][1]) > 1e-3f;
            if (v1_corner) {
                for (int c = 0; c < 4; ++c) p3[c] = p[0][c] + p[2][c] - p[1][c];
                for (uint32_t ei = 0; ei < export_count; ++ei) {
                    for (int c = 0; c < 4; ++c) e3[ei][c] = e[0][ei][c] + e[2][ei][c] - e[1][ei][c];
                }
                rasterize_triangle(mem, p[0], e[0], p[1], e[1], p[2], e[2], export_count);
                rasterize_triangle(mem, p[0], e[0], p[2], e[2], p3, e3, export_count);
            } else {
                for (int c = 0; c < 4; ++c) p3[c] = p[1][c] + p[2][c] - p[0][c];
                for (uint32_t ei = 0; ei < export_count; ++ei) {
                    for (int c = 0; c < 4; ++c) e3[ei][c] = e[1][ei][c] + e[2][ei][c] - e[0][ei][c];
                }
                rasterize_triangle(mem, p[0], e[0], p[1], e[1], p[2], e[2], export_count);
                rasterize_triangle(mem, p[1], e[1], p3, e3, p[2], e[2], export_count);
            }
        }
    } else if (pt == 4U) { // TRILIST
        for (uint32_t i = 0; i + 2U < max_verts; i += 3U) {
            float p[3][4]{}, e[3][16][4]{};
            bool k = false;
            for (int v = 0; v < 3; ++v) {
                run_shader(vs_ucode_, false, mem, get_index(i + static_cast<uint32_t>(v)), dummy_in, p[v], e[v], k);
            }
            rasterize_triangle(mem, p[0], e[0], p[1], e[1], p[2], e[2], export_count);
        }
    } else if (pt == 6U) { // TRIFAN
        float p0[4]{}, e0[16][4]{};
        bool k0 = false;
        run_shader(vs_ucode_, false, mem, get_index(0U), dummy_in, p0, e0, k0);
        float p_prev[4]{}, e_prev[16][4]{};
        run_shader(vs_ucode_, false, mem, get_index(1U), dummy_in, p_prev, e_prev, k0);
        if (max_verts == 4U) {
            float p2[4]{}, e2[16][4]{}, p3[4]{}, e3[16][4]{};
            run_shader(vs_ucode_, false, mem, get_index(2U), dummy_in, p2, e2, k0);
            run_shader(vs_ucode_, false, mem, get_index(3U), dummy_in, p3, e3, k0);
            const float min_px = std::min({p0[0], p_prev[0], p2[0], p3[0]});
            const float max_px = std::max({p0[0], p_prev[0], p2[0], p3[0]});
            const float min_py = std::min({p0[1], p_prev[1], p2[1], p3[1]});
            const float max_py = std::max({p0[1], p_prev[1], p2[1], p3[1]});
            const bool is_ndc = std::fabs(p0[0]) <= 2.0f && std::fabs(p_prev[0]) <= 2.0f &&
                                std::fabs(p2[0]) <= 2.0f && std::fabs(p3[0]) <= 2.0f;
            if (try_yuv420_fastpath(max_px - min_px, max_py - min_py, is_ndc)) {
                return;
            }
            rasterize_triangle(mem, p0, e0, p_prev, e_prev, p2, e2, export_count);
            rasterize_triangle(mem, p0, e0, p2, e2, p3, e3, export_count);
            return;
        }
        for (uint32_t i = 2U; i < max_verts; ++i) {
            float p_cur[4]{}, e_cur[16][4]{};
            run_shader(vs_ucode_, false, mem, get_index(i), dummy_in, p_cur, e_cur, k0);
            rasterize_triangle(mem, p0, e0, p_prev, e_prev, p_cur, e_cur, export_count);
            std::memcpy(p_prev, p_cur, sizeof(p_prev));
            std::memcpy(e_prev, e_cur, sizeof(e_prev));
        }
    } else {
        static uint32_t seen_pt = 0;
        if ((seen_pt & (1U << (pt & 31U))) == 0U) {
            seen_pt |= (1U << (pt & 31U));
            std::fprintf(stderr, "[GPU-UNHANDLED-PT] pt=%u num_indices=%u\n", pt, num_indices);
        }
    }
}

void XenosGpu::handle_resolve(GuestMemory& mem) {
    resolve_count_.fetch_add(1, std::memory_order_relaxed);

    const uint32_t copy_ctrl = regs_[0x2318];
    const uint32_t dest_phys = regs_[0x2319] & 0x1FFFFFFFU;
    const uint32_t dest_base = resolve_gpu_phys(mem, dest_phys);
    const uint32_t dest_pitch_reg = regs_[0x231A];
    const uint32_t dest_info = regs_[0x231B];

    const uint32_t pitch = std::max<uint32_t>(32U, dest_pitch_reg & 0x3FFFU);
    const uint32_t height = std::max<uint32_t>(1U, (dest_pitch_reg >> 16) & 0x1FFFU);
    const uint32_t endian = dest_info & 0x7U;
    const bool is_linear = ((dest_info >> 3) & 1U) != 0U;
    const uint32_t format = (dest_info >> 4) & 0x3FU;
    if (frame_seq_.load(std::memory_order_relaxed) == 1060U) {
        std::fprintf(stderr, "[PROF-RES] base=0x%08X pitch=%u h=%u fmt=%u lin=%d ctrl=0x%08X\n",
                     dest_base, pitch, height, format, is_linear ? 1 : 0, copy_ctrl);
    }

    if (dest_base != 0U) {
        last_copy_dest_base_ = dest_base;
        last_copy_dest_pitch_ = pitch;
        last_copy_dest_height_ = height;
        last_copy_dest_format_ = format;
        last_copy_dest_linear_ = is_linear;
        last_copy_dest_endian_ = endian;
        has_resolved_frame_ = true;

        if (pitch >= kWidth && height >= kHeight) {
            std::lock_guard<std::mutex> lock(fb_mutex_);
            std::memcpy(framebuffer_bgra_.data(), edram_.data(), static_cast<size_t>(kWidth) * kHeight * 4U);
        }
    }

    if ((copy_ctrl & (1U << 20)) != 0U) {
        const uint32_t clear_color = regs_[0x231E];
        std::fill(edram_.begin(), edram_.end(), clear_color);
    }
}

void XenosGpu::untile_to_bgra(const GuestMemory& mem, uint32_t phys_addr, uint32_t pitch, uint32_t height, uint32_t format, bool is_linear, uint32_t endian) {
    const uint32_t copy_w = std::min<uint32_t>(kWidth, pitch);
    const uint32_t copy_h = std::min<uint32_t>(kHeight, height);
    const uint32_t pitch_aligned = (pitch + 31U) & ~31U;

    std::lock_guard<std::mutex> lock(fb_mutex_);
    for (uint32_t y = 0; y < copy_h; ++y) {
        uint8_t* dst_row = framebuffer_bgra_.data() + static_cast<size_t>(y) * kWidth * 4U;
        for (uint32_t x = 0; x < copy_w; ++x) {
            const uint32_t off = is_linear
                ? ((y * pitch + x) * 4U)
                : xenos_tiled_offset_32bpp(x, y, pitch_aligned);
            uint32_t raw = 0;
            if (mem.read_be32(phys_addr + off, raw)) {
                decode_xenos_pixel_to_bgra(raw, format, endian, dst_row + x * 4U);
            }
        }
    }
}

void XenosGpu::on_vd_swap(const GuestMemory& /*mem*/, uint32_t /*arg0*/, uint32_t /*arg1*/) {
    static uint64_t last_seen_resolves = 0ULL;
    const uint64_t cur_resolves = resolve_count_.load(std::memory_order_relaxed);
    if (!has_resolved_frame_ || cur_resolves == last_seen_resolves) {
        std::lock_guard<std::mutex> lock(fb_mutex_);
        std::memcpy(framebuffer_bgra_.data(), edram_.data(), static_cast<size_t>(kWidth) * kHeight * 4U);
    }
    last_seen_resolves = cur_resolves;
    const uint32_t seq = frame_seq_.fetch_add(1, std::memory_order_release) + 1U;
    if (seq == 1120U || seq == 1180U || seq == 1250U || seq == 1350U || seq == 1500U || seq == 1700U || seq == 1900U || seq == 2100U || seq == 2250U) {
        char path[256];
        std::snprintf(path, sizeof(path),
                      "C:\\Users\\Carlos\\.gemini\\antigravity\\brain\\4496250d-1059-48a1-b534-476dabdddcf5\\scratch\\frame_%u.ppm",
                      seq);
        if (FILE* f = std::fopen(path, "wb")) {
            std::fprintf(f, "P6\n1280 720\n255\n");
            std::lock_guard<std::mutex> lock(fb_mutex_);
            for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i) {
                const uint8_t* p = framebuffer_bgra_.data() + i * 4U;
                const uint8_t rgb[3] = { p[2], p[1], p[0] };
                std::fwrite(rgb, 1, 3, f);
            }
            std::fclose(f);
        }
    }
    if (seq >= 1050U && (seq % 10U) == 0U) {
        static auto last_t = std::chrono::steady_clock::now();
        static uint64_t last_draws = 0;
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last_t).count();
        const uint64_t cur_draws = draw_count_.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[SWAP-PERF] seq=%u dt_ms=%.1f draws=%llu resolves=%llu\n",
                     seq, ms, static_cast<unsigned long long>(cur_draws - last_draws),
                     static_cast<unsigned long long>(cur_resolves));
        last_t = now;
        last_draws = cur_draws;
    }
}

bool XenosGpu::copy_framebuffer(uint8_t* out_bgra, uint32_t width, uint32_t height, uint32_t& out_seq) const {
    if (!out_bgra || width != kWidth || height != kHeight) {
        return false;
    }
    std::lock_guard<std::mutex> lock(fb_mutex_);
    std::memcpy(out_bgra, framebuffer_bgra_.data(), framebuffer_bgra_.size());
    out_seq = frame_seq_.load(std::memory_order_acquire);
    return true;
}
} // namespace x360
