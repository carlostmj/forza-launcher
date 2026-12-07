#pragma once

#include "guest_memory.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace x360 {

class XenosGpu {
public:
    static constexpr uint32_t kWidth = 1280;
    static constexpr uint32_t kHeight = 720;
    static constexpr uint32_t kRegCount = 0x8000;

    XenosGpu();

    void reset();

    /// Execute a Type 0 PM4 register write packet.
    void write_type0(uint32_t base_reg, bool one_reg, const uint32_t* values, uint32_t count, const GuestMemory& mem);

    /// Execute a Type 3 PM4 packet (payload points to d0..d(count-1) in host-endian).
    void execute_type3(uint8_t opcode, const uint32_t* payload, uint32_t count, GuestMemory& mem);

    /// Called when VdSwap is invoked by the guest. Updates the presentation framebuffer.
    void on_vd_swap(const GuestMemory& mem, uint32_t arg0, uint32_t arg1);

    /// Thread-safe copy of the latest 1280x720 BGRA8 framebuffer.
    bool copy_framebuffer(uint8_t* out_bgra, uint32_t width, uint32_t height, uint32_t& out_seq) const;

    uint32_t frame_seq() const noexcept { return frame_seq_.load(std::memory_order_relaxed); }
    uint64_t draw_count() const noexcept { return draw_count_.load(std::memory_order_relaxed); }
    uint64_t resolve_count() const noexcept { return resolve_count_.load(std::memory_order_relaxed); }

private:
    using ShaderExec = std::array<uint32_t, 4>;

    void on_reg_write(uint32_t reg, uint32_t val);
    static void decode_shader_execs(const std::vector<uint32_t>& ucode, std::vector<ShaderExec>& execs);
    void handle_draw(uint32_t initiator, GuestMemory& mem, uint32_t index_base, uint32_t index_size_endian);
    void handle_resolve(GuestMemory& mem);
    void untile_to_bgra(const GuestMemory& mem, uint32_t phys_addr, uint32_t pitch, uint32_t height, uint32_t format, bool is_linear, uint32_t endian);
    void sample_texture_2d(const GuestMemory& mem, uint32_t slot, float u, float v, float out_rgba[4], bool denorm = false) const;
    void fetch_vertex_attr(const GuestMemory& mem, uint32_t slot, uint32_t index, uint32_t offset_words, uint32_t format, uint32_t num_format, bool is_signed, uint32_t stride_words, float out_xyzw[4]) const;
    void run_shader(const std::vector<uint32_t>& ucode, bool is_ps, const GuestMemory& mem, uint32_t vertex_index, const float in_regs[16][4], float out_pos[4], float out_exports[16][4], bool& out_killed) const;
    void rasterize_triangle(const GuestMemory& mem, const float p0[4], const float e0[16][4], const float p1[4], const float e1[16][4], const float p2[4], const float e2[16][4], uint32_t export_count);

    std::array<uint32_t, kRegCount> regs_{};
    std::array<uint32_t, 512 * 4> alu_consts_{};
    std::array<uint32_t, 32 * 6> fetch_consts_{};
    std::array<uint32_t, 32 * 6> tex_fetch_consts_{};
    std::array<uint32_t, 8> bool_consts_{};
    std::array<uint32_t, 32> loop_consts_{};
    std::vector<uint32_t> vs_ucode_;
    std::vector<uint32_t> ps_ucode_;
    std::vector<ShaderExec> vs_execs_;
    std::vector<ShaderExec> ps_execs_;

    // EDRAM backing (1280x720 RGBA8)
    std::vector<uint32_t> edram_;
    // Presentation framebuffer (1280x720 BGRA8, top-down)
    std::vector<uint8_t> framebuffer_bgra_;
    mutable std::mutex fb_mutex_;

    uint32_t last_copy_dest_base_ = 0;
    uint32_t last_copy_dest_pitch_ = 1280;
    uint32_t last_copy_dest_height_ = 720;
    uint32_t last_copy_dest_format_ = 6; // A8R8G8B8
    bool last_copy_dest_linear_ = false;
    uint32_t last_copy_dest_endian_ = 0;

    std::atomic<uint32_t> frame_seq_{0};
    std::atomic<uint64_t> draw_count_{0};
    std::atomic<uint64_t> resolve_count_{0};
    std::atomic<uint64_t> video_raster_ns_{0};
    bool has_resolved_frame_ = false;
};

} // namespace x360
