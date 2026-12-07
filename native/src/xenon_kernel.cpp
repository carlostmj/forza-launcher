#include "xenon_kernel.hpp"
#include "xenon_cpu.hpp"
#include "xenon_device_control.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace x360 {
namespace {

bool read_object_attributes_path(const GuestMemory& mem, XenonVfs& vfs, uint32_t obj_attr_ptr, std::string& out_vpath) {
    out_vpath.clear();
    uint32_t root_dir = 0;
    uint32_t name_str_ptr = 0;
    if (!mem.read_be32(obj_attr_ptr + 0x00, root_dir) ||
        !mem.read_be32(obj_attr_ptr + 0x04, name_str_ptr) ||
        name_str_ptr == 0) {
        return false;
    }

    uint8_t hdr[4]{};
    uint32_t str_buf = 0;
    if (!mem.read_bytes(name_str_ptr, hdr, 4) || !mem.read_be32(name_str_ptr + 4, str_buf)) {
        return false;
    }
    const uint16_t str_len = static_cast<uint16_t>((static_cast<uint16_t>(hdr[0]) << 8) | hdr[1]);
    if (str_buf && str_len > 0 && str_len < 1024) {
        std::vector<uint8_t> raw(str_len);
        if (mem.read_bytes(str_buf, raw.data(), str_len)) {
            if (str_len >= 2 && (str_len % 2 == 0) && raw[0] == 0 && raw[1] != 0) {
                for (size_t i = 0; i + 1 < raw.size(); i += 2) {
                    if (raw[i + 1] == 0) break;
                    out_vpath.push_back(static_cast<char>(raw[i + 1]));
                }
            } else {
                for (uint8_t b : raw) {
                    if (b == 0) break;
                    out_vpath.push_back(static_cast<char>(b));
                }
            }
        }
    }

    if (root_dir != 0 && vfs.is_valid_handle(root_dir)) {
        std::string root_vpath = vfs.get_handle_virtual_path(root_dir);
        if (!root_vpath.empty() && root_vpath.back() != '\\') {
            root_vpath.push_back('\\');
        }
        while (!out_vpath.empty() && (out_vpath.front() == '\\' || out_vpath.front() == '/')) {
            out_vpath.erase(out_vpath.begin());
        }
        out_vpath = root_vpath + out_vpath;
    }
    return true;
}

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static inline uint32_t sha256_ch(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (~x & z);
}

static inline uint32_t sha256_maj(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (x & z) ^ (y & z);
}

static inline uint32_t sha256_sigma0(uint32_t x) {
    return rotr32(x, 2) ^ rotr32(x, 13) ^ rotr32(x, 22);
}

static inline uint32_t sha256_sigma1(uint32_t x) {
    return rotr32(x, 6) ^ rotr32(x, 11) ^ rotr32(x, 25);
}

static inline uint32_t sha256_gamma0(uint32_t x) {
    return rotr32(x, 7) ^ rotr32(x, 18) ^ (x >> 3);
}

static inline uint32_t sha256_gamma1(uint32_t x) {
    return rotr32(x, 17) ^ rotr32(x, 19) ^ (x >> 10);
}

static const uint32_t K256[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static void sha256_transform(XenonKernel::Sha256Ctx* ctx, const uint8_t data[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(data[i * 4]) << 24) |
               (static_cast<uint32_t>(data[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(data[i * 4 + 2]) << 8) |
               (static_cast<uint32_t>(data[i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
        w[i] = sha256_gamma1(w[i - 2]) + w[i - 7] + sha256_gamma0(w[i - 15]) + w[i - 16];
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + sha256_sigma1(e) + sha256_ch(e, f, g) + K256[i] + w[i];
        uint32_t t2 = sha256_sigma0(a) + sha256_maj(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(XenonKernel::Sha256Ctx* ctx) {
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
    ctx->count = 0;
}

static void sha256_update(XenonKernel::Sha256Ctx* ctx, const uint8_t* data, size_t len) {
    size_t buf_idx = static_cast<size_t>(ctx->count % 64);
    ctx->count += len;
    while (len > 0) {
        size_t take = std::min<size_t>(len, 64 - buf_idx);
        std::memcpy(ctx->buffer + buf_idx, data, take);
        buf_idx += take;
        data += take;
        len -= take;
        if (buf_idx == 64) {
            sha256_transform(ctx, ctx->buffer);
            buf_idx = 0;
        }
    }
}

static void sha256_final(XenonKernel::Sha256Ctx* ctx, uint8_t digest[32]) {
    size_t buf_idx = static_cast<size_t>(ctx->count % 64);
    ctx->buffer[buf_idx++] = 0x80;
    if (buf_idx > 56) {
        std::memset(ctx->buffer + buf_idx, 0, 64 - buf_idx);
        sha256_transform(ctx, ctx->buffer);
        buf_idx = 0;
    }
    std::memset(ctx->buffer + buf_idx, 0, 56 - buf_idx);
    uint64_t bits = ctx->count * 8ULL;
    for (int i = 0; i < 8; ++i) {
        ctx->buffer[63 - i] = static_cast<uint8_t>(bits >> (i * 8));
    }
    sha256_transform(ctx, ctx->buffer);
    for (int i = 0; i < 8; ++i) {
        digest[i * 4]     = static_cast<uint8_t>(ctx->state[i] >> 24);
        digest[i * 4 + 1] = static_cast<uint8_t>(ctx->state[i] >> 16);
        digest[i * 4 + 2] = static_cast<uint8_t>(ctx->state[i] >> 8);
        digest[i * 4 + 3] = static_cast<uint8_t>(ctx->state[i]);
    }
}

static inline uint32_t rol32(uint32_t v, uint32_t n) {
    return (v << n) | (v >> (32U - n));
}

static void sha1_transform(XenonKernel::Sha1Ctx* ctx, const uint8_t data[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(data[i * 4]) << 24) |
               (static_cast<uint32_t>(data[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(data[i * 4 + 2]) << 8) |
               (static_cast<uint32_t>(data[i * 4 + 3]));
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3], e = ctx->state[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        uint32_t temp = rol32(a, 5U) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30U);
        b = a;
        a = temp;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
}

static void sha1_init(XenonKernel::Sha1Ctx* ctx) {
    ctx->state[0] = 0x67452301U;
    ctx->state[1] = 0xEFCDAB89U;
    ctx->state[2] = 0x98BADCFEU;
    ctx->state[3] = 0x10325476U;
    ctx->state[4] = 0xC3D2E1F0U;
    ctx->count = 0;
}

static void sha1_update(XenonKernel::Sha1Ctx* ctx, const uint8_t* data, size_t len) {
    size_t buf_idx = static_cast<size_t>(ctx->count % 64);
    ctx->count += len;
    while (len > 0) {
        size_t take = std::min<size_t>(len, 64 - buf_idx);
        std::memcpy(ctx->buffer + buf_idx, data, take);
        buf_idx += take;
        data += take;
        len -= take;
        if (buf_idx == 64) {
            sha1_transform(ctx, ctx->buffer);
            buf_idx = 0;
        }
    }
}

static void sha1_final(XenonKernel::Sha1Ctx* ctx, uint8_t digest[20]) {
    size_t buf_idx = static_cast<size_t>(ctx->count % 64);
    ctx->buffer[buf_idx++] = 0x80;
    if (buf_idx > 56) {
        std::memset(ctx->buffer + buf_idx, 0, 64 - buf_idx);
        sha1_transform(ctx, ctx->buffer);
        buf_idx = 0;
    }
    std::memset(ctx->buffer + buf_idx, 0, 56 - buf_idx);
    uint64_t bits = ctx->count * 8ULL;
    for (int i = 0; i < 8; ++i) {
        ctx->buffer[63 - i] = static_cast<uint8_t>(bits >> (i * 8));
    }
    sha1_transform(ctx, ctx->buffer);
    for (int i = 0; i < 5; ++i) {
        digest[i * 4]     = static_cast<uint8_t>(ctx->state[i] >> 24);
        digest[i * 4 + 1] = static_cast<uint8_t>(ctx->state[i] >> 16);
        digest[i * 4 + 2] = static_cast<uint8_t>(ctx->state[i] >> 8);
        digest[i * 4 + 3] = static_cast<uint8_t>(ctx->state[i]);
    }
}

void compute_sha1(const std::vector<uint8_t>& msg, uint8_t out_digest[20]) {
    XenonKernel::Sha1Ctx ctx;
    sha1_init(&ctx);
    if (!msg.empty()) {
        sha1_update(&ctx, msg.data(), msg.size());
    }
    sha1_final(&ctx, out_digest);
}

} // namespace

void XenonKernel::reset() {
    lib_names_.clear();
    resources_.clear();
    recent_calls_.clear();
    vfs_.reset();
    next_heap_addr_ = 0x60000000U;
    next_virtual_4k_addr_ = 0x00010000U;
    next_virtual_64k_addr_ = 0x40000000U;
    top_virtual_4k_addr_ = 0x40000000U;
    top_virtual_64k_addr_ = 0x7F000000U;
    virtual_reservations_.clear();
    next_phys_addr_ = 0x41000000U;
    next_data_addr_ = 0x30000000U;
    next_handle_ = 0x100U;
    empty_content_enumerators_.clear();
    next_thread_id_ = 2U;
    next_tls_slot_ = 0U;
    next_dyn_thunk_ = 0U;
    xam_lib_idx_ = 1U;
    tls_values_.clear();
    threads_.clear();
    events_.clear();
    semaphores_.clear();
    audio_clients_.clear();
    loaded_modules_.clear();
    exec_regions_.clear();
    trace_ring_.clear();
    gpu_diagnostics_.clear();
    file_read_counts_.clear();
    gpu_ring_phys_ptr_ = 0;
    gpu_ring_size_log2_ = 0;
    gpu_ring_read_index_ = 0;
    gpu_rptr_writeback_phys_ = 0;
    xenos_gpu_.reset();
    audio_client_infos_.clear();
    gpu_irq_cb_ = 0;
    gpu_irq_user_data_ = 0;
    gpu_irq_thread_id_ = 0;
    sha256_contexts_.clear();
    sha1_contexts_.clear();
}

bool XenonKernel::is_executable_address(uint32_t addr) const noexcept {
    if ((addr & 3U) != 0) {
        return false;
    }
    for (const auto& r : exec_regions_) {
        if (addr >= r.start && addr < r.end) {
            return true;
        }
    }
    return false;
}

void XenonKernel::register_exec_region(uint32_t start, uint32_t end, uint32_t characteristics,
                                       const std::string& module_name, const std::string& section_name) {
    if (end <= start) {
        return;
    }
    exec_regions_.push_back({start, end, characteristics, module_name, section_name});
}

std::string XenonKernel::describe_address(uint32_t addr) const {
    for (const auto& r : exec_regions_) {
        if (addr >= r.start && addr < r.end) {
            return r.module_name + "!" + r.section_name + " (executable)";
        }
    }
    for (const auto& m : loaded_modules_) {
        const uint32_t mbase = m.parsed.info.base_address;
        const uint32_t msize = m.parsed.info.image_size;
        if (addr >= mbase && addr < mbase + msize) {
            for (const auto& s : m.sections) {
                if (addr >= s.virtual_address && addr < s.virtual_address + s.virtual_size) {
                    return m.name + "!" + s.name + " (non-executable)";
                }
            }
            return m.name + " (non-executable/header)";
        }
    }
    return "unmapped/outside-executable-regions";
}

void XenonKernel::register_module_sections(const std::string& module_name, const Xex2Parsed& xex,
                                           const GuestMemory& mem, std::vector<Xex2SectionInfo>& out_sections) {
    out_sections.clear();
    const uint32_t base = xex.info.base_address != 0 ? xex.info.base_address : 0x82000000U;
    parse_pe_sections_from_memory(mem, base, out_sections);
    bool any_exec = false;
    for (const auto& sec : out_sections) {
        if (sec.executable && sec.virtual_size > 0) {
            register_exec_region(sec.virtual_address, sec.virtual_address + sec.virtual_size,
                                 sec.characteristics, module_name, sec.name);
            any_exec = true;
        }
    }
    if (!any_exec && xex.info.image_size > 0) {
        register_exec_region(base, base + xex.info.image_size, 0x20000020U, module_name, "<image>");
    }
}

void XenonKernel::dump_recent_calls() const {
    std::fprintf(stderr, "=== Last %zu kernel calls ===\n", recent_calls_.size());
    for (const auto& c : recent_calls_) {
        std::fprintf(stderr, "  [T%u PC=0x%08X LR=0x%08X] %s!0x%04X r3=0x%08X r4=0x%08X r5=0x%08X\n",
                     c.tid, c.pc, c.lr, c.lib.c_str(), c.ordinal, c.r3, c.r4, c.r5);
    }
}

#ifdef _WIN32
namespace {
struct WinWaveOutPlayer {
    HWAVEOUT hwo = nullptr;
    static constexpr int kBufCount = 64;
    static constexpr int kSamples = 256;
    WAVEHDR hdrs[kBufCount]{};
    int16_t pcm[kBufCount][kSamples * 2]{};
    int next_buf = 0;
    bool failed = false;
    bool scale_int16_range = false;

    void submit_51_float_be(const uint8_t* raw_bytes) {
        if (failed) return;
        if (!hwo) {
            WAVEFORMATEX wfx{};
            wfx.wFormatTag = WAVE_FORMAT_PCM;
            wfx.nChannels = 2;
            wfx.nSamplesPerSec = 48000;
            wfx.wBitsPerSample = 16;
            wfx.nBlockAlign = 4;
            wfx.nAvgBytesPerSec = 48000 * 4;
            if (waveOutOpen(&hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
                failed = true;
                return;
            }
            for (int i = 0; i < kBufCount; ++i) {
                hdrs[i].lpData = reinterpret_cast<LPSTR>(pcm[i]);
                hdrs[i].dwBufferLength = sizeof(pcm[i]);
                waveOutPrepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
                hdrs[i].dwFlags |= WHDR_DONE;
            }
        }
        WAVEHDR& h = hdrs[next_buf];
        if ((h.dwFlags & WHDR_DONE) == 0) {
            return; // audio ring full, drop frame rather than blocking CPU
        }
        auto read_be_f = [&](int ch, int s) -> float {
            const size_t off = (static_cast<size_t>(ch) * kSamples + static_cast<size_t>(s)) * 4U;
            const uint32_t u = (static_cast<uint32_t>(raw_bytes[off]) << 24) |
                               (static_cast<uint32_t>(raw_bytes[off + 1]) << 16) |
                               (static_cast<uint32_t>(raw_bytes[off + 2]) << 8) |
                               static_cast<uint32_t>(raw_bytes[off + 3]);
            float f = 0.0f;
            std::memcpy(&f, &u, sizeof(float));
            return f;
        };
        int16_t* dst = pcm[next_buf];
        float frame_peak = 0.0f;
        for (int s = 0; s < kSamples; ++s) {
            frame_peak = std::max(frame_peak, std::fabs(read_be_f(0, s)));
            frame_peak = std::max(frame_peak, std::fabs(read_be_f(1, s)));
        }
        if (frame_peak > 2.0f) scale_int16_range = true;
        const float gain = scale_int16_range ? (1.0f / 32768.0f) : 1.0f;
        for (int s = 0; s < kSamples; ++s) {
            const float fl = read_be_f(0, s) * gain;
            const float fr = read_be_f(1, s) * gain;
            const float fc = read_be_f(2, s) * gain;
            const float sl = read_be_f(4, s) * gain;
            const float sr = read_be_f(5, s) * gain;
            const float l = std::clamp(fl + 0.707f * fc + 0.707f * sl, -1.0f, 1.0f);
            const float r = std::clamp(fr + 0.707f * fc + 0.707f * sr, -1.0f, 1.0f);
            dst[s * 2] = static_cast<int16_t>(l * 32767.0f);
            dst[s * 2 + 1] = static_cast<int16_t>(r * 32767.0f);
        }
        waveOutWrite(hwo, &h, sizeof(WAVEHDR));
        next_buf = (next_buf + 1) % kBufCount;
    }
};
WinWaveOutPlayer g_wave_out;
} // namespace
#endif

void XenonKernel::record_cpu_pc_sample(uint32_t pc) {
    ++cpu_pc_samples_[pc];
}

void XenonKernel::dump_cpu_pc_samples() {
    if (cpu_pc_samples_.empty()) return;
    std::vector<std::pair<uint32_t, uint64_t>> hottest(cpu_pc_samples_.begin(), cpu_pc_samples_.end());
    std::partial_sort(hottest.begin(), hottest.begin() + std::min<size_t>(8U, hottest.size()), hottest.end(),
        [](const auto& a, const auto& b) { return a.second > b.second; });
    std::fprintf(stderr, "[CPU-HOT-PC]");
    for (size_t i = 0; i < std::min<size_t>(8U, hottest.size()); ++i)
        std::fprintf(stderr, " %08X:%llu", hottest[i].first, static_cast<unsigned long long>(hottest[i].second));
    std::fprintf(stderr, "\n");
    cpu_pc_samples_.clear();
}

std::atomic<uint32_t> g_diag_vd_cnt{0};

void XenonKernel::tick_audio_callbacks(GuestMemory& mem) {
    {
        static uint32_t last_seen_vd = 0U;
        static auto last_vd_t = std::chrono::steady_clock::now();
        extern std::atomic<uint32_t> g_diag_vd_cnt;
        const uint32_t cur_vd = g_diag_vd_cnt.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        if (cur_vd != last_seen_vd) {
            last_seen_vd = cur_vd;
            last_vd_t = now;
        } else if (cur_vd >= 1200U && std::chrono::duration_cast<std::chrono::seconds>(now - last_vd_t).count() >= 8) {
            last_vd_t = now;
            std::fprintf(stderr, "[STALL-DIAG] vd=%u threads=%zu\n", cur_vd, threads_.size());
            for (const auto& t : threads_) {
                if (!t.terminated) {
                    std::fprintf(stderr, "  T%u wait=%d susp=%d pc=0x%08X lr=0x%08X r3=0x%08X\n",
                                 t.thread_id, t.waiting ? 1 : 0, t.suspended ? 1 : 0,
                                 t.cpu.pc, static_cast<uint32_t>(t.cpu.lr), static_cast<uint32_t>(t.cpu.gpr[3]));
                    if (!t.waiting && !t.suspended) {
                        uint32_t sp = static_cast<uint32_t>(t.cpu.gpr[1]);
                        std::fprintf(stderr, "    stack:");
                        for (int f = 0; f < 10 && sp != 0U; ++f) {
                            uint32_t next_sp = 0U, saved_lr = 0U;
                            if (!mem.read_be32(sp, next_sp) || next_sp <= sp || next_sp - sp > 0x10000U) break;
                            mem.read_be32(next_sp - 8U, saved_lr);
                            std::fprintf(stderr, " 0x%08X", saved_lr);
                            sp = next_sp;
                        }
                        std::fprintf(stderr, "\n");
                        if (t.thread_id == 18U) {
                            const uint32_t dev = (static_cast<uint32_t>(t.cpu.gpr[31]) == 0x4015D580U)
                                ? 0x4015D580U
                                : ((static_cast<uint32_t>(t.cpu.gpr[29]) == 0x4015D580U) ? 0x4015D580U : 0x4015D580U);
                            uint32_t p11024 = 0U, f0 = 0U, f4 = 0U;
                            mem.read_be32(dev + 11024U, p11024);
                            if (p11024) { mem.read_be32(p11024, f0); mem.read_be32(p11024 + 4U, f4); }
                            std::fprintf(stderr, "    T18 fence: r29=0x%08X r30=0x%08X r31=0x%08X p11024=0x%08X [0]=0x%08X [4]=0x%08X rptr=%u wb_phys=0x%08X\n",
                                         static_cast<uint32_t>(t.cpu.gpr[29]), static_cast<uint32_t>(t.cpu.gpr[30]),
                                         static_cast<uint32_t>(t.cpu.gpr[31]), p11024, f0, f4, gpu_ring_read_index_, gpu_rptr_writeback_phys_);
                        }
                    }
                }
            }
        }
    }
    if (gpu_irq_cb_ != 0U && gpu_irq_thread_id_ != 0U) {
        static auto last_vblank = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_vblank >= std::chrono::microseconds(16667)) {
            last_vblank = now;
            dispatch_gpu_interrupt(mem, 0U);
        }
    }
    if (audio_client_infos_.empty()) return;
    const uint32_t ret_stub = 0x3100FFE0U;
    for (const auto& ac : audio_client_infos_) {
        if (!ac.callback || !ac.thread_id) continue;
        for (auto& t : threads_) {
            if (t.thread_id == ac.thread_id && t.waiting && !t.terminated && t.cpu.pc == ret_stub) {
                t.cpu.pc = ac.callback;
                t.cpu.lr = ret_stub;
                t.cpu.gpr[3] = ac.context;
                t.cpu.gpr[1] = t.stack_base + t.stack_size - 0x40U;
                mem.write_be32(static_cast<uint32_t>(t.cpu.gpr[1]), 0U);
                t.waiting = false;
                break;
            }
        }
    }
}

void XenonKernel::tick_xma_contexts(GuestMemory& mem) {
    if (timestamp_bundle_addr_ != 0U) {
        const auto now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        const uint64_t ticks_100ns = now_ms * 10000ULL;
        const uint64_t sys_time = 130000000000000000ULL + ticks_100ns;
        mem.write_be32(timestamp_bundle_addr_ + 0x00U, static_cast<uint32_t>(ticks_100ns >> 32));
        mem.write_be32(timestamp_bundle_addr_ + 0x04U, static_cast<uint32_t>(ticks_100ns));
        mem.write_be32(timestamp_bundle_addr_ + 0x08U, static_cast<uint32_t>(sys_time >> 32));
        mem.write_be32(timestamp_bundle_addr_ + 0x0CU, static_cast<uint32_t>(sys_time));
        mem.write_be32(timestamp_bundle_addr_ + 0x10U, static_cast<uint32_t>((now_ms & 0xFFFFFFFFULL) | 1U));
    }
    if (xma_pool_base_ == 0U || xma_pool_used_.empty()) return;
    for (uint32_t i = 0; i < xma_pool_used_.size(); ++i) {
        if (xma_pool_used_[i] == 0U) continue;
        const uint32_t ctx_ptr = xma_pool_base_ + i * 64U;
        uint32_t dw0 = 0, dw1 = 0, dw7 = 0, dw9 = 0;
        if (!mem.read_be32(ctx_ptr + 0x00, dw0) ||
            !mem.read_be32(ctx_ptr + 0x04, dw1) ||
            !mem.read_be32(ctx_ptr + 0x1C, dw7) ||
            !mem.read_be32(ctx_ptr + 0x24, dw9)) {
            continue;
        }
        const uint32_t in0_valid = (dw0 >> 20) & 1U;
        const uint32_t in1_valid = (dw0 >> 21) & 1U;
        const uint32_t out_valid = (dw1 >> 31) & 1U;
        const uint32_t out_blocks = (dw0 >> 22) & 0x1FU;
        const uint32_t write_off = (dw0 >> 27) & 0x1FU;
        const uint32_t read_off = dw9 & 0x1FU;
        if ((in0_valid || in1_valid) && out_valid && out_blocks > 1U && write_off == read_off) {
            const uint32_t next_write = (read_off + out_blocks - 1U) % out_blocks;
            uint32_t out_va = dw7;
            if (out_va != 0U && !mem.is_mapped(out_va)) {
                if (mem.is_mapped(out_va | 0x40000000U)) out_va |= 0x40000000U;
                else if (mem.is_mapped(out_va | 0x80000000U)) out_va |= 0x80000000U;
            }
            if (out_va != 0U && mem.is_mapped(out_va)) {
                uint8_t zeros[256]{};
                for (uint32_t b = 0; b < out_blocks; ++b) {
                    mem.write_bytes(out_va + b * 256U, zeros, 256U);
                }
            }
            dw0 = (dw0 & ~((1U << 20) | (1U << 21) | (0x1FU << 27))) | (next_write << 27);
            mem.write_be32(ctx_ptr + 0x00, dw0);
            static int xma_tick_log = 0;
            if (xma_tick_log < 5) {
                ++xma_tick_log;
                std::fprintf(stderr, "[XMA-TICK] #%d ctx=0x%08X blocks=%u ro=%u -> wo=%u out_va=0x%08X\n",
                             xma_tick_log, ctx_ptr, out_blocks, read_off, next_write, out_va);
            }
        }
    }
}

void XenonKernel::dispatch_gpu_interrupt(GuestMemory& mem, uint32_t source) {
    if (!gpu_irq_cb_ || !gpu_irq_thread_id_) return;
    const uint32_t ret_stub = 0x3100FFE0U;
    for (auto& t : threads_) {
        if (t.thread_id == gpu_irq_thread_id_ && !t.terminated) {
            if (t.waiting) {
                if (source == 0U) {
                    mem.write_be32(0x7FC86544U, 1U);
                }
                t.cpu.pc = gpu_irq_cb_;
                t.cpu.lr = ret_stub;
                t.cpu.gpr[3] = source;
                t.cpu.gpr[4] = gpu_irq_user_data_;
                t.cpu.gpr[1] = t.stack_base + t.stack_size - 0x40U;
                mem.write_be32(static_cast<uint32_t>(t.cpu.gpr[1]), 0U);
                t.waiting = false;
            } else {
                pending_gpu_irq_mask_ |= (1U << (source & 31U));
            }
            break;
        }
    }
}

void XenonKernel::process_gpu_mmio_write(uint32_t address, uint32_t value, uint32_t pc,
                                         uint32_t lr, uint32_t thread_id, GuestMemory& mem) {
    if (address < 0x7FC80000U || address >= 0x7FC90000U ||
        ((address & 0xFFFFU) / 4U) != 0x01C5U || gpu_ring_phys_ptr_ == 0 ||
        gpu_ring_size_log2_ > 26U) {
        return;
    }

    const uint32_t dword_count = 1U << (gpu_ring_size_log2_ + 1U);
    if (dword_count == 0) return;
    last_gpu_wptr_ns_ = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint32_t write_index = value % dword_count;
    if (g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1260U) {
        static int wptr_log = 0;
        static int wptr_log2 = 0;
        const uint32_t vd_now = g_diag_vd_cnt.load(std::memory_order_relaxed);
        if (wptr_log < 15 || (vd_now >= 1290U && wptr_log2 < 20)) {
            if (vd_now >= 1290U) ++wptr_log2;
            else ++wptr_log;
            std::fprintf(stderr, "[GPU-WPTR] vd=%u rptr=%u wptr=%u dword_cnt=%u T%u\n",
                         vd_now, gpu_ring_read_index_, write_index, dword_count, thread_id);
        }
    }
    gpu_diagnostics_.record({"ring_wptr", pc, lr, gpu_ring_phys_ptr_, value,
                             gpu_ring_read_index_, write_index, thread_id});

    const auto resolve_gpu_address = [&mem](uint32_t guest_address) {
        if (mem.is_mapped(guest_address)) return guest_address;
        const uint32_t aliases[] = {guest_address | 0x40000000U,
                                    guest_address | 0x80000000U,
                                    guest_address | 0xC0000000U};
        for (uint32_t alias : aliases) if (mem.is_mapped(alias)) return alias;
        return 0U;
    };
    const uint32_t ring_base = resolve_gpu_address(gpu_ring_phys_ptr_);
    if (ring_base == 0) {
        gpu_diagnostics_.record({"ring_unmapped", pc, lr, gpu_ring_phys_ptr_,
                                 dword_count * 4U, gpu_ring_phys_ptr_ | 0x40000000U,
                                 gpu_ring_phys_ptr_ | 0x80000000U, thread_id});
        return;
    }

    uint32_t total_budget = 1U << 20;
    auto scan_packets = [&](auto&& self, uint32_t buffer_base, uint32_t buffer_dwords,
                            uint32_t read_index, uint32_t end_index, bool wraps,
                            uint32_t depth) -> uint32_t {
        if (depth > 8U || buffer_dwords == 0) return read_index;
        while (read_index != end_index && total_budget != 0) {
            uint32_t header = 0;
            const uint32_t header_address = buffer_base + read_index * 4U;
            if (!mem.read_be32(header_address, header)) {
                gpu_diagnostics_.record({"ring_read_fault", pc, lr, header_address,
                                         header, read_index, end_index, thread_id});
                break;
            }

            const uint32_t type = header >> 30;
            uint32_t payload_count = 0;
            uint32_t opcode = 0;
            if (type == 0U || type == 3U) {
                payload_count = ((header >> 16) & 0x3FFFU) + 1U;
                if (type == 3U) opcode = (header >> 8) & 0xFFU;
            } else if (type == 1U) {
                payload_count = 1U;
            }
            const uint32_t packet_dwords = 1U + payload_count;
            const uint32_t available = wraps
                ? (end_index + buffer_dwords - read_index) % buffer_dwords
                : end_index - read_index;
            if (packet_dwords > available || packet_dwords > total_budget) {
                const uint32_t vd_now = g_diag_vd_cnt.load(std::memory_order_relaxed);
                if (vd_now >= 1308U) {
                    static int part_log2 = 0;
                    if (++part_log2 <= 8) {
                        std::fprintf(stderr, "[GPU-PARTIAL-2] vd=%u rptr=%u end=%u pkt=%u avail=%u hdr=0x%08X depth=%u\n",
                                     vd_now, read_index, end_index, packet_dwords, available, header, depth);
                    }
                }
                if (g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1263U) {
                    static int part_log = 0;
                    if (++part_log <= 3) {
                        std::fprintf(stderr, "[GPU-PARTIAL] vd=%u rptr=%u end=%u pkt=%u avail=%u hdr=0x%08X depth=%u\n",
                                     g_diag_vd_cnt.load(std::memory_order_relaxed),
                                     read_index, end_index, packet_dwords, available, header, depth);
                        const uint32_t dump_n = std::min<uint32_t>(end_index, 170U);
                        for (uint32_t di = 0; di < dump_n; ++di) {
                            uint32_t dv = 0;
                            mem.read_be32(buffer_base + di * 4U, dv);
                            if ((di % 8U) == 0U) std::fprintf(stderr, "  [%3u]", di);
                            std::fprintf(stderr, " %08X", dv);
                            if ((di % 8U) == 7U || di + 1U == dump_n) std::fprintf(stderr, "\n");
                        }
                    }
                }
                gpu_diagnostics_.record({"pm4_partial", pc, lr, header_address, header,
                                         type, payload_count, thread_id});
                if (depth > 0U) {
                    uint32_t resync = end_index;
                    if (read_index >= 1U) {
                        uint32_t prev_dw = 0;
                        if (mem.read_be32(buffer_base + (read_index - 1U) * 4U, prev_dw) && prev_dw == 0x00001844U) {
                            resync = read_index - 1U;
                        }
                    }
                    if (resync == end_index) {
                        for (uint32_t si = read_index + 1U; si + 3U < end_index; ++si) {
                            uint32_t cand = 0;
                            if (mem.read_be32(buffer_base + si * 4U, cand) &&
                                (cand == 0xC0025800U || cand == 0x00001844U)) {
                                resync = si;
                                break;
                            }
                        }
                    }
                    if (resync < end_index) {
                        read_index = resync;
                        continue;
                    }
                }
                break;
            }

            gpu_diagnostics_.record({"pm4_packet", pc, lr, header_address, header,
                                     type, opcode, thread_id});
            --total_budget;

            if (type == 3U && opcode == 0x3FU && payload_count >= 2U) {
                uint32_t indirect_phys = 0;
                uint32_t indirect_dwords = 0;
                if (mem.read_be32(header_address + 4U, indirect_phys) &&
                    mem.read_be32(header_address + 8U, indirect_dwords)) {
                    indirect_dwords &= 0x000FFFFFU;
                    const uint32_t indirect_base = resolve_gpu_address(indirect_phys);
                    gpu_diagnostics_.record({"pm4_indirect_buffer", pc, lr, indirect_phys,
                                             indirect_dwords, indirect_base, depth + 1U, thread_id});
                    if (g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1263U) {
                        static int ib_cnt = 0;
                        if (++ib_cnt <= 25) {
                            std::fprintf(stderr, "[IB] vd=%u rptr=%u phys=0x%08X dw=%u base=0x%08X\n",
                                         g_diag_vd_cnt.load(std::memory_order_relaxed),
                                         read_index, indirect_phys, indirect_dwords, indirect_base);
                        }
                    }
                    if (indirect_base && indirect_dwords && indirect_dwords <= total_budget)
                        self(self, indirect_base, indirect_dwords, 0U, indirect_dwords, false, depth + 1U);
                }
            } else if (type == 3U && opcode == 0x3DU && payload_count >= 2U) { // MEM_WRITE
                uint32_t addr_dword = 0;
                if (mem.read_be32(header_address + 4U, addr_dword)) {
                    uint32_t dst_addr = resolve_gpu_address(addr_dword & ~3U);
                    if (dst_addr) {
                        for (uint32_t wi = 1U; wi < payload_count; ++wi) {
                            uint32_t val = 0;
                            if (mem.read_be32(header_address + 4U + wi * 4U, val)) {
                                if (g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1260U &&
                                    ((addr_dword & 0x1FFFFFC0U) == 0x16440000U)) {
                                    static int fw_cnt = 0;
                                    if (++fw_cnt <= 40 || g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1308U) {
                                        std::fprintf(stderr, "[FENCE-WR] vd=%u op=3D dst=0x%08X val=0x%08X depth=%u\n",
                                                     g_diag_vd_cnt.load(std::memory_order_relaxed),
                                                     (addr_dword & ~3U) + (wi - 1U) * 4U, val, depth);
                                    }
                                }
                                mem.write_be32(dst_addr + (wi - 1U) * 4U, val);
                            }
                        }
                    }
                }
            } else if (type == 3U && opcode == 0x58U && payload_count >= 3U) { // EVENT_WRITE_SHD
                uint32_t ev_type = 0, addr_dword = 0, val = 0;
                if (mem.read_be32(header_address + 4U, ev_type) && ev_type == 0x00001844U) {
                    // Truncated EVENT_WRITE_SHD header immediately before VdSwap (0x00001844)
                    read_index = wraps ? ((read_index + 1U) % buffer_dwords) : (read_index + 1U);
                    continue;
                }
                if (mem.read_be32(header_address + 8U, addr_dword) &&
                    mem.read_be32(header_address + 12U, val)) {
                    uint32_t dst_addr = resolve_gpu_address(addr_dword & ~3U);
                    if (dst_addr) {
                        if (g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1260U &&
                            ((addr_dword & 0x1FFFFFC0U) == 0x16440000U)) {
                            static int fw_cnt2 = 0;
                            if (++fw_cnt2 <= 40 || g_diag_vd_cnt.load(std::memory_order_relaxed) >= 1308U) {
                                std::fprintf(stderr, "[FENCE-WR] vd=%u op=58 dst=0x%08X val=0x%08X depth=%u\n",
                                             g_diag_vd_cnt.load(std::memory_order_relaxed), addr_dword & ~3U, val, depth);
                            }
                        }
                        mem.write_be32(dst_addr, val);
                    }
                }
            } else if (type == 0U || type == 3U) {
                const uint32_t safe_count = std::min<uint32_t>(payload_count, 512U);
                uint32_t payload_buf[512];
                for (uint32_t pi = 0; pi < safe_count; ++pi) {
                    const uint32_t dw_idx = wraps ? ((read_index + 1U + pi) % buffer_dwords) : (read_index + 1U + pi);
                    uint32_t val = 0;
                    mem.read_be32(buffer_base + dw_idx * 4U, val);
                    payload_buf[pi] = val;
                }
                if (type == 0U) {
                    xenos_gpu_.write_type0(header & 0x7FFFU, ((header >> 15) & 1U) != 0U, payload_buf, safe_count, mem);
                } else {
                    if (opcode == 0x54U) { // PM4_INTERRUPT
                        dispatch_gpu_interrupt(mem, 1U);
                    }
                    xenos_gpu_.execute_type3(static_cast<uint8_t>(opcode), payload_buf, safe_count, mem);
                }
            }

            if (wraps) read_index = (read_index + packet_dwords) % buffer_dwords;
            else read_index += packet_dwords;
            total_budget -= packet_dwords - 1U;
        }
        return read_index;
    };

    gpu_ring_read_index_ = scan_packets(scan_packets, ring_base, dword_count,
                                         gpu_ring_read_index_, write_index, true, 0U);
    if (gpu_rptr_writeback_phys_ != 0U) {
        if (uint32_t wb_addr = resolve_gpu_address(gpu_rptr_writeback_phys_)) {
            mem.write_be32(wb_addr, gpu_ring_read_index_);
        }
    }
}

void XenonKernel::init_main_thread(GuestMemory& mem, uint32_t entry_point, uint32_t stack_size) {
    threads_.clear();
    const uint32_t sz = stack_size != 0 ? stack_size : 0x10000U;
    GuestThread main_t{};
    main_t.handle = next_handle_++;
    main_t.thread_id = 1U;
    main_t.stack_base = 0x70000000U;
    main_t.stack_size = sz;
    init_thread_cpu(main_t.cpu, mem, entry_point, 0x70000000U, sz, 0x70100000U, 1U);
    uint32_t tls_sz = std::max<uint32_t>(tls_info_.data_size, 0x10000U);
    uint32_t tls_addr = 0x70200000U;
    mem.allocate_range(tls_addr, tls_sz);
    if (tls_info_.raw_data_address && tls_info_.raw_data_size > 0) {
        std::vector<uint8_t> raw_tls(tls_info_.raw_data_size);
        if (mem.read_bytes(tls_info_.raw_data_address, raw_tls.data(), tls_info_.raw_data_size)) {
            mem.write_bytes(tls_addr, raw_tls.data(), tls_info_.raw_data_size);
        }
    }
    mem.write_be32(0x70100000U + 0x00, tls_addr);
    threads_.push_back(main_t);
}

void XenonKernel::resolve_imports(const Xex2Parsed& xex, GuestMemory& mem) {
    reset();
    resources_ = xex.resources;
    tls_info_ = xex.tls_info;

    constexpr uint32_t kKernelDataBase = 0x30000000U;
    mem.allocate_range(kKernelDataBase, 0x100000U);
    mem.allocate_range(0x31000000U, 0x10000U); // Dynamic XexGetProcedureAddress thunks
    register_exec_region(0x31000000U, 0x31010000U, 0x20000020U, "hle", "<dyn_thunks>");
    next_data_addr_ = kKernelDataBase;

    // Hardware MMIO Ranges: Xenos GPU (0x7FC80000) and APU/XMA (0x7FEA0000)
    mem.allocate_range(0x7FC80000U, 0x10000U);
    mem.allocate_range(0x7FEA0000U, 0x10000U);
    // Standard Xenos GPU registers
    mem.write_be32(0x7FC80000U + 0x0F00U * 4, 0x08100748U); // RB_EDRAM_TIMING
    mem.write_be32(0x7FC80000U + 0x0F01U * 4, 0x0000200EU); // RB_BC_CONTROL
    mem.write_be32(0x7FC80000U + 0x194CU * 4, 0x000002D0U); // R500_D1MODE_V_COUNTER (720)
    mem.write_be32(0x7FC80000U + 0x1951U * 4, 0x00000001U); // vblank interrupt status
    mem.write_be32(0x7FC80000U + 0x1961U * 4, 0x050002D0U); // AVIVO_D1MODE_VIEWPORT_SIZE (1280x720)

    std::vector<Xex2SectionInfo> main_sections;
    register_module_sections("default.xex", xex, mem, main_sections);
    std::vector<uint32_t> main_exports;
    if (xex.export_table_addr != 0U) {
        uint32_t count = 0;
        uint32_t base = 0;
        mem.read_be32(xex.export_table_addr + 0x24U, count);
        mem.read_be32(xex.export_table_addr + 0x28U, base);
        main_exports.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t off = 0;
            if (mem.read_be32(xex.export_table_addr + 0x2CU + i * 4U, off))
                main_exports[i] = off + (xex.info.base_address & 0xFFFF0000U);
        }
        std::fprintf(stderr, "[XEX-EXPORTS] default.xex base=%u count=%u\n", base, count);
    }
    loaded_modules_.push_back({0x30008180U, "default.xex", xex, std::move(main_sections), std::move(main_exports)});

    resolve_module_imports(xex, mem);
}

void XenonKernel::resolve_module_imports(const Xex2Parsed& xex, GuestMemory& mem) {
    for (const auto& lib_name : xex.import_libraries) {
        if (std::find(lib_names_.begin(), lib_names_.end(), lib_name) == lib_names_.end()) {
            lib_names_.push_back(lib_name);
        }
    }

    for (size_t i = 0; i < lib_names_.size(); ++i) {
        if (lib_names_[i] == "xam.xex") {
            xam_lib_idx_ = static_cast<uint8_t>(i);
        }
    }

    for (size_t lib_idx = 0; lib_idx < xex.import_tables.size(); ++lib_idx) {
        const auto& tbl = xex.import_tables[lib_idx];
        // Find matching index in lib_names_
        uint8_t resolved_lib_idx = static_cast<uint8_t>(lib_idx);
        for (size_t i = 0; i < lib_names_.size(); ++i) {
            if (lib_names_[i] == tbl.name) {
                resolved_lib_idx = static_cast<uint8_t>(i);
                break;
            }
        }

        for (uint32_t va : tbl.records) {
            uint32_t raw = 0;
            if (!mem.read_be32(va, raw)) {
                continue;
            }
            const uint8_t rec_type = static_cast<uint8_t>((raw >> 24) & 0xFFU);
            const uint16_t ordinal = static_cast<uint16_t>(raw & 0xFFFFU);

            if (rec_type == 0) {
                // Data / variable import
                const uint32_t data_addr = next_data_addr_;
                next_data_addr_ += 0x100U;
                if (!mem.is_mapped(data_addr)) {
                    mem.allocate_range(data_addr & ~0xFFFFU, 0x10000U);
                }
                if (ordinal == 0x0156U) {
                    // XboxHardwareInfo: flags (0x20000000 = 64MB? or retail 0x00000000), num_cpus = 6
                    mem.write_be32(data_addr + 0x00, 0x00000000U);
                    mem.write_be32(data_addr + 0x04, 0x00000006U);
                } else if (ordinal == 0x0193U) {
                    // XexExecutableModuleHandle -> PLDR_DATA_TABLE_ENTRY (with XexHeaderBase at +0x58)
                    mem.write_be32(data_addr + 0x00U, data_addr + 0x10U);
                    mem.write_be32(data_addr + 0x10U + 0x58U, data_addr + 0x80U);
                    mem.write_be32(data_addr + 0x80U, 0x58455832U); // "XEX2"
                } else if (ordinal == 0x0158U) {
                    // XboxKrnlVersion: major=2, minor=0, build=17559, qfe=0
                    mem.write_be32(data_addr + 0x00, (2U << 16) | 0U);
                    mem.write_be32(data_addr + 0x04, (17559U << 16) | 0U);
                } else if (ordinal == 0x01C0U) {
                    // VdGpuClockInMHz: 500 MHz
                    mem.write_be32(data_addr + 0x00, 500U);
                } else if (ordinal == 0x026BU) {
                    // VdHSIOTrainCount: 1
                    mem.write_be32(data_addr + 0x00, 1U);
                } else if (ordinal == 0x00ADU) {
                    // KeTimeStampBundle
                    timestamp_bundle_addr_ = data_addr;
                    mem.write_be32(data_addr + 0x10U, 1U);
                }
                mem.write_be32(va, data_addr);
            } else if (rec_type == 1) {
                // Function thunk import -> encode custom opcode 1: (1 << 26) | (lib << 16) | ordinal
                const uint32_t trap_insn = (1U << 26) | (static_cast<uint32_t>(resolved_lib_idx) << 16) | ordinal;
                mem.write_be32(va, trap_insn);
            }
        }
    }
}

bool XenonKernel::handle_thunk(uint8_t lib_index, uint16_t ordinal, GuestThread& thread, GuestMemory& mem, bool& out_yield, std::string& out_detail) {
    out_yield = false;
    XenonCpuState& cpu = thread.cpu;
    const std::string lib = (lib_index < lib_names_.size()) ? lib_names_[lib_index] : "unknown";

    if (recent_calls_.size() >= 25) {
        recent_calls_.erase(recent_calls_.begin());
    }
    recent_calls_.push_back({
        thread.thread_id,
        cpu.pc,
        static_cast<uint32_t>(cpu.lr),
        lib,
        ordinal,
        static_cast<uint32_t>(cpu.gpr[3]),
        static_cast<uint32_t>(cpu.gpr[4]),
        static_cast<uint32_t>(cpu.gpr[5])
    });
    trace_ring_.push(thread.thread_id, cpu.pc, static_cast<uint32_t>(cpu.lr), ordinal, lib);

    if (lib == "xboxkrnl.exe") {
        switch (ordinal) {
        case 0x0310: { // XeCryptSha256Init(PXECRYPT_SHA256_STATE pState)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            Sha256Ctx ctx;
            sha256_init(&ctx);
            sha256_contexts_[state_ptr] = ctx;
            if (state_ptr) {
                // Standard initial words
                for (int i = 0; i < 8; ++i) {
                    mem.write_be32(state_ptr + 8 + i * 4, ctx.state[i]);
                }
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0310, "XeCryptSha256Init", "void(PXECRYPT_SHA256_STATE)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0311: { // XeCryptSha256Update(pState, pbIn, cbIn)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t data_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t len       = static_cast<uint32_t>(cpu.gpr[5]);
            if (len > 0) {
                std::vector<uint8_t> buf(len);
                if (mem.read_bytes(data_ptr, buf.data(), len)) {
                    sha256_update(&sha256_contexts_[state_ptr], buf.data(), len);
                }
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0311, "XeCryptSha256Update", "void(PXECRYPT_SHA256_STATE, const BYTE*, DWORD)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, data_ptr, len, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0312: { // XeCryptSha256Final(pState, pbOut)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_ptr   = static_cast<uint32_t>(cpu.gpr[4]);
            uint8_t digest[32]{};
            sha256_final(&sha256_contexts_[state_ptr], digest);
            if (out_ptr) {
                mem.write_bytes(out_ptr, digest, 32);
            }
            sha256_contexts_.erase(state_ptr);
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0312, "XeCryptSha256Final", "void(PXECRYPT_SHA256_STATE, BYTE*)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, out_ptr, 0, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0313: { // XeCryptSha256(pbIn1, cbIn1, pbIn2, cbIn2, pbIn3, cbIn3, pbOut, cbOut)
            const uint32_t in_ptrs[3] = {
                static_cast<uint32_t>(cpu.gpr[3]),
                static_cast<uint32_t>(cpu.gpr[5]),
                static_cast<uint32_t>(cpu.gpr[7])
            };
            const uint32_t in_lens[3] = {
                static_cast<uint32_t>(cpu.gpr[4]),
                static_cast<uint32_t>(cpu.gpr[6]),
                static_cast<uint32_t>(cpu.gpr[8])
            };
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[9]);
            const uint32_t out_len = static_cast<uint32_t>(cpu.gpr[10]);
            Sha256Ctx ctx;
            sha256_init(&ctx);
            for (size_t i = 0; i < 3; ++i) {
                if (in_ptrs[i] != 0 && in_lens[i] > 0 && in_lens[i] <= 0x01000000U) {
                    std::vector<uint8_t> buf(in_lens[i]);
                    if (mem.read_bytes(in_ptrs[i], buf.data(), in_lens[i])) {
                        sha256_update(&ctx, buf.data(), in_lens[i]);
                    }
                }
            }
            uint8_t digest[32]{};
            sha256_final(&ctx, digest);
            if (out_ptr != 0 && out_len > 0) {
                const uint32_t to_write = std::min<uint32_t>(out_len, 32U);
                mem.write_bytes(out_ptr, digest, to_write);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0313, "XeCryptSha256",
                "void(const BYTE*, DWORD, const BYTE*, DWORD, const BYTE*, DWORD, BYTE*, DWORD)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {in_ptrs[0], in_lens[0], in_ptrs[1], in_lens[1], in_ptrs[2], in_lens[2], out_ptr, out_len},
                0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x000D: { // ExCreateThread(PHANDLE, stack_size, LPDWORD tid, xapi_startup, start_addr, start_ctx, flags)
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t stack_sz   = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t tid_ptr    = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t startup    = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t start_addr = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t start_ctx  = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t flags      = static_cast<uint32_t>(cpu.gpr[9]);

            if (stack_sz == 0) stack_sz = 0x10000U;
            stack_sz = (stack_sz + 0xFFFFU) & ~0xFFFFU;

            const uint32_t tid = next_thread_id_++;
            const uint32_t h = next_handle_++;
            const uint32_t stack_base = 0x71000000U + tid * 0x00100000U;
            const uint32_t pcr_addr   = 0x70100000U + tid * 0x1000U;

            GuestThread gt{};
            gt.handle = h;
            gt.thread_id = tid;
            gt.stack_base = stack_base;
            gt.stack_size = stack_sz;
            init_thread_cpu(gt.cpu, mem, startup ? startup : start_addr, stack_base, stack_sz, pcr_addr, tid);
            uint32_t tls_sz = std::max<uint32_t>(tls_info_.data_size, 0x10000U);
            uint32_t tls_addr = 0x70200000U + tid * 0x20000U;
            mem.allocate_range(tls_addr, tls_sz);
            if (tls_info_.raw_data_address && tls_info_.raw_data_size > 0) {
                std::vector<uint8_t> raw_tls(tls_info_.raw_data_size);
                if (mem.read_bytes(tls_info_.raw_data_address, raw_tls.data(), tls_info_.raw_data_size)) {
                    mem.write_bytes(tls_addr, raw_tls.data(), tls_info_.raw_data_size);
                }
            }
            mem.write_be32(pcr_addr + 0x00, tls_addr);
            if (startup != 0) {
                gt.cpu.gpr[3] = start_addr;
                gt.cpu.gpr[4] = start_ctx;
            } else {
                gt.cpu.gpr[3] = start_ctx;
                gt.cpu.gpr[4] = 0;
            }
            gt.suspended = (flags & 1U) != 0;
            threads_.push_back(gt);

            if (handle_ptr) mem.write_be32(handle_ptr, h);
            if (tid_ptr) mem.write_be32(tid_ptr, tid);
            std::fprintf(stderr, "[THREAD] ExCreateThread T%u -> T%u handle=0x%X entry=0x%08X arg1=0x%08X arg2=0x%08X susp=%d\n",
                         thread.thread_id, tid, h, gt.cpu.pc, start_addr, start_ctx, gt.suspended ? 1 : 0);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0010: { // ExGetXConfigSetting(category, setting, buffer, buffer_size, required_size*)
            uint32_t buf_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t buf_sz  = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t req_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            if (buf_ptr && buf_sz > 0 && buf_sz <= 256) {
                std::vector<uint8_t> zeros(buf_sz, 0);
                mem.write_bytes(buf_ptr, zeros.data(), buf_sz);
            }
            if (req_ptr) mem.write_be32(req_ptr, buf_sz ? buf_sz : 4U);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0015: { // ExRegisterTitleTerminateNotification(PTITLE_TERMINATE_NOTIFICATION, BOOLEAN Register)
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0015, "ExRegisterTitleTerminateNotification",
                "void(PTITLE_TERMINATE_NOTIFICATION, BOOLEAN)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]), 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x0015)"
            });
            return true;
        }
        case 0x0019: { // ExTerminateThread
            std::fprintf(stderr, "[THREAD] ExTerminateThread T%u (handle=0x%X) at PC=0x%08X LR=0x%08X r3=0x%08X\n",
                         thread.thread_id, thread.handle, cpu.pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]));
            thread.terminated = true;
            out_yield = true;
            return true;
        }
        case 0x0081: { // KeQueryBasePriorityThread(PKTHREAD Thread)
            uint32_t kthread_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            int32_t prio = thread.base_priority;
            if (kthread_ptr != 0) {
                for (const auto& t : threads_) {
                    if (t.handle == kthread_ptr) {
                        prio = t.base_priority;
                        break;
                    }
                }
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0081, "KeQueryBasePriorityThread",
                "LONG(PKTHREAD Thread)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {kthread_ptr, 0, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via caller cmpwi r3, 16 -> li r31, 15 clamp"
            });
            cpu.gpr[3] = static_cast<uint64_t>(static_cast<int64_t>(prio));
            return true;
        }
        case 0x0083: { // KeQueryPerformanceFrequency() -> ULONGLONG
            cpu.gpr[3] = 50000000ULL; // 50 MHz Xenon timebase
            return true;
        }
        case 0x0084: { // Do not clobber stack beyond r3
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x006F: { // KeInitializeDpc(PRKDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine, PVOID DeferredContext)
            uint32_t dpc = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t routine = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t context = static_cast<uint32_t>(cpu.gpr[5]);
            if (dpc) {
                mem.write_be16(dpc + 0x00, 0x0013U); // Type = 0x13 (DpcObject)
                mem.write_be16(dpc + 0x02, 0x0000U); // Importance = 0, Number = 0
                mem.write_be32(dpc + 0x04, dpc + 0x04); // Flink
                mem.write_be32(dpc + 0x08, dpc + 0x04); // Blink
                mem.write_be32(dpc + 0x0C, routine);    // DeferredRoutine
                mem.write_be32(dpc + 0x10, context);    // DeferredContext
                mem.write_be32(dpc + 0x14, 0U);
                mem.write_be32(dpc + 0x18, 0U);
                mem.write_be32(dpc + 0x1C, 0U);
            }
            std::fprintf(stderr, "[DPC] KeInitializeDpc dpc=0x%08X routine=0x%08X context=0x%08X (LR=0x%08X)\n",
                         dpc, routine, context, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x006F, "KeInitializeDpc",
                "void(PRKDPC, PKDEFERRED_ROUTINE, PVOID)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {dpc, routine, context, 0, 0, 0, 0, 0}, 0, 0, "DPC object initialized"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0070: { // KeInitializeEvent(PRKEVENT Event, EVENT_TYPE Type, BOOLEAN State)
            uint32_t ev_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t type = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t state = static_cast<uint32_t>(cpu.gpr[5]);
            if (ev_ptr) {
                mem.write_be16(ev_ptr + 0x00, static_cast<uint16_t>(type)); // Type (0=Notification, 1=Synchronization)
                mem.write_be16(ev_ptr + 0x02, 0x0004U); // Size
                mem.write_be32(ev_ptr + 0x04, state ? 1U : 0U); // SignalState
                mem.write_be32(ev_ptr + 0x08, ev_ptr + 0x08); // WaitListHead.Flink
                mem.write_be32(ev_ptr + 0x0C, ev_ptr + 0x08); // WaitListHead.Blink
            }
            std::fprintf(stderr, "[EVENT] KeInitializeEvent obj=0x%08X type=%u state=%u (LR=0x%08X)\n",
                         ev_ptr, type, state, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0070, "KeInitializeEvent",
                "void(PRKEVENT, EVENT_TYPE, BOOLEAN)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ev_ptr, type, state, 0, 0, 0, 0, 0}, 0, 0, "Event object initialized"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x007B: { // KeInsertQueueDpc(PRKDPC Dpc, PVOID SystemArgument1, PVOID SystemArgument2)
            uint32_t dpc = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t arg1 = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t arg2 = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t routine = 0, context = 0;
            if (dpc) {
                mem.read_be32(dpc + 0x0CU, routine);
                mem.read_be32(dpc + 0x10U, context);
                mem.write_be32(dpc + 0x14U, arg1);
                mem.write_be32(dpc + 0x18U, arg2);
            }
            static int dpc_ins_log = 0;
            if (dpc_ins_log < 10) {
                ++dpc_ins_log;
                std::fprintf(stderr, "[DPC] KeInsertQueueDpc #%d dpc=0x%08X routine=0x%08X ctx=0x%08X arg1=0x%08X arg2=0x%08X (LR=0x%08X)\n",
                             dpc_ins_log, dpc, routine, context, arg1, arg2, static_cast<uint32_t>(cpu.lr));
            }
            if (routine != 0U) {
                uint8_t krnl_idx = 0;
                for (size_t i = 0; i < lib_names_.size(); ++i) {
                    if (lib_names_[i] == "xboxkrnl.exe") { krnl_idx = static_cast<uint8_t>(i); break; }
                }
                const uint32_t dpc_ret_stub = 0x3100FFA8U;
                mem.allocate_range(0x3100F000U, 0x1000U);
                mem.write_be32(dpc_ret_stub, (1U << 26) | (static_cast<uint32_t>(krnl_idx) << 16) | 0x01F9U);
                dpc_return_lrs_[thread.thread_id].push_back(static_cast<uint32_t>(cpu.lr));
                cpu.pc = routine;
                cpu.lr = dpc_ret_stub;
                cpu.gpr[3] = dpc;
                cpu.gpr[4] = context;
                cpu.gpr[5] = arg1;
                cpu.gpr[6] = arg2;
            } else {
                cpu.gpr[3] = 1;
            }
            return true;
        }
        case 0x009B: { // KeSetCurrentStackPointers(stack_ptr, thread, stack_alloc_base, stack_base, stack_limit)
            const uint32_t stack_ptr        = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t kthread_ptr      = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t stack_alloc_base = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t stack_base       = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t stack_limit      = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t pcr_addr         = static_cast<uint32_t>(cpu.gpr[13]);
            if (kthread_ptr != 0U) {
                mem.write_be32(kthread_ptr + 0x58U, stack_alloc_base);
                mem.write_be32(kthread_ptr + 0x5CU, stack_base);
                mem.write_be32(kthread_ptr + 0x60U, stack_limit);
            }
            if (pcr_addr != 0U) {
                mem.write_be32(pcr_addr + 0x70U, stack_base);
                mem.write_be32(pcr_addr + 0x74U, stack_limit);
            }
            cpu.gpr[1] = stack_ptr;
            return true;
        }
        case 0x008E: { // KeRemoveQueueDpc(PRKDPC Dpc)
            uint32_t dpc = static_cast<uint32_t>(cpu.gpr[3]);
            std::fprintf(stderr, "[DPC] KeRemoveQueueDpc dpc=0x%08X (LR=0x%08X)\n",
                         dpc, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 1; // TRUE: DPC removed
            return true;
        }
        case 0x008F: { // KeResetEvent(PRKEVENT Event)
            uint32_t ev_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t prev_sig = 0;
            if (ev_ptr) {
                mem.read_be32(ev_ptr + 4U, prev_sig);
                mem.write_be32(ev_ptr + 4U, 0U);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x008F, "KeResetEvent",
                "LONG(PRKEVENT Event)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ev_ptr, 0, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x008F) after KeWaitForSingleObject"
            });
            cpu.gpr[3] = prev_sig;
            return true;
        }
        case 0x009D: { // KeSetEvent(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)
            uint32_t ev_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t prev_sig = 0;
            if (ev_ptr) {
                mem.read_be32(ev_ptr + 4U, prev_sig);
                mem.write_be32(ev_ptr + 4U, 1U);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x009D, "KeSetEvent",
                "LONG(PRKEVENT Event, KPRIORITY Increment, BOOLEAN Wait)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ev_ptr, static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]), 0, 0, 0, 0, 0},
                0, 0, "Confirmed via waking T6 from KeWaitForSingleObject(0x83296940)"
            });
            cpu.gpr[3] = prev_sig;
            out_yield = true;
            return true;
        }
        case 0x0099: { // KeSetEvent / KeResetEvent / sync primitive on 0x7000FAE0
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x00B2: { // KfRaiseIrql(KIRQL NewIrql) -> KIRQL
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x00B3: { // KfLowerIrql(KIRQL OldIrql)
            return true;
        }
        case 0x00B4: { // KfReleaseSpinLock(PKSPIN_LOCK SpinLock, KIRQL NewIrql)
            const uint32_t lock_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (lock_ptr) {
                mem.write_be32(lock_ptr, 0U);
            }
            return true;
        }
        case 0x004D: { // KeAcquireSpinLockAtRaisedIrql(PKSPIN_LOCK SpinLock)
            const uint32_t lock_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t val = 0;
            if (lock_ptr && mem.read_be32(lock_ptr, val)) {
                if (val == 0U) {
                    mem.write_be32(lock_ptr, 1U);
                } else {
                    cpu.lr = static_cast<uint64_t>(static_cast<uint32_t>(cpu.lr) - 4U);
                    out_yield = true;
                }
            }
            return true;
        }
        case 0x0089: { // KeReleaseSpinLockFromRaisedIrql(PKSPIN_LOCK SpinLock)
            const uint32_t lock_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (lock_ptr) {
                mem.write_be32(lock_ptr, 0U);
            }
            return true;
        }
        case 0x00AE: { // KeTryToAcquireSpinLockAtRaisedIrql(PKSPIN_LOCK SpinLock)
            const uint32_t lock_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t val = 1U;
            if (lock_ptr && mem.read_be32(lock_ptr, val) && val == 0U) {
                mem.write_be32(lock_ptr, 1U);
                cpu.gpr[3] = 1U;
            } else {
                cpu.gpr[3] = 0U;
            }
            return true;
        }
        case 0x005A: { // KeDelayExecutionThread(WaitMode, Alertable, Interval)
            const uint32_t interval = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t interval_hi = 0;
            uint32_t interval_lo = 0;
            if (interval != 0U) {
                mem.read_be32(interval, interval_hi);
                mem.read_be32(interval + 4U, interval_lo);
            }
            const int64_t raw_interval = static_cast<int64_t>((static_cast<uint64_t>(interval_hi) << 32) | interval_lo);
            if (raw_interval < 0) {
                uint64_t delay_ns = static_cast<uint64_t>(-raw_interval) * 100ULL;
                if (delay_ns > 500000000ULL) delay_ns = 500000000ULL;
                if (delay_ns > 0ULL) {
                    const uint64_t now_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    thread.waiting = true;
                    thread.wait_handle = 0;
                    thread.wait_handles.clear();
                    thread.waiting_critical_section = false;
                    thread.waiting_guest_objects = false;
                    thread.wait_deadline_ns = now_ns + delay_ns;
                }
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x0097: { // KeSetAffinityThread(PKTHREAD Thread, KAFFINITY Affinity)
            cpu.gpr[3] = 1; // previous affinity mask
            return true;
        }
        case 0x0021: { // ExAllocatePool / Pool allocation
            uint32_t sz = std::max<uint32_t>(static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]));
            if (sz == 0 || sz > 0x04000000U) sz = 0x1000U;
            uint32_t addr = next_heap_addr_;
            uint32_t alloc_sz = (sz + 0xFFFFU) & ~0xFFFFU;
            mem.allocate_range(addr, alloc_sz);
            next_heap_addr_ += alloc_sz;
            cpu.gpr[3] = addr;
            return true;
        }
        case 0x0037: { // IoCreateDevice(DriverObject, DeviceExtensionSize, DeviceName, DeviceType, Exclusive, DeviceObject*)
            uint32_t ext_sz      = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t dev_name_p  = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t dev_type    = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t out_dev_ptr = static_cast<uint32_t>(cpu.gpr[8]);

            if (!out_dev_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            const uint32_t total_sz = 0x100U + std::min<uint32_t>(ext_sz, 0x10000U);
            const uint32_t dev_addr = next_heap_addr_;
            next_heap_addr_ += (total_sz + 0xFFU) & ~0xFFU;
            mem.allocate_range(dev_addr, total_sz);
            std::vector<uint8_t> zeros(total_sz, 0);
            mem.write_bytes(dev_addr, zeros.data(), total_sz);
            mem.write_be32(dev_addr + 0x18U, dev_addr + 0x100U); // DeviceExtension
            mem.write_be32(dev_addr + 0x2CU, dev_type);
            mem.write_be32(out_dev_ptr, dev_addr);

            std::string dev_name;
            if (dev_name_p != 0) {
                uint32_t str_buf = 0;
                uint8_t hdr[4]{};
                if (mem.read_bytes(dev_name_p, hdr, 4) && mem.read_be32(dev_name_p + 4U, str_buf)) {
                    dev_name = probe_guest_ascii(mem, str_buf, 128);
                }
            }
            std::fprintf(stderr, "[IO] IoCreateDevice T%u name='%s' type=0x%X ext=0x%X -> dev=0x%08X LR=0x%08X\n",
                         thread.thread_id, dev_name.c_str(), dev_type, ext_sz, dev_addr, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0037, "IoCreateDevice",
                "NTSTATUS(PDRIVER_OBJECT, ULONG, PANSI_STRING, DEVICE_TYPE, BOOLEAN, PDEVICE_OBJECT*)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), ext_sz, dev_name_p, dev_type, static_cast<uint32_t>(cpu.gpr[7]), out_dev_ptr, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x0037)"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x003C: { // IoDismountVolumeByFileHandle(HANDLE FileHandle)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            if (!vfs_.is_valid_handle(handle)) {
                cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                return true;
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x003C, "IoDismountVolumeByFileHandle",
                "NTSTATUS(HANDLE FileHandle)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {handle, 0, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via Cache0 FATX format -> dismount -> NtClose"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00B1: { // KfAcquireSpinLock(PKSPIN_LOCK SpinLock)
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00B1, "KfAcquireSpinLock",
                "KIRQL(PKSPIN_LOCK SpinLock)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), 0, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x00B1)"
            });
            cpu.gpr[3] = 0; // PASSIVE_LEVEL
            return true;
        }
        case 0x00AF: { // KeWaitForMultipleObjects(Count, Objects*, WaitType, WaitReason, Mode, Alertable, Timeout*)
            const uint32_t count = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t objects_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t wait_type = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t timeout_ptr = static_cast<uint32_t>(cpu.gpr[9]);
            if (count == 0 || count > 64U || objects_ptr == 0 || wait_type > 1U) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }
            std::vector<uint32_t> objects(count);
            for (uint32_t i = 0; i < count; ++i) {
                if (!mem.read_be32(objects_ptr + i * 4U, objects[i]) || objects[i] == 0) {
                    cpu.gpr[3] = 0xC0000005U;
                    return true;
                }
            }
            const auto signaled = [&](uint32_t object) {
                uint32_t state = 0;
                return mem.read_be32(object + 4U, state) && static_cast<int32_t>(state) > 0;
            };
            size_t selected = objects.size();
            if (wait_type == 1U) {
                for (size_t i = 0; i < objects.size(); ++i) if (signaled(objects[i])) { selected = i; break; }
            } else if (std::all_of(objects.begin(), objects.end(), signaled)) {
                selected = 0;
            }
            if (selected != objects.size()) {
                const size_t first = wait_type == 1U ? selected : 0U;
                const size_t last = wait_type == 1U ? selected + 1U : objects.size();
                for (size_t i = first; i < last; ++i) {
                    uint8_t type = 0xFFU;
                    uint32_t state = 0;
                    if (mem.read_bytes(objects[i], &type, 1) && mem.read_be32(objects[i] + 4U, state) &&
                        (type == 1U || type == 5U) && state > 0) mem.write_be32(objects[i] + 4U, state - 1U);
                }
                cpu.gpr[3] = wait_type == 1U ? static_cast<uint32_t>(selected) : 0U;
                return true;
            }
            if (timeout_ptr) {
                uint32_t hi = 1U, lo = 0U;
                if (mem.read_be32(timeout_ptr, hi) && mem.read_be32(timeout_ptr + 4U, lo)) {
                    const int64_t raw = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
                    if (raw == 0) {
                        cpu.gpr[3] = 0x00000102U;
                        return true;
                    }
                    if (raw < 0) {
                        const uint64_t now_ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count());
                        thread.wait_deadline_ns = now_ns + static_cast<uint64_t>(-raw) * 100ULL;
                    } else {
                        thread.wait_deadline_ns = 0;
                    }
                }
            } else {
                thread.wait_deadline_ns = 0;
            }
            thread.waiting = true;
            thread.wait_handle = objects.front();
            thread.wait_handles = std::move(objects);
            thread.wait_type = wait_type;
            thread.waiting_guest_objects = true;
            out_yield = true;
            return true;
        }
        case 0x00B0: { // KeWaitForSingleObject(PVOID Object, KWAIT_REASON WaitReason, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
            uint32_t obj_ptr     = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t timeout_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            if (!obj_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            uint8_t hdr[8]{};
            if (!mem.read_bytes(obj_ptr, hdr, 8)) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }
            const uint8_t obj_type = hdr[0];
            int32_t sig = static_cast<int32_t>(
                (static_cast<uint32_t>(hdr[4]) << 24) |
                (static_cast<uint32_t>(hdr[5]) << 16) |
                (static_cast<uint32_t>(hdr[6]) << 8)  |
                static_cast<uint32_t>(hdr[7]));
            if (sig > 0) {
                if (obj_type == 1 || obj_type == 5) { // SynchronizationEvent or Semaphore
                    mem.write_be32(obj_ptr + 4U, static_cast<uint32_t>(sig - 1));
                }
                cpu.gpr[3] = 0; // STATUS_WAIT_0
                return true;
            }
            if (timeout_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(timeout_ptr, hi) && mem.read_be32(timeout_ptr + 4U, lo)) {
                    const int64_t raw = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
                    if (raw == 0) {
                        cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                        return true;
                    }
                    if (raw < 0) {
                        const uint64_t now_ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count());
                        thread.wait_deadline_ns = now_ns + static_cast<uint64_t>(-raw) * 100ULL;
                    } else {
                        thread.wait_deadline_ns = 0;
                    }
                }
            } else {
                thread.wait_deadline_ns = 0;
            }
            thread.waiting = true;
            thread.wait_handle = obj_ptr;
            thread.wait_handles.clear();
            cpu.gpr[3] = 0; // STATUS_WAIT_0 upon wakeup
            out_yield = true;
            return true;
        }
        case 0x005F: { // KeEnterCriticalRegion()
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x005F, "KeEnterCriticalRegion",
                "void(void)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Confirmed via xboxkrnl_table.inc (0x005F)"
            });
            return true;
        }
        case 0x007D: { // KeLeaveCriticalRegion()
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x007D, "KeLeaveCriticalRegion",
                "void(void)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Confirmed via xboxkrnl_table.inc (0x007D)"
            });
            return true;
        }
        case 0x0052: { // KeGetCurrentProcessType / KeEnterCriticalRegion
            cpu.gpr[3] = 1U; // USER_PROC
            return true;
        }
        case 0x0065: { // KeQueryPerformanceFrequency
            cpu.gpr[3] = 50000000ULL; // 50 MHz Xenon timebase
            return true;
        }
        case 0x0066: { // KeGetCurrentProcessType() -> PROC_TYPE_USER (1)
            cpu.gpr[3] = 1U;
            return true;
        }
        case 0x00BA: { // MmAllocatePhysicalMemoryEx(Flags, NumberOfBytes, Protect, LowestAddr, HighestAddr, Alignment)
            uint32_t num_bytes = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t align     = static_cast<uint32_t>(cpu.gpr[8]);
            if (num_bytes == 0) num_bytes = 0x1000U;
            uint32_t size = (num_bytes + 0xFFFU) & ~0xFFFU;
            if (align < 0x10000U) align = 0x10000U;
            // Align to power of two if valid, else 64 KiB
            if ((align & (align - 1U)) != 0U) align = 0x10000U;
            uint32_t lowest = static_cast<uint32_t>(cpu.gpr[6]);
            if (lowest > next_phys_addr_) next_phys_addr_ = lowest;
            uint32_t base = (next_phys_addr_ + align - 1U) & ~(align - 1U);
            if (!mem.allocate_range(base, size)) {
                cpu.gpr[3] = 0;
                return true;
            }
            next_phys_addr_ = base + ((size + 0xFFFFU) & ~0xFFFFU);
            std::fprintf(stderr, "[MEM] MmAllocatePhysicalMemoryEx T%u flags=0x%X size=0x%X protect=0x%X low=0x%X high=0x%X align=0x%X -> 0x%08X LR=0x%08X\n",
                         thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]), size,
                         static_cast<uint32_t>(cpu.gpr[5]), lowest, static_cast<uint32_t>(cpu.gpr[7]),
                         align, base, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00BA, "MmAllocatePhysicalMemoryEx",
                "PVOID(DWORD Flags, DWORD NumberOfBytes, DWORD Protect, PVOID LowestAddr, PVOID HighestAddr, DWORD Alignment)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), num_bytes, static_cast<uint32_t>(cpu.gpr[5]),
                 static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]), align, 0, 0},
                0, 0, "Confirmed via 30 MiB physical allocation at 0x82A6F330"
            });
            cpu.gpr[3] = base;
            return true;
        }
        case 0x00BB: { // MmCreateKernelStack(stack_size, r4)
            const uint32_t stack_size = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t aligned_sz = (stack_size == 0U) ? 0x10000U : ((stack_size + 0xFFFU) & ~0xFFFU);
            const uint32_t align = (stack_size & 0xF000U) ? 0x1000U : 0x10000U;
            const uint32_t addr = (next_heap_addr_ + (align - 1U)) & ~(align - 1U);
            if (!mem.allocate_range(addr, aligned_sz, true)) {
                cpu.gpr[3] = 0U;
                return true;
            }
            next_heap_addr_ = addr + aligned_sz;
            cpu.gpr[3] = addr + stack_size;
            return true;
        }
        case 0x00BC: // MmDeleteKernelStack(stack_base, stack_end)
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        case 0x00EE: { // NtQueryVirtualMemory(base_address, memory_basic_information_ptr)
            const uint32_t base_addr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t info_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            if (info_ptr == 0U) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            const uint32_t page = base_addr & ~0xFFFU;
            uint8_t tmp = 0U;
            const bool mapped = mem.read_bytes(page, &tmp, 1U);
            mem.write_be32(info_ptr + 0x00U, page);
            mem.write_be32(info_ptr + 0x04U, base_addr & ~0xFFFFU);
            mem.write_be32(info_ptr + 0x08U, mapped ? 0x04U : 0x01U); // PAGE_READWRITE / NOACCESS
            mem.write_be32(info_ptr + 0x0CU, 0x10000U);               // region_size
            mem.write_be32(info_ptr + 0x10U, mapped ? 0x1000U : 0x10000U); // MEM_COMMIT / MEM_FREE
            mem.write_be32(info_ptr + 0x14U, mapped ? 0x04U : 0x01U);
            mem.write_be32(info_ptr + 0x18U, 0x20000U);               // MEM_PRIVATE
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x00BD: { // MmFreePhysicalMemory(DWORD type, PVOID base_address)
            uint32_t base = static_cast<uint32_t>(cpu.gpr[4]);
            std::fprintf(stderr, "[MEM] MmFreePhysicalMemory base=0x%08X (LR=0x%08X)\n", base, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x00BE: { // MmGetPhysicalAddress(PVOID BaseAddress)
            uint32_t base = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t phys = base & 0x1FFFFFFFU;
            std::fprintf(stderr, "[MEM] MmGetPhysicalAddress base=0x%08X -> phys=0x%08X (LR=0x%08X)\n",
                         base, phys, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00BE, "MmGetPhysicalAddress",
                "PHYSICAL_ADDRESS(PVOID)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {base, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "Virtual to physical address translation"
            });
            cpu.gpr[3] = phys;
            return true;
        }
        case 0x00BF: { // MmIsAddressValid(PVOID Address)
            uint32_t addr = static_cast<uint32_t>(cpu.gpr[3]);
            uint8_t dummy = 0;
            bool valid = (addr != 0) && mem.read_bytes(addr, &dummy, 1);
            cpu.gpr[3] = valid ? 1 : 0;
            return true;
        }
        case 0x00C4: { // MmQueryAddressProtect(PVOID VirtualAddress)
            uint32_t addr = static_cast<uint32_t>(cpu.gpr[3]);
            uint8_t dummy = 0;
            bool mapped = (addr != 0) && mem.read_bytes(addr, &dummy, 1);
            uint32_t protect = mapped ? 0x04U : 0x01U; // PAGE_READWRITE : PAGE_NOACCESS
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00C4, "MmQueryAddressProtect",
                "DWORD(PVOID VirtualAddress)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {addr, 0, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x00C4)"
            });
            cpu.gpr[3] = protect;
            return true;
        }
        case 0x00C7: { // MmSetAddressProtect(PVOID VirtualAddress, ULONG Size, ULONG Protect)
            uint32_t addr    = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t size    = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t protect = static_cast<uint32_t>(cpu.gpr[5]);
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00C7, "MmSetAddressProtect",
                "void(PVOID VirtualAddress, ULONG Size, ULONG Protect)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {addr, size, protect, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x00C7)"
            });
            return true;
        }
        case 0x00CC:   // NtAllocateVirtualMemory(BaseAddress*, RegionSize*, AllocationType, Protect, DebugMemory)
        case 0x00C6: { // alias
            uint32_t base_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t size_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t alloc_type = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t protect = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t base = 0, size = 0;
            if (base_ptr) mem.read_be32(base_ptr, base);
            if (size_ptr) mem.read_be32(size_ptr, size);
            uint32_t in_base = base;
            uint32_t in_size = size;
            if (size == 0) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            uint32_t page_size = (alloc_type & 0x20000000U) != 0U ? 0x10000U : 0x1000U;
            if (base != 0U) {
                for (const auto& reservation : virtual_reservations_) {
                    if (base >= reservation.base && base < static_cast<uint64_t>(reservation.base) + reservation.size) {
                        page_size = reservation.page_size;
                        break;
                    }
                }
            }
            const uint32_t requested_base = base;
            const uint64_t requested_end = static_cast<uint64_t>(base) + size;
            base &= ~(page_size - 1U);
            const uint64_t adjusted_end = (requested_end + page_size - 1U) & ~static_cast<uint64_t>(page_size - 1U);
            if (adjusted_end > 0x100000000ULL || adjusted_end < base) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            size = static_cast<uint32_t>(adjusted_end - base);
            if (base == 0) {
                size = (size + page_size - 1U) & ~(page_size - 1U);
                const bool large_page_heap = page_size == 0x10000U;
                const bool top_down = (alloc_type & 0x00100000U) != 0U;
                const uint32_t heap_min = large_page_heap ? 0x40000000U : 0x00010000U;
                const uint32_t heap_max = large_page_heap ? 0x7F000000U : 0x40000000U;
                uint32_t& cursor = large_page_heap
                    ? (top_down ? top_virtual_64k_addr_ : next_virtual_64k_addr_)
                    : (top_down ? top_virtual_4k_addr_ : next_virtual_4k_addr_);
                if (top_down) {
                    if (size > cursor || cursor - size < heap_min) {
                        cpu.gpr[3] = 0xC0000017U; // STATUS_NO_MEMORY
                        return true;
                    }
                    base = (cursor - size) & ~(page_size - 1U);
                    cursor = base;
                } else {
                    base = (cursor + page_size - 1U) & ~(page_size - 1U);
                    const uint64_t end_addr = static_cast<uint64_t>(base) + size;
                    if (base < heap_min || end_addr > heap_max) {
                        cpu.gpr[3] = 0xC0000017U; // STATUS_NO_MEMORY
                        return true;
                    }
                    cursor = static_cast<uint32_t>(end_addr);
                }
            } else {
                // If caller requested a specific base that extends past next_heap_addr_, advance it
                uint32_t end_addr = (base + size + 0xFFFFU) & ~0xFFFFU;
                if (end_addr > next_heap_addr_) {
                    next_heap_addr_ = end_addr;
                }
            }
            // Xbox reserves address space separately from committing backing pages.
            // Keep reserved ranges unmapped; committed ranges get zeroed pages.
            constexpr uint32_t kMemCommit = 0x00001000U;
            constexpr uint32_t kMemNoZero = 0x00800000U;
            if ((alloc_type & kMemCommit) != 0U &&
                !mem.allocate_range(base, size, (alloc_type & kMemNoZero) == 0U)) {
                cpu.gpr[3] = 0xC0000017U; // STATUS_NO_MEMORY
                return true;
            }
            if ((alloc_type & 0x00002000U) != 0U) {
                virtual_reservations_.push_back({base, size, page_size});
            }
            (void)requested_base;
            if (base_ptr) mem.write_be32(base_ptr, base);
            if (size_ptr) mem.write_be32(size_ptr, size);
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00CC, "NtAllocateVirtualMemory",
                "NTSTATUS(PVOID*, PSIZE_T, ULONG, ULONG, BOOLEAN)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {base_ptr, size_ptr, alloc_type, protect, 0, 0, 0, 0}, 0, 0,
                "Confirmed via Xenia xboxkrnl_memory.cc (r3=base, r4=size, r5=type, r6=prot)"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00DC: { // NtFreeVirtualMemory(BaseAddress*, RegionSize*, FreeType, DebugMemory)
            uint32_t base_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t size_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t free_type = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t base = 0, size = 0;
            if (base_ptr) mem.read_be32(base_ptr, base);
            if (size_ptr) mem.read_be32(size_ptr, size);
            uint32_t page_size = 0x1000U;
            for (const auto& reservation : virtual_reservations_) {
                if (base >= reservation.base && base < static_cast<uint64_t>(reservation.base) + reservation.size) {
                    page_size = reservation.page_size;
                    break;
                }
            }
            if (size != 0U && base != 0U) {
                const uint64_t end = static_cast<uint64_t>(base) + size;
                const uint32_t aligned_base = base & ~(page_size - 1U);
                const uint64_t aligned_end = (end + page_size - 1U) & ~static_cast<uint64_t>(page_size - 1U);
                base = aligned_base;
                size = static_cast<uint32_t>(aligned_end - aligned_base);
            }
            const bool release = (free_type & 0x00008000U) != 0U;
            if ((free_type & 0x00004000U) != 0U || release) {
                if (!mem.decommit_range(base, size, !release)) {
                    cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                    return true;
                }
            }
            if ((free_type & 0x00008000U) != 0U) {
                virtual_reservations_.erase(std::remove_if(virtual_reservations_.begin(), virtual_reservations_.end(),
                    [base](const VirtualReservation& reservation) { return reservation.base == base; }), virtual_reservations_.end());
            }
            if (base_ptr) mem.write_be32(base_ptr, base);
            if (size_ptr) mem.write_be32(size_ptr, size);
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00DC, "NtFreeVirtualMemory",
                "NTSTATUS(PVOID*, PSIZE_T, ULONG, BOOLEAN)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {base_ptr, size_ptr, free_type, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via Xenia xboxkrnl_memory.cc"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00CE: { // NtClearEvent(HANDLE EventHandle)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    ev.signaled = false;
                    break;
                }
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00CF: { // NtClose(HANDLE Handle)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            if (vfs_.is_valid_handle(handle)) {
                cpu.gpr[3] = vfs_.close_handle(handle);
            } else {
                empty_content_enumerators_.erase(handle);
                cpu.gpr[3] = 0; // STATUS_SUCCESS for kernel event/thread/mutant handles
            }
            return true;
        }
        case 0x00D4: { // NtCreateMutant(Handle*, ObjectAttributes, InitialOwner) - modeled as auto-reset event
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            bool initial_owner  = (cpu.gpr[5] & 0xFFU) != 0;
            uint32_t h = next_handle_++;
            events_.push_back({h, false, !initial_owner});
            if (handle_ptr) mem.write_be32(handle_ptr, h);
            std::fprintf(stderr, "[MUTANT] NtCreateMutant T%u handle=0x%X owner=%d LR=0x%08X\n",
                         thread.thread_id, h, initial_owner ? 1 : 0, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x00D1: { // NtCreateEvent(Handle*, ObjectAttributes, EventType, InitialState)
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t event_type = static_cast<uint32_t>(cpu.gpr[5]);
            bool initial_state  = (cpu.gpr[6] & 0xFFU) != 0;
            uint32_t h = next_handle_++;
            events_.push_back({h, event_type == 0U, initial_state});
            mem.write_be32(handle_ptr, h);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00D2:   // NtCreateFile(FileHandle*, DesiredAccess, ObjectAttributes*, IoStatusBlock*, AllocSize*, FileAttr, ShareAccess, CreateDisp, CreateOpts)
        case 0x00DF: { // NtOpenFile(FileHandle*, DesiredAccess, ObjectAttributes*, IoStatusBlock*, ShareAccess, OpenOpts)
            const bool is_create = (ordinal == 0x00D2);
            uint32_t handle_ptr   = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t access       = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t obj_attr_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t iosb_ptr     = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t disp         = is_create ? static_cast<uint32_t>(cpu.gpr[10]) : 1U;
            uint32_t opts         = 0;
            if (is_create) {
                mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, opts);
            } else {
                opts = static_cast<uint32_t>(cpu.gpr[8]);
            }

            if (!handle_ptr || !obj_attr_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }

            std::string vpath;
            if (!read_object_attributes_path(mem, vfs_, obj_attr_ptr, vpath)) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            const VfsOpenResult res = vfs_.open_or_create(vpath, access, disp, opts, is_create, thread.thread_id);
            if (vpath.find(".wmv") != std::string::npos || vpath.find(".WMV") != std::string::npos) {
                std::fprintf(stderr, "[WMV-OPEN] T%u path='%s' handle=0x%X st=0x%08X\n",
                             thread.thread_id, vpath.c_str(), res.handle, res.nt_status);
            }
            mem.write_be32(handle_ptr, res.handle);
            if (iosb_ptr) {
                mem.write_be32(iosb_ptr + 0x00, res.nt_status);
                mem.write_be32(iosb_ptr + 0x04, res.info);
            }
            cpu.gpr[3] = res.nt_status;
            return true;
        }
        case 0x00F7: { // NtSetInformationFile(FileHandle, IoStatusBlock*, FileInformation, Length, FileInfoClass)
            uint32_t handle     = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr   = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t info_ptr   = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t info_len   = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t info_class = static_cast<uint32_t>(cpu.gpr[7]);

            std::vector<uint8_t> buf(info_len);
            if (info_len > 0 && (!info_ptr || !mem.read_bytes(info_ptr, buf.data(), info_len))) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            uint32_t st = vfs_.set_information(handle, info_class, buf.data(), info_len, thread.thread_id);
            if (iosb_ptr) {
                mem.write_be32(iosb_ptr + 0x00, st);
                mem.write_be32(iosb_ptr + 0x04, (st == 0) ? info_len : 0);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00F7, "NtSetInformationFile",
                "NTSTATUS(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {handle, iosb_ptr, info_ptr, info_len, info_class, 0, 0, 0},
                0, 0, "Confirmed via track Ribbon_00 seek (class 14)"
            });
            cpu.gpr[3] = st;
            return true;
        }
        case 0x00E7: { // NtQueryFullAttributesFile(ObjectAttributes*, FileInformation*)
            uint32_t obj_attr_ptr  = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t file_info_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (!obj_attr_ptr || !file_info_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            uint8_t probe[0x38]{};
            if (!mem.read_bytes(file_info_ptr, probe, sizeof(probe))) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }

            std::string vpath;
            if (!read_object_attributes_path(mem, vfs_, obj_attr_ptr, vpath)) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            VfsFileInfo finfo{};
            const uint32_t status = vfs_.query_full_attributes(vpath, finfo, thread.thread_id);
            if (status == 0) {
                uint8_t zero[0x38]{};
                mem.write_bytes(file_info_ptr, zero, sizeof(zero));
                mem.write_be32(file_info_ptr + 0x20U, static_cast<uint32_t>(finfo.allocation_size >> 32));
                mem.write_be32(file_info_ptr + 0x24U, static_cast<uint32_t>(finfo.allocation_size & 0xFFFFFFFFU));
                mem.write_be32(file_info_ptr + 0x28U, static_cast<uint32_t>(finfo.file_size >> 32));
                mem.write_be32(file_info_ptr + 0x2CU, static_cast<uint32_t>(finfo.file_size & 0xFFFFFFFFU));
                mem.write_be32(file_info_ptr + 0x30U, finfo.attributes);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00E7, "NtQueryFullAttributesFile",
                "NTSTATUS(POBJECT_ATTRIBUTES, PFILE_NETWORK_OPEN_INFORMATION)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {obj_attr_ptr, file_info_ptr, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via OBJECT_ATTRIBUTES + 0x38-byte FILE_NETWORK_OPEN_INFORMATION"
            });
            cpu.gpr[3] = status;
            return true;
        }
        case 0x00E4: { // NtQueryDirectoryFile(Handle, Event, ApcRoutine, ApcContext, IoStatusBlock*, FileInfo, Length, FileName*, RestartScan)
            uint32_t handle   = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t info_ptr = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t length   = static_cast<uint32_t>(cpu.gpr[9]);
            uint32_t name_ptr = static_cast<uint32_t>(cpu.gpr[10]);
            uint32_t restart_raw = 0;
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, restart_raw);
            const bool restart = (restart_raw & 0xFFU) != 0;

            std::string pattern;
            if (name_ptr) {
                uint32_t len_max = 0, buf = 0;
                mem.read_be32(name_ptr, len_max);
                mem.read_be32(name_ptr + 4, buf);
                const uint32_t slen = len_max >> 16;
                for (uint32_t i = 0; buf && i < slen && i < 260; ++i) {
                    uint8_t c = 0;
                    mem.read_bytes(buf + i, &c, 1);
                    pattern.push_back(static_cast<char>(c));
                }
            }
            auto& cache = dir_enum_cache_[handle];
            auto& pos   = dir_enum_pos_[handle];
            if (restart || pos == 0 || cache.empty()) {
                if (!vfs_.list_directory(handle, cache)) {
                    cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                    return true;
                }
                pos = 0;
            }
            auto wild = [](const std::string& pat, const std::string& s) {
                auto lower = [](char c) { return static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c); };
                size_t p = 0, i = 0, star = std::string::npos, mark = 0;
                while (i < s.size()) {
                    if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(s[i]))) { ++p; ++i; }
                    else if (p < pat.size() && pat[p] == '*') { star = p++; mark = i; }
                    else if (star != std::string::npos) { p = star + 1; i = ++mark; }
                    else return false;
                }
                while (p < pat.size() && pat[p] == '*') ++p;
                return p == pat.size();
            };
            while (pos < cache.size() && !pattern.empty() && !wild(pattern, cache[pos].name)) ++pos;
            if (pos >= cache.size()) {
                if (iosb_ptr) { mem.write_be32(iosb_ptr, 0x80000006U); mem.write_be32(iosb_ptr + 4, 0); }
                std::fprintf(stderr, "[VFS] NtQueryDirectoryFile T%u handle=0x%X pattern='%s' -> NO_MORE_FILES\n",
                             thread.thread_id, handle, pattern.c_str());
                cpu.gpr[3] = 0x80000006U; // STATUS_NO_MORE_FILES
                return true;
            }
            const VfsDirEntry& e = cache[pos++];
            const uint32_t need = 0x40U + static_cast<uint32_t>(e.name.size());
            if (!info_ptr || length < need) {
                --pos;
                cpu.gpr[3] = 0xC0000023U; // STATUS_BUFFER_TOO_SMALL
                return true;
            }
            std::vector<uint8_t> zeros(need, 0);
            mem.write_bytes(info_ptr, zeros.data(), need);
            auto w64 = [&](uint32_t a, uint64_t v) {
                mem.write_be32(a, static_cast<uint32_t>(v >> 32));
                mem.write_be32(a + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU));
            };
            w64(info_ptr + 0x28, e.size);                                // EndOfFile
            w64(info_ptr + 0x30, (e.size + 0xFFFU) & ~0xFFFULL);         // AllocationSize
            mem.write_be32(info_ptr + 0x38, e.is_directory ? 0x10U : 0x80U);
            mem.write_be32(info_ptr + 0x3C, static_cast<uint32_t>(e.name.size()));
            mem.write_bytes(info_ptr + 0x40, reinterpret_cast<const uint8_t*>(e.name.data()), e.name.size());
            if (iosb_ptr) { mem.write_be32(iosb_ptr, 0); mem.write_be32(iosb_ptr + 4, need); }
            std::fprintf(stderr, "[VFS] NtQueryDirectoryFile T%u handle=0x%X pattern='%s' -> '%s'\n",
                         thread.thread_id, handle, pattern.c_str(), e.name.c_str());
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x00E8: { // NtQueryInformationFile(FileHandle, IoStatusBlock*, FileInformation, Length, FileInfoClass)
            uint32_t handle     = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr   = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t info_ptr   = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t info_len   = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t info_class = static_cast<uint32_t>(cpu.gpr[7]);

            VfsFileInfo finfo{};
            const uint32_t st = vfs_.query_information(handle, finfo);
            if (st != 0) {
                if (iosb_ptr) {
                    mem.write_be32(iosb_ptr + 0x00, st);
                    mem.write_be32(iosb_ptr + 0x04, 0);
                }
                cpu.gpr[3] = st;
                return true;
            }

            if (!info_ptr) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            auto write_be64 = [&](uint32_t addr, uint64_t val) {
                mem.write_be32(addr + 0, static_cast<uint32_t>(val >> 32));
                mem.write_be32(addr + 4, static_cast<uint32_t>(val & 0xFFFFFFFFU));
            };

            uint32_t written = 0;
            if (info_class == 4 && info_len >= 40) { // FileBasicInformation
                std::vector<uint8_t> zeros(40, 0);
                mem.write_bytes(info_ptr, zeros.data(), 40);
                mem.write_be32(info_ptr + 32, finfo.attributes);
                written = 40;
            } else if (info_class == 5 && info_len >= 24) { // FileStandardInformation
                write_be64(info_ptr + 0, finfo.allocation_size);
                write_be64(info_ptr + 8, finfo.file_size);
                mem.write_be32(info_ptr + 16, 1U); // NumberOfLinks
                uint8_t flags[4] = { 0, static_cast<uint8_t>(finfo.is_directory ? 1 : 0), 0, 0 };
                mem.write_bytes(info_ptr + 20, flags, 4);
                written = 24;
            } else if (info_class == 14 && info_len >= 8) { // FilePositionInformation
                write_be64(info_ptr + 0, finfo.current_position);
                written = 8;
            } else if (info_class == 17 && info_len >= 4) { // FileAlignmentInformation
                mem.write_be32(info_ptr + 0, 0U); // AlignmentRequirement = 0 (byte-aligned)
                written = 4;
            } else if (info_class == 34 && info_len >= 56) { // FileNetworkOpenInformation
                std::vector<uint8_t> zeros(56, 0);
                mem.write_bytes(info_ptr, zeros.data(), 56);
                write_be64(info_ptr + 32, finfo.allocation_size);
                write_be64(info_ptr + 40, finfo.file_size);
                mem.write_be32(info_ptr + 48, finfo.attributes);
                written = 56;
            } else {
                cpu.gpr[3] = 0xC0000003U; // STATUS_INVALID_INFO_CLASS
                return true;
            }

            if (iosb_ptr) {
                mem.write_be32(iosb_ptr + 0x00, 0);
                mem.write_be32(iosb_ptr + 0x04, written);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x00F0: { // NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock*, Buffer, Length, ByteOffset*)
            uint32_t handle     = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t event_handle = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t iosb_ptr   = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t buf_ptr    = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t length     = static_cast<uint32_t>(cpu.gpr[9]);
            uint32_t offset_ptr = static_cast<uint32_t>(cpu.gpr[10]);

            GuestEvent* io_event = nullptr;
            if (event_handle != 0) {
                for (auto& event : events_) {
                    if (event.handle == event_handle) { io_event = &event; break; }
                }
                if (!io_event) {
                    if (iosb_ptr) {
                        mem.write_be32(iosb_ptr, 0xC0000008U); // STATUS_INVALID_HANDLE
                        mem.write_be32(iosb_ptr + 4U, 0U);
                    }
                    cpu.gpr[3] = 0xC0000008U;
                    return true;
                }
            }

            if (!buf_ptr && length > 0) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            uint64_t explicit_off = 0;
            uint64_t* opt_off = nullptr;
            if (offset_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(offset_ptr + 0, hi) && mem.read_be32(offset_ptr + 4, lo)) {
                    int64_t signed_off = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
                    if (signed_off >= 0) {
                        explicit_off = static_cast<uint64_t>(signed_off);
                        opt_off = &explicit_off;
                    }
                }
            }

            std::vector<uint8_t> data;
            const VfsReadResult rres = vfs_.read_file(handle, opt_off, length, data);
            const uint64_t read_count = ++file_read_counts_[thread.thread_id];
            if ((read_count % 256U) == 0U || (rres.nt_status != 0U && (read_count % 16U) == 0U)) {
                const std::string path = vfs_.get_handle_virtual_path(handle);
                const uint64_t end_pos = vfs_.get_handle_position(handle);
                const uint64_t read_pos = opt_off ? explicit_off :
                    (end_pos != UINT64_MAX && end_pos >= rres.bytes_read ? end_pos - rres.bytes_read : end_pos);
                std::fprintf(stderr,
                    "[FILE READ SAMPLE] T%u n=%llu handle=0x%X event=0x%X sync=%u path='%s' off=%llu offptr=0x%08X req=%u read=%u status=0x%08X PC=0x%08X LR=0x%08X\n",
                    thread.thread_id, static_cast<unsigned long long>(read_count), handle, event_handle,
                    vfs_.is_synchronous_handle(handle) ? 1U : 0U, path.c_str(),
                    static_cast<unsigned long long>(read_pos), offset_ptr, length, rres.bytes_read,
                    rres.nt_status, static_cast<uint32_t>(cpu.pc),
                    static_cast<uint32_t>(cpu.lr));
            }
            if (rres.bytes_read > 0) {
                if (!mem.write_bytes(buf_ptr, data.data(), rres.bytes_read)) {
                    cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                    return true;
                }
            }
            if (iosb_ptr) {
                mem.write_be32(iosb_ptr + 0x00, rres.nt_status);
                mem.write_be32(iosb_ptr + 0x04, rres.bytes_read);
            }
            // NtReadFile completes synchronously in this VFS. Signal its event
            // after the I/O status block is written so blocked guest threads can
            // observe completion, as they do under the reference kernel.
            if (io_event) {
                io_event->signaled = true;
                if (io_event->handle == 0x10EU) {
                    std::fprintf(stderr, "[0x10E-SIG] NtReadFile T%u LR=0x%08X\n", thread.thread_id, static_cast<uint32_t>(cpu.lr));
                }
            }
            // The guest distinguishes synchronous completion from overlapped
            // I/O by the return value. The I/O status block already carries the
            // completed result; asynchronous handles return STATUS_PENDING.
            const bool async_file = vfs_.is_valid_handle(handle) && !vfs_.is_synchronous_handle(handle);
            cpu.gpr[3] = async_file ? 0x00000103U : rres.nt_status; // STATUS_PENDING / I/O status
            return true;
        }
        case 0x00EF: { // NtQueryVolumeInformationFile(FileHandle, IoStatusBlock*, FsInformation*, Length, FsInformationClass)
            uint32_t handle    = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t info_ptr  = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t info_len  = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t fs_class  = static_cast<uint32_t>(cpu.gpr[7]);

            if (!vfs_.is_valid_handle(handle)) {
                cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                return true;
            }
            if (!info_ptr || info_len == 0) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            std::vector<uint8_t> probe(std::min<uint32_t>(info_len, 64U));
            if (!mem.read_bytes(info_ptr, probe.data(), static_cast<uint32_t>(probe.size()))) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }

            uint32_t written = 0;
            uint32_t status = 0;
            const std::string vpath = vfs_.get_handle_virtual_path(handle);
            const bool is_cdrom = (vpath.find("Cdrom") != std::string::npos || vpath.find("cdrom") != std::string::npos);

            if (fs_class == 4U && info_len >= 8U) { // FileFsDeviceInformation
                mem.write_be32(info_ptr + 0x00U, is_cdrom ? 0x00000002U : 0x00000007U); // CD_ROM vs DISK
                mem.write_be32(info_ptr + 0x04U, is_cdrom ? 0x00000001U : 0x00000000U); // Characteristics
                written = 8U;
            } else if (fs_class == 3U && info_len >= 24U) { // FileFsSizeInformation
                mem.write_be32(info_ptr + 0x00U, 0x00000000U);
                mem.write_be32(info_ptr + 0x04U, 0x00002000U); // TotalAllocationUnits (8192 * 64 KiB = 512 MiB)
                mem.write_be32(info_ptr + 0x08U, 0x00000000U);
                mem.write_be32(info_ptr + 0x0CU, 0x00001000U); // AvailableAllocationUnits
                mem.write_be32(info_ptr + 0x10U, 128U);        // SectorsPerAllocationUnit (128 * 512 = 64 KiB)
                mem.write_be32(info_ptr + 0x14U, 512U);        // BytesPerSector
                written = 24U;
            } else if (fs_class == 5U && info_len >= 16U) { // FileFsAttributeInformation
                mem.write_be32(info_ptr + 0x00U, 0x00000003U);
                mem.write_be32(info_ptr + 0x04U, 255U);
                mem.write_be32(info_ptr + 0x08U, 4U);
                mem.write_bytes(info_ptr + 0x0CU, "FATX", 4);
                written = 16U;
            } else {
                std::fprintf(stderr, "[VFS] NtQueryVolumeInformationFile unsupported class=%u len=%u handle=0x%X\n",
                             fs_class, info_len, handle);
                status = 0xC0000003U; // STATUS_INVALID_INFO_CLASS
            }

            if (iosb_ptr != 0) {
                mem.write_be32(iosb_ptr + 0x00U, status);
                mem.write_be32(iosb_ptr + 0x04U, written);
            }
            std::fprintf(stderr, "[VFS] T%u NtQueryVolumeInformationFile handle=0x%X class=%u len=%u written=%u status=0x%08X LR=0x%08X\n",
                         thread.thread_id, handle, fs_class, info_len, written, status, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00EF, "NtQueryVolumeInformationFile",
                "NTSTATUS(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FS_INFORMATION_CLASS)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {handle, iosb_ptr, info_ptr, info_len, fs_class, 0, 0, 0},
                0, 0, "Confirmed via FileFsDeviceInformation (class 4, len 8) on Cache0"
            });
            cpu.gpr[3] = status;
            return true;
        }
        case 0x00DB: { // NtFlushBuffersFile(FileHandle, IoStatusBlock*)
            uint32_t handle   = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t status = vfs_.is_valid_handle(handle) ? 0x00000000U : 0xC0000008U; // STATUS_SUCCESS / STATUS_INVALID_HANDLE
            if (iosb_ptr != 0) {
                mem.write_be32(iosb_ptr + 0U, status);
                mem.write_be32(iosb_ptr + 4U, 0U);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00DB, "NtFlushBuffersFile",
                "NTSTATUS(HANDLE, PIO_STATUS_BLOCK)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {handle, iosb_ptr, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via Cache0 flush at 0x82A79CC0"
            });
            cpu.gpr[3] = status;
            return true;
        }
        case 0x00FF: { // NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock*, Buffer, Length, ByteOffset*)
            uint32_t handle      = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t iosb_ptr    = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t buf_ptr     = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t length      = static_cast<uint32_t>(cpu.gpr[9]);
            uint32_t offset_ptr  = static_cast<uint32_t>(cpu.gpr[10]);

            if (length > 0x04000000U) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            std::vector<uint8_t> data(length);
            if (length > 0 && (!buf_ptr || !mem.read_bytes(buf_ptr, data.data(), length))) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }

            uint64_t offset_val = 0;
            bool has_offset = false;
            if (offset_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(offset_ptr + 0x00, hi) && mem.read_be32(offset_ptr + 0x04, lo)) {
                    offset_val = (static_cast<uint64_t>(hi) << 32) | lo;
                    has_offset = true;
                }
            }

            const VfsReadResult res = vfs_.write_file(
                handle, has_offset ? &offset_val : nullptr, data.data(), length, thread.thread_id);
            if (iosb_ptr != 0) {
                mem.write_be32(iosb_ptr + 0x00, res.nt_status);
                mem.write_be32(iosb_ptr + 0x04, res.bytes_read);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x00FF, "NtWriteFile",
                "NTSTATUS(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {handle, 0, 0, 0, iosb_ptr, buf_ptr, length, offset_ptr},
                0, 0, "Confirmed via LogicalDevice partition0 write"
            });
            cpu.gpr[3] = res.nt_status;
            return true;
        }
        case 0x00D5: { // NtCreateSemaphore(Handle*, ObjectAttributes, InitialCount, MaximumCount)
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            int32_t init_cnt    = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[5]));
            int32_t max_cnt     = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[6]));
            uint32_t h = next_handle_++;
            semaphores_.push_back({h, init_cnt, max_cnt > 0 ? max_cnt : 1});
            if (handle_ptr) mem.write_be32(handle_ptr, h);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00F3: { // NtReleaseSemaphore(Handle, ReleaseCount, PreviousCount*)
            uint32_t handle  = static_cast<uint32_t>(cpu.gpr[3]);
            int32_t rel_cnt  = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[4]));
            uint32_t prev_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            for (auto& sem : semaphores_) {
                if (sem.handle == handle) {
                    if (prev_ptr) mem.write_be32(prev_ptr, static_cast<uint32_t>(sem.count));
                    sem.count = std::min<int32_t>(sem.max_count, sem.count + rel_cnt);
                    cpu.gpr[3] = 0; // STATUS_SUCCESS
                    out_yield = true;
                    return true;
                }
            }
            cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
            return true;
        }
        case 0x00D9: { // NtDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, IoControlCode, InputBuffer, InputLen, OutputBuffer, OutputLen)
            DeviceIoControlRequest req{};
            req.file_handle     = static_cast<uint32_t>(cpu.gpr[3]);
            req.event_handle    = static_cast<uint32_t>(cpu.gpr[4]);
            req.apc_routine     = static_cast<uint32_t>(cpu.gpr[5]);
            req.apc_context     = static_cast<uint32_t>(cpu.gpr[6]);
            req.iosb_ptr        = static_cast<uint32_t>(cpu.gpr[7]);
            req.io_control_code = static_cast<uint32_t>(cpu.gpr[8]);
            req.input_buffer    = static_cast<uint32_t>(cpu.gpr[9]);
            req.input_length    = static_cast<uint32_t>(cpu.gpr[10]);
            const uint32_t sp   = static_cast<uint32_t>(cpu.gpr[1]);
            mem.read_be32(sp + 0x54U, req.output_buffer);
            mem.read_be32(sp + 0x58U, req.output_length);
            if (req.output_length == 0) {
                mem.read_be32(sp + 0x5CU, req.output_length);
            }

            const DeviceIoControlResult res = XenonDeviceControl::dispatch(vfs_, mem, req);
            cpu.gpr[3] = res.nt_status;
            return true;
        }
        case 0x00DA: { // NtDuplicateObject(SourceHandle, TargetHandle*, Options)
            uint32_t src_handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dst_ptr    = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t out_handle = (src_handle == 0xFFFFFFFEU) ? thread.handle : src_handle;
            if (dst_ptr) mem.write_be32(dst_ptr, out_handle);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x00F6: { // NtSetEvent(Handle, PreviousState*)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t prev_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    if (prev_ptr) mem.write_be32(prev_ptr, ev.signaled ? 1U : 0U);
                    ev.signaled = true;
                    break;
                }
            }
            cpu.gpr[3] = 0;
            out_yield = true;
            return true;
        }
        case 0x00D7: { // NtCreateTimer(handle_ptr, obj_attributes_ptr, timer_type)
            const uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t timer_type = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t handle = next_handle_++;
            events_.push_back({handle, timer_type == 0U, false});
            if (handle_ptr != 0U) mem.write_be32(handle_ptr, handle);
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x00FA: { // NtSetTimerEx(timer_handle, due_time_ptr, routine_ptr, unk_one, routine_arg, resume, period_ms, unk_zero)
            const uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t routine_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            if (routine_ptr != 0U) {
                static int apc_log = 0;
                if (apc_log < 5) {
                    ++apc_log;
                    std::fprintf(stderr, "[TIMER] NtSetTimerEx handle=0x%X routine=0x%08X\n", handle, routine_ptr);
                }
            }
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    ev.signaled = true;
                    break;
                }
            }
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x00CD: { // NtCancelTimer(timer_handle, current_state_ptr)
            const uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t prev = 0U;
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    prev = ev.signaled ? 1U : 0U;
                    ev.signaled = false;
                    break;
                }
            }
            if (state_ptr != 0U) mem.write_be32(state_ptr, prev);
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x00F5: { // NtResumeThread / NtSetEvent(handle, prev_ptr)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            for (auto& t : threads_) {
                if (t.handle == handle) {
                    t.suspended = false;
                    break;
                }
            }
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    if (out_ptr) mem.write_be32(out_ptr, ev.signaled ? 1U : 0U);
                    ev.signaled = true;
                    cpu.gpr[3] = 0;
                    out_yield = true;
                    return true;
                }
            }
            if (out_ptr) mem.write_be32(out_ptr, 1U);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x00FB: { // NtSignalAndWaitForSingleObjectEx(SignalHandle, WaitHandle, WaitMode, Alertable, Timeout*)
            uint32_t sig_h = static_cast<uint32_t>(cpu.gpr[3]);
            bool signaled_any = false;
            for (auto& ev : events_) {
                if (ev.handle == sig_h) {
                    ev.signaled = true;
                    signaled_any = true;
                    break;
                }
            }
            if (!signaled_any) {
                for (auto& sem : semaphores_) {
                    if (sem.handle == sig_h) { ++sem.count; signaled_any = true; break; }
                }
            }
            // Re-dispatch as NtWaitForSingleObjectEx(Handle, WaitMode, Alertable, Timeout*)
            cpu.gpr[3] = cpu.gpr[4];
            cpu.gpr[4] = cpu.gpr[5];
            cpu.gpr[5] = cpu.gpr[6];
            cpu.gpr[6] = cpu.gpr[7];
            return handle_thunk(lib_index, 0x00FD, thread, mem, out_yield, out_detail);
        }
        case 0x00FC: { // NtSuspendThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t prev_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t prev_count = 0U;
            for (auto& t : threads_) {
                if (t.handle == handle) {
                    prev_count = t.suspended ? 1U : 0U;
                    t.suspended = true;
                    break;
                }
            }
            if (prev_ptr != 0U) mem.write_be32(prev_ptr, prev_count);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = (handle == thread.handle);
            return true;
        }
        case 0x00FD: { // NtWaitForSingleObjectEx(Handle, WaitMode, Alertable, Timeout*)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t timeout_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            bool is_zero_timeout = false;
            thread.wait_deadline_ns = 0;
            if (timeout_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(timeout_ptr + 0, hi) && mem.read_be32(timeout_ptr + 4, lo)) {
                    const int64_t raw = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
                    if (raw == 0) is_zero_timeout = true;
                    else if (raw < 0) {
                        const uint64_t now_ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count());
                        thread.wait_deadline_ns = now_ns + static_cast<uint64_t>(-raw) * 100ULL;
                    }
                }
            }
            for (const auto& t : threads_) {
                if (t.handle == handle && !t.terminated && t.handle != thread.handle) {
                    if (is_zero_timeout) {
                        cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                        return true;
                    }
                    thread.waiting = true;
                    thread.wait_handle = handle;
                    thread.wait_handles.clear();
                    out_yield = true;
                    return true;
                }
            }
            for (auto& ev : events_) {
                if (ev.handle == handle) {
                    if (ev.signaled) {
                        if (!ev.manual_reset) ev.signaled = false;
                        cpu.gpr[3] = 0; // STATUS_WAIT_0
                        return true;
                    }
                    if (is_zero_timeout) {
                        cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                        return true;
                    }
                    thread.waiting = true;
                    thread.wait_handle = handle;
                    thread.wait_handles.clear();
                    out_yield = true;
                    return true;
                }
            }
            for (auto& sem : semaphores_) {
                if (sem.handle == handle) {
                    if (sem.count > 0) {
                        --sem.count;
                        cpu.gpr[3] = 0; // STATUS_WAIT_0
                        return true;
                    }
                    if (is_zero_timeout) {
                        cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                        return true;
                    }
                    thread.waiting = true;
                    thread.wait_handle = handle;
                    thread.wait_handles.clear();
                    out_yield = true;
                    return true;
                }
            }
            cpu.gpr[3] = 0; // STATUS_WAIT_0
            out_yield = true;
            return true;
        }
        case 0x00FE: { // NtWaitForMultipleObjectsEx(Count, Handles*, WaitType, WaitMode, Alertable, Timeout*)
            uint32_t count       = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t handles_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t wait_type   = static_cast<uint32_t>(cpu.gpr[5]); // 0 = WaitAll, 1 = WaitAny
            uint32_t wait_mode   = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t alertable   = static_cast<uint32_t>(cpu.gpr[7]);
            (void)wait_mode;
            (void)alertable;
            uint32_t timeout_ptr = static_cast<uint32_t>(cpu.gpr[8]);
            const uint32_t sp    = static_cast<uint32_t>(cpu.gpr[1]);
            if (timeout_ptr == 0 && sp >= 0x70000000U && sp < 0x80000000U) {
                mem.read_be32(sp + 0x54U, timeout_ptr);
            }

            if (count == 0 || count > 64 || !handles_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }

            std::vector<uint32_t> handles(count, 0);
            for (uint32_t i = 0; i < count; ++i) {
                mem.read_be32(handles_ptr + i * 4U, handles[i]);
            }

            bool is_zero_timeout = false;
            thread.wait_deadline_ns = 0;
            if (timeout_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(timeout_ptr + 0, hi) && mem.read_be32(timeout_ptr + 4, lo)) {
                    const int64_t raw = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | lo);
                    if (raw == 0) is_zero_timeout = true;
                    else if (raw < 0) {
                        const uint64_t now_ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count());
                        thread.wait_deadline_ns = now_ns + static_cast<uint64_t>(-raw) * 100ULL;
                    }
                }
            }

            if (wait_type == 1) { // WaitAny
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t h = handles[i];
                    for (const auto& t : threads_) {
                        if (t.handle == h && t.terminated) {
                            cpu.gpr[3] = i; // STATUS_WAIT_0 + i
                            return true;
                        }
                    }
                    for (auto& ev : events_) {
                        if (ev.handle == h && ev.signaled) {
                            if (!ev.manual_reset) ev.signaled = false;
                            cpu.gpr[3] = i; // STATUS_WAIT_0 + i
                            return true;
                        }
                    }
                    for (auto& sem : semaphores_) {
                        if (sem.handle == h && sem.count > 0) {
                            --sem.count;
                            cpu.gpr[3] = i; // STATUS_WAIT_0 + i
                            return true;
                        }
                    }
                }
                if (is_zero_timeout) {
                    cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                    return true;
                }
                thread.waiting = true;
                thread.wait_handle = handles[0];
                thread.wait_handles = handles;
                thread.wait_type = wait_type;
                out_yield = true;
                return true;
            } else { // WaitAll
                bool all_signaled = true;
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t h = handles[i];
                    bool sig = false;
                    for (const auto& t : threads_) {
                        if (t.handle == h && t.terminated) { sig = true; break; }
                    }
                    if (!sig) {
                        for (const auto& ev : events_) {
                            if (ev.handle == h && ev.signaled) { sig = true; break; }
                        }
                    }
                    if (!sig) {
                        for (const auto& sem : semaphores_) {
                            if (sem.handle == h && sem.count > 0) { sig = true; break; }
                        }
                    }
                    if (!sig) {
                        all_signaled = false;
                        break;
                    }
                }
                if (all_signaled) {
                    for (uint32_t i = 0; i < count; ++i) {
                        uint32_t h = handles[i];
                        for (auto& ev : events_) {
                            if (ev.handle == h && !ev.manual_reset) ev.signaled = false;
                        }
                        for (auto& sem : semaphores_) {
                            if (sem.handle == h && sem.count > 0) --sem.count;
                        }
                    }
                    cpu.gpr[3] = 0; // STATUS_WAIT_0
                    return true;
                }
                if (is_zero_timeout) {
                    cpu.gpr[3] = 0x00000102U; // STATUS_TIMEOUT
                    return true;
                }
                thread.waiting = true;
                thread.wait_handle = handles[0];
                thread.wait_handles = handles;
                thread.wait_type = wait_type;
                out_yield = true;
                return true;
            }
        }
        case 0x0101: { // NtYieldExecution()
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x0105: { // Sync/wait or spinlock release
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x0103: { // ObCreateSymbolicLink(PANSI_STRING SymbolicLinkName, PANSI_STRING DeviceName)
            uint32_t sym_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dev_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            auto read_ansi = [&](uint32_t p) -> std::string {
                if (!p) return {};
                uint32_t buf = 0;
                uint8_t hdr[4]{};
                if (!mem.read_bytes(p, hdr, 4) || !mem.read_be32(p + 4U, buf)) return {};
                return probe_guest_ascii(mem, buf, 256);
            };
            const std::string sym = read_ansi(sym_ptr);
            const std::string dev = read_ansi(dev_ptr);
            std::fprintf(stderr, "[VFS] ObCreateSymbolicLink T%u '%s' -> '%s' LR=0x%08X\n",
                         thread.thread_id, sym.c_str(), dev.c_str(), static_cast<uint32_t>(cpu.lr));
            if (sym.find("cache") != std::string::npos || sym.find("Cache") != std::string::npos) {
                vfs_.register_logical_device("cache:\\");
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0103, "ObCreateSymbolicLink",
                "NTSTATUS(PANSI_STRING SymbolicLinkName, PANSI_STRING DeviceName)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {sym_ptr, dev_ptr, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x0103)"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x010F: { // ObReferenceObject(PVOID Object)
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x010F, "ObReferenceObject",
                "void(PVOID Object)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), 0, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xboxkrnl_table.inc (0x010F) on DEVICE_OBJECT"
            });
            return true;
        }
        case 0x0110: { // ObReferenceObjectByHandle(HANDLE Handle, POBJECT_TYPE ObjectType, PVOID* Object)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_obj_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            bool found = false;
            for (const auto& t : threads_) {
                if (t.handle == handle) { found = true; break; }
            }
            if (!found) {
                for (const auto& ev : events_) {
                    if (ev.handle == handle) { found = true; break; }
                }
            }
            if (!found) {
                for (const auto& sem : semaphores_) {
                    if (sem.handle == handle) { found = true; break; }
                }
            }
            if (!found && handle == 0xFFFFFFFFU) {
                handle = thread.handle;
                found = true;
            }
            if (!found) {
                cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                return true;
            }
            if (out_obj_ptr) {
                mem.write_be32(out_obj_ptr, handle);
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0126: { // RtlFillMemoryUlong(destination, length, pattern)
            const uint32_t destination = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t length = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t pattern = static_cast<uint32_t>(cpu.gpr[5]);
            for (uint32_t offset = 0; offset + 4U <= length; offset += 4U) {
                if (!mem.write_be32(destination + offset, pattern)) {
                    break;
                }
            }
            return true;
        }
        case 0x0125: { // RtlEnterCriticalSection(PRTL_CRITICAL_SECTION cs)
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (cs_ptr) {
                uint32_t owner = 0;
                if (!mem.read_be32(cs_ptr + 0x18, owner)) {
                    cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                    return true;
                }
                uint32_t recursion = 0;
                mem.read_be32(cs_ptr + 0x14, recursion);
                if (owner != 0 && owner != thread.thread_id) {
                    thread.waiting = true;
                    thread.wait_handle = cs_ptr;
                    thread.wait_handles.clear();
                    thread.waiting_critical_section = true;
                    out_yield = true;
                    return true;
                }
                mem.write_be32(cs_ptr + 0x18, thread.thread_id);
                mem.write_be32(cs_ptr + 0x14, recursion + 1U);
                thread.waiting_critical_section = false;
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x012F: { // RtlInitializeCriticalSectionAndSpinCount(cs*, spin)
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (cs_ptr) {
                mem.write_be32(cs_ptr + 0x00, 0x00010000U); // DebugInfo
                mem.write_be32(cs_ptr + 0x10, 0xFFFFFFFFU); // LockCount
                mem.write_be32(cs_ptr + 0x14, 0U);          // RecursionCount
                mem.write_be32(cs_ptr + 0x18, 0U);          // OwningThread
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0127: { // RtlFreeUnicodeString(PUNICODE_STRING str)
            uint32_t u_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (u_ptr) {
                mem.write_be32(u_ptr + 0, 0);
                mem.write_be32(u_ptr + 4, 0);
            }
            return true;
        }
        case 0x012B: { // RtlImageXexHeaderField (unused by this boot path)
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x012E: { // RtlInitializeCriticalSection
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (cs_ptr) {
                mem.write_be32(cs_ptr + 0x00, 0x00010000U); // DebugInfo
                mem.write_be32(cs_ptr + 0x10, 0xFFFFFFFFU); // LockCount
                mem.write_be32(cs_ptr + 0x14, 0U);          // RecursionCount
                mem.write_be32(cs_ptr + 0x18, 0U);          // OwningThread
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x012C: { // RtlInitUnicodeString(PUNICODE_STRING dst, PCWSTR src)
            uint32_t dst_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t src_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint16_t len = 0;
            if (src_ptr) {
                while (len < 512) {
                    uint8_t b[2]{};
                    if (!mem.read_bytes(src_ptr + len, b, 2) || (b[0] == 0 && b[1] == 0)) break;
                    len += 2;
                }
            }
            if (dst_ptr) {
                uint8_t hdr[4] = {
                    static_cast<uint8_t>(len >> 8), static_cast<uint8_t>(len & 0xFFU),
                    static_cast<uint8_t>((len + 2) >> 8), static_cast<uint8_t>((len + 2) & 0xFFU)
                };
                mem.write_bytes(dst_ptr, hdr, 4);
                mem.write_be32(dst_ptr + 4, src_ptr);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x012D: { // RtlInitAnsiString(PANSI_STRING dst, PCSZ src)
            uint32_t dst_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t src_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint16_t len = 0;
            char sbuf[128]{};
            if (src_ptr) {
                while (len < 127) {
                    uint8_t ch = 0;
                    if (!mem.read_bytes(src_ptr + len, &ch, 1) || ch == 0) break;
                    sbuf[len] = static_cast<char>(ch);
                    ++len;
                }
            }
            std::fprintf(stderr, "[RtlInitAnsiString] '%s' (LR=0x%08X)\n", sbuf, static_cast<uint32_t>(cpu.lr));
            if (len == 0 && src_ptr) {
                uint8_t raw[16]{};
                mem.read_bytes(src_ptr, raw, 16);
                std::fprintf(stderr, "  raw@0x%08X: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
                             src_ptr, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], raw[8], raw[9], raw[10], raw[11]);
            }
            if (dst_ptr) {
                uint8_t hdr[4] = {
                    static_cast<uint8_t>(len >> 8), static_cast<uint8_t>(len & 0xFFU),
                    static_cast<uint8_t>((len + 1) >> 8), static_cast<uint8_t>((len + 1) & 0xFFU)
                };
                mem.write_bytes(dst_ptr, hdr, 4);
                mem.write_be32(dst_ptr + 4, src_ptr);
            }
            return true;
        }
        case 0x0130: { // RtlLeaveCriticalSection
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (cs_ptr) {
                uint32_t owner = 0;
                uint32_t recursion = 0;
                if (!mem.read_be32(cs_ptr + 0x18, owner) || !mem.read_be32(cs_ptr + 0x14, recursion) ||
                    owner != thread.thread_id || recursion == 0) {
                    cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                    return true;
                }
                --recursion;
                mem.write_be32(cs_ptr + 0x14, recursion);
                if (recursion == 0) {
                    mem.write_be32(cs_ptr + 0x18, 0U);
                    mem.write_be32(cs_ptr + 0x10, 0xFFFFFFFFU);
                }
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0141: { // RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION cs) -> BOOLEAN
            const uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (!cs_ptr) {
                cpu.gpr[3] = 0;
                return true;
            }
            uint32_t owner = 0;
            uint32_t recursion = 0;
            if (!mem.read_be32(cs_ptr + 0x18U, owner) ||
                !mem.read_be32(cs_ptr + 0x14U, recursion)) {
                cpu.gpr[3] = 0;
                return true;
            }
            if (owner != 0 && owner != thread.thread_id) {
                cpu.gpr[3] = 0;
                return true;
            }
            mem.write_be32(cs_ptr + 0x18U, thread.thread_id);
            mem.write_be32(cs_ptr + 0x14U, recursion + 1U);
            uint32_t lock_count = 0xFFFFFFFFU;
            if (mem.read_be32(cs_ptr + 0x10U, lock_count)) {
                mem.write_be32(cs_ptr + 0x10U, lock_count + 1U);
            }
            cpu.gpr[3] = 1;
            return true;
        }
        case 0x01FF: { // XAudioGetSpeakerConfig(DWORD* config)
            const uint32_t config_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (!config_ptr || !mem.write_be32(config_ptr, 0x00010001U)) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            cpu.gpr[3] = 0; // S_OK; default 5.1-capable speaker configuration
            return true;
        }
        case 0x01F3: { // XAudioRegisterRenderDriverClient(client_pair*, driver_handle*)
            const uint32_t client_pair = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t driver_out = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t callback = 0;
            uint32_t context = 0;
            if (!client_pair || !driver_out ||
                !mem.read_be32(client_pair, callback) ||
                !mem.read_be32(client_pair + 4U, context) ||
                audio_clients_.size() >= 8U) {
                cpu.gpr[3] = audio_clients_.size() >= 8U ? 0x8007000EU : 0x80070057U;
                return true;
            }
            (void)callback;
            (void)context;
            const uint32_t driver = 0x41550000U | static_cast<uint32_t>(audio_clients_.size());
            if (!mem.write_be32(driver_out, driver)) {
                cpu.gpr[3] = 0x80070057U;
                return true;
            }
            std::fprintf(stderr, "[XAUDIO] RegisterRenderDriverClient callback=0x%08X context=0x%08X -> driver=0x%08X\n",
                         callback, context, driver);
            audio_clients_.push_back(driver);

            const uint32_t tid = next_thread_id_++;
            const uint32_t thandle = next_handle_++;
            const uint32_t stack_base = 0x71000000U + (tid * 0x100000U);
            const uint32_t pcr_addr   = 0x70100000U + (tid * 0x1000U);
            GuestThread audio_t{};
            audio_t.handle = thandle;
            audio_t.thread_id = tid;
            audio_t.stack_base = stack_base;
            audio_t.stack_size = 0x10000U;
            audio_t.suspended = false;
            audio_t.waiting = false;
            uint8_t krnl_idx = 0;
            for (size_t i = 0; i < lib_names_.size(); ++i) {
                if (lib_names_[i] == "xboxkrnl.exe") { krnl_idx = static_cast<uint8_t>(i); break; }
            }
            const uint32_t ret_stub = 0x3100FFE0U;
            const uint32_t ctx_ptr_addr = 0x3100FFD0U + static_cast<uint32_t>(audio_clients_.size() - 1U) * 4U;
            mem.allocate_range(0x3100F000U, 0x1000U);
            mem.write_be32(ctx_ptr_addr, context);
            mem.write_be32(ret_stub, (1U << 26) | (static_cast<uint32_t>(krnl_idx) << 16) | 0x01F6U);
            init_thread_cpu(audio_t.cpu, mem, callback, stack_base, 0x10000U, pcr_addr, tid);
            audio_t.cpu.gpr[3] = ctx_ptr_addr;
            audio_t.cpu.lr = ret_stub;
            threads_.push_back(std::move(audio_t));
            audio_client_infos_.push_back({driver, callback, ctx_ptr_addr, tid});

            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01F4: { // XAudioUnregisterRenderDriverClient(driver_handle)
            const uint32_t driver = static_cast<uint32_t>(cpu.gpr[3]);
            std::printf("[XAUDIO] UnregisterRenderDriverClient driver=0x%08X (LR=0x%08X)\n",
                        driver, static_cast<uint32_t>(cpu.lr));
            auto it = std::find(audio_clients_.begin(), audio_clients_.end(), driver);
            if (it == audio_clients_.end()) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            audio_clients_.erase(it);
            audio_client_infos_.erase(
                std::remove_if(audio_client_infos_.begin(), audio_client_infos_.end(),
                               [driver](const AudioClientInfo& ac) { return ac.handle == driver; }),
                audio_client_infos_.end());
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01F5: { // XAudioSubmitRenderDriverFrame(driver_handle, samples_ptr)
            const uint32_t samples_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            static int sub_cnt = 0;
            if (sub_cnt < 3) {
                ++sub_cnt;
                std::fprintf(stderr, "[XAUDIO-SUBMIT] #%d samples_ptr=0x%08X\n", sub_cnt, samples_ptr);
            }
            if (samples_ptr != 0U) {
#ifdef _WIN32
                uint8_t buf[256 * 6 * 4]{};
                if (mem.read_bytes(samples_ptr, buf, sizeof(buf))) {
                    static int audio_diag = 0;
                    if (audio_diag < 10) {
                        float peak = 0.0f;
                        for (size_t i = 0; i + 3 < sizeof(buf); i += 4) {
                            uint32_t u = (uint32_t(buf[i]) << 24) | (uint32_t(buf[i+1]) << 16) | (uint32_t(buf[i+2]) << 8) | buf[i+3];
                            float f = 0.0f;
                            std::memcpy(&f, &u, 4);
                            if (std::isfinite(f)) peak = std::max(peak, std::fabs(f));
                        }
                        if (peak > 1e-5f || audio_diag == 0) {
                            ++audio_diag;
                            auto rd_f = [&](int ch, int s) {
                                size_t o = (size_t(ch) * 256 + s) * 4;
                                uint32_t u = (uint32_t(buf[o]) << 24) | (uint32_t(buf[o+1]) << 16) | (uint32_t(buf[o+2]) << 8) | buf[o+3];
                                float f = 0.0f; std::memcpy(&f, &u, 4); return f;
                            };
                            std::fprintf(stderr, "[XAUDIO-PEAK] #%d peak=%.4f ch0=(%.3f,%.3f) ch1=(%.3f,%.3f) ch2=(%.3f,%.3f)\n",
                                         audio_diag, peak, rd_f(0,0), rd_f(0,1), rd_f(1,0), rd_f(1,1), rd_f(2,0), rd_f(2,1));
                        }
                    }
                    g_wave_out.submit_51_float_be(buf);
                }
#endif
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01F6: { // Synthetic XAudioRenderCallbackReturn / GPU IRQ return
            thread.waiting = true;
            if (thread.thread_id == gpu_irq_thread_id_ && pending_gpu_irq_mask_ != 0U) {
                uint32_t next_src = 0;
                while (((pending_gpu_irq_mask_ >> next_src) & 1U) == 0U) ++next_src;
                pending_gpu_irq_mask_ &= ~(1U << next_src);
                dispatch_gpu_interrupt(mem, next_src);
            }
            out_yield = true;
            return true;
        }
        case 0x01F7: { // Synthetic XexLoadImage DllMain return
            auto it = dll_attach_return_lrs_.find(thread.thread_id);
            if (it != dll_attach_return_lrs_.end()) {
                cpu.lr = it->second;
                dll_attach_return_lrs_.erase(it);
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS from XexLoadImage
            return true;
        }
        case 0x01F9: { // Synthetic KeInsertQueueDpc routine return
            auto it = dpc_return_lrs_.find(thread.thread_id);
            if (it != dpc_return_lrs_.end() && !it->second.empty()) {
                cpu.lr = it->second.back();
                it->second.pop_back();
            }
            cpu.gpr[3] = 1; // TRUE: DPC inserted
            return true;
        }
        case 0x01F8: { // XAudioGetVoiceCategoryVolume(category, float* volume)
            const uint32_t volume_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (!volume_ptr || !mem.write_be32(volume_ptr, 0x3F800000U)) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x034D: { // XAudioEnableDucker(BOOL enable)
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0224: { // XMACreateContext(lpdword_t context_out_ptr)
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (xma_pool_base_ == 0U) {
                xma_pool_base_ = next_phys_addr_;
                next_phys_addr_ += 0x10000U;
                mem.allocate_range(xma_pool_base_, 0x10000U);
                xma_pool_used_.assign(320U, 0U);
            }
            uint32_t ctx_ptr = 0U;
            for (uint32_t i = 0; i < xma_pool_used_.size(); ++i) {
                if (xma_pool_used_[i] == 0U) {
                    xma_pool_used_[i] = 1U;
                    ctx_ptr = xma_pool_base_ + i * 64U;
                    uint8_t zeros[64]{};
                    mem.write_bytes(ctx_ptr, zeros, 64U);
                    break;
                }
            }
            if (out_ptr) mem.write_be32(out_ptr, ctx_ptr);
            static int xma_create_log = 0;
            if (xma_create_log < 5) {
                ++xma_create_log;
                std::fprintf(stderr, "[XMA] XMACreateContext #%d -> 0x%08X LR=0x%08X\n",
                             xma_create_log, ctx_ptr, static_cast<uint32_t>(cpu.lr));
            }
            cpu.gpr[3] = ctx_ptr ? 0U : 0xC0000017U; // STATUS_NO_MEMORY
            return true;
        }
        case 0x0225: { // XMAInitializeContext(context_ptr, context_init)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t init_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (!ctx_ptr || !init_ptr) {
                cpu.gpr[3] = 0x80004005U;
                return true;
            }
            uint32_t in0_ptr = 0, in0_cnt = 0, in1_ptr = 0, in1_cnt = 0, in_ro = 0;
            uint32_t out_ptr = 0, out_cnt = 0, work_ptr = 0, sub_dec = 0, ch_cnt = 0, sr = 0;
            uint32_t loop_start = 0, loop_end = 0;
            uint8_t loop_bytes[4]{};
            mem.read_be32(init_ptr + 0x00, in0_ptr);
            mem.read_be32(init_ptr + 0x04, in0_cnt);
            mem.read_be32(init_ptr + 0x08, in1_ptr);
            mem.read_be32(init_ptr + 0x0C, in1_cnt);
            mem.read_be32(init_ptr + 0x10, in_ro);
            mem.read_be32(init_ptr + 0x14, out_ptr);
            mem.read_be32(init_ptr + 0x18, out_cnt);
            mem.read_be32(init_ptr + 0x1C, work_ptr);
            mem.read_be32(init_ptr + 0x20, sub_dec);
            mem.read_be32(init_ptr + 0x24, ch_cnt);
            mem.read_be32(init_ptr + 0x28, sr);
            mem.read_be32(init_ptr + 0x2C, loop_start);
            mem.read_be32(init_ptr + 0x30, loop_end);
            mem.read_bytes(init_ptr + 0x34, loop_bytes, 4);

            uint8_t zeros[64]{};
            mem.write_bytes(ctx_ptr, zeros, 64U);
            const uint32_t dw0 = (in0_cnt & 0xFFFU) |
                                 ((static_cast<uint32_t>(loop_bytes[0]) & 0xFFU) << 12) |
                                 ((out_cnt & 0x1FU) << 22);
            const uint32_t dw1 = (in1_cnt & 0xFFFU) |
                                 ((static_cast<uint32_t>(loop_bytes[1]) & 0x7U) << 14) |
                                 ((static_cast<uint32_t>(loop_bytes[2]) & 0x7U) << 17) |
                                 ((sub_dec & 0xFU) << 20) |
                                 ((sr & 0x3U) << 27) |
                                 ((ch_cnt >= 1U ? 1U : 0U) << 29);
            mem.write_be32(ctx_ptr + 0x00, dw0);
            mem.write_be32(ctx_ptr + 0x04, dw1);
            mem.write_be32(ctx_ptr + 0x08, in_ro & 0x3FFFFFFU);
            mem.write_be32(ctx_ptr + 0x0C, loop_start & 0x3FFFFFFU);
            mem.write_be32(ctx_ptr + 0x10, loop_end & 0x3FFFFFFU);
            mem.write_be32(ctx_ptr + 0x14, in0_ptr ? (in0_ptr & 0x1FFFFFFFU) : 0U);
            mem.write_be32(ctx_ptr + 0x18, in1_ptr ? (in1_ptr & 0x1FFFFFFFU) : 0U);
            mem.write_be32(ctx_ptr + 0x1C, out_ptr ? (out_ptr & 0x1FFFFFFFU) : 0U);
            mem.write_be32(ctx_ptr + 0x20, work_ptr);
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0226: { // XMAReleaseContext(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (xma_pool_base_ != 0U && ctx_ptr >= xma_pool_base_) {
                const uint32_t idx = (ctx_ptr - xma_pool_base_) / 64U;
                if (idx < xma_pool_used_.size()) xma_pool_used_[idx] = 0U;
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0227: { // XMAEnableContext(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x00, dw0)) {
                dw0 &= ~((1U << 20) | (1U << 21)); // mark input buffers consumed
                mem.write_be32(ctx_ptr + 0x00, dw0);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0228: { // XMADisableContext(context_ptr, wait)
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0229: { // XMAGetOutputBufferWriteOffset(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x00, dw0);
            cpu.gpr[3] = (dw0 >> 27) & 0x1FU;
            return true;
        }
        case 0x022A: { // XMASetOutputBufferReadOffset(context_ptr, value)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t val = static_cast<uint32_t>(cpu.gpr[4]) & 0x1FU;
            uint32_t dw9 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x24, dw9)) {
                dw9 = (dw9 & ~0x1FU) | val;
                mem.write_be32(ctx_ptr + 0x24, dw9);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x022B: { // XMAGetOutputBufferReadOffset(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw9 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x24, dw9);
            cpu.gpr[3] = dw9 & 0x1FU;
            return true;
        }
        case 0x022C: { // XMASetOutputBufferValid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw1 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x04, dw1)) {
                dw1 |= (1U << 31);
                mem.write_be32(ctx_ptr + 0x04, dw1);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x022D: { // XMAIsOutputBufferValid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw1 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x04, dw1);
            cpu.gpr[3] = (dw1 >> 31) & 1U;
            return true;
        }
        case 0x022E: { // XMASetInputBuffer0Valid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x00, dw0)) {
                dw0 |= (1U << 20);
                mem.write_be32(ctx_ptr + 0x00, dw0);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x022F: { // XMAIsInputBuffer0Valid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x00, dw0);
            cpu.gpr[3] = (dw0 >> 20) & 1U;
            return true;
        }
        case 0x0230: { // XMASetInputBuffer1Valid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x00, dw0)) {
                dw0 |= (1U << 21);
                mem.write_be32(ctx_ptr + 0x00, dw0);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0231: { // XMAIsInputBuffer1Valid(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x00, dw0);
            cpu.gpr[3] = (dw0 >> 21) & 1U;
            return true;
        }
        case 0x0232: { // XMASetInputBuffer0(context_ptr, buffer, packet_count)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t buf = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t cnt = static_cast<uint32_t>(cpu.gpr[5]) & 0xFFFU;
            uint32_t dw0 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x00, dw0)) {
                dw0 = (dw0 & ~0xFFFU) | cnt;
                mem.write_be32(ctx_ptr + 0x00, dw0);
                mem.write_be32(ctx_ptr + 0x14, buf ? (buf & 0x1FFFFFFFU) : 0U);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0233: { // XMASetInputBuffer1(context_ptr, buffer, packet_count)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t buf = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t cnt = static_cast<uint32_t>(cpu.gpr[5]) & 0xFFFU;
            uint32_t dw1 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x04, dw1)) {
                dw1 = (dw1 & ~0xFFFU) | cnt;
                mem.write_be32(ctx_ptr + 0x04, dw1);
                mem.write_be32(ctx_ptr + 0x18, buf ? (buf & 0x1FFFFFFFU) : 0U);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0234: { // XMAGetPacketMetadata(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw4 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x10, dw4);
            cpu.gpr[3] = (dw4 >> 26) & 0x1FU;
            return true;
        }
        case 0x0235: { // XMABlockWhileInUse(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw0 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x00, dw0)) {
                dw0 &= ~((1U << 20) | (1U << 21));
                mem.write_be32(ctx_ptr + 0x00, dw0);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0236: { // XMASetLoopData(context_ptr, loop_data)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t loop_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (ctx_ptr && loop_ptr) {
                uint32_t l_dw0 = 0, l_dw1 = 0, l_dw2 = 0, l_dw3 = 0, l_dw4 = 0;
                mem.read_be32(loop_ptr + 0x00, l_dw0);
                mem.read_be32(loop_ptr + 0x04, l_dw1);
                mem.read_be32(loop_ptr + 0x0C, l_dw3);
                mem.read_be32(loop_ptr + 0x10, l_dw4);
                uint32_t c_dw0 = 0, c_dw1 = 0;
                mem.read_be32(ctx_ptr + 0x00, c_dw0);
                mem.read_be32(ctx_ptr + 0x04, c_dw1);
                c_dw0 = (c_dw0 & ~(0xFFU << 12)) | (l_dw0 & (0xFFU << 12));
                c_dw1 = (c_dw1 & ~(0xFFU << 12)) | (l_dw1 & (0xFFU << 12));
                mem.write_be32(ctx_ptr + 0x00, c_dw0);
                mem.write_be32(ctx_ptr + 0x04, c_dw1);
                mem.write_be32(ctx_ptr + 0x0C, l_dw3 & 0x3FFFFFFU);
                mem.write_be32(ctx_ptr + 0x10, l_dw4 & 0x3FFFFFFU);
                (void)l_dw2;
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0237: { // XMASetInputBufferReadOffset(context_ptr, value)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t val = static_cast<uint32_t>(cpu.gpr[4]) & 0x3FFFFFFU;
            uint32_t dw2 = 0;
            if (ctx_ptr && mem.read_be32(ctx_ptr + 0x08, dw2)) {
                dw2 = (dw2 & ~0x3FFFFFFU) | val;
                mem.write_be32(ctx_ptr + 0x08, dw2);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0238: { // XMAGetInputBufferReadOffset(context_ptr)
            const uint32_t ctx_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dw2 = 0;
            if (ctx_ptr) mem.read_be32(ctx_ptr + 0x08, dw2);
            cpu.gpr[3] = dw2 & 0x3FFFFFFU;
            return true;
        }
        case 0x0133: { // RtlMultiByteToUnicodeN(UnicodeString, MaxBytesInUnicodeString, BytesInUnicodeString, MultiByteString, BytesInMultiByteString)
            const uint32_t dst_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t max_bytes = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t out_len_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t src_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t src_bytes = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t count = std::min<uint32_t>(src_bytes, max_bytes / 2U);
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t ch = 0;
                if (src_ptr) mem.read_bytes(src_ptr + i, &ch, 1U);
                if (dst_ptr) {
                    uint8_t u16[2] = {0U, ch};
                    mem.write_bytes(dst_ptr + i * 2U, u16, 2U);
                }
            }
            if (out_len_ptr) mem.write_be32(out_len_ptr, count * 2U);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0134: { // RtlMultiByteToUnicodeSize(BytesInUnicodeString, MultiByteString, BytesInMultiByteString)
            const uint32_t out_len_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t src_bytes = static_cast<uint32_t>(cpu.gpr[5]);
            if (out_len_ptr) mem.write_be32(out_len_ptr, src_bytes * 2U);
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0143: { // RtlUnicodeToMultiByteN(MultiByteString, MaxBytesInMultiByteString, BytesInMultiByteString, UnicodeString, BytesInUnicodeString)
            const uint32_t dst_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t max_bytes = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t out_len_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t src_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t src_bytes = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t count = std::min<uint32_t>(src_bytes / 2U, max_bytes);
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t u16[2]{};
                if (src_ptr) mem.read_bytes(src_ptr + i * 2U, u16, 2U);
                if (dst_ptr) mem.write_bytes(dst_ptr + i, &u16[1], 1U);
            }
            if (out_len_ptr) mem.write_be32(out_len_ptr, count);
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0144: { // RtlUnicodeToMultiByteSize(BytesInMultiByteString, UnicodeString, BytesInUnicodeString)
            const uint32_t out_len_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t src_bytes = static_cast<uint32_t>(cpu.gpr[5]);
            if (out_len_ptr) mem.write_be32(out_len_ptr, src_bytes / 2U);
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0142: { // RtlAnsiStringToUnicodeString(PUNICODE_STRING dst, PCANSI_STRING src, BOOLEAN alloc)
            uint32_t dst_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t src_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            bool alloc = (cpu.gpr[5] & 0xFFU) != 0;
            uint8_t shdr[4]{};
            uint32_t sbuf = 0;
            uint16_t slen = 0;
            if (src_ptr && mem.read_bytes(src_ptr, shdr, 4) && mem.read_be32(src_ptr + 4, sbuf)) {
                slen = static_cast<uint16_t>((static_cast<uint16_t>(shdr[0]) << 8) | shdr[1]);
            }
            uint16_t ulen = static_cast<uint16_t>(slen * 2);
            uint16_t umax = static_cast<uint16_t>((slen + 1) * 2);
            uint32_t ubuf = 0;
            if (alloc) {
                ubuf = next_heap_addr_;
                next_heap_addr_ += 0x1000U;
                mem.allocate_range(ubuf, 0x1000U);
            } else if (dst_ptr) {
                mem.read_be32(dst_ptr + 4, ubuf);
            }
            if (ubuf && sbuf) {
                for (uint16_t i = 0; i < slen; ++i) {
                    uint8_t ch = 0;
                    mem.read_bytes(sbuf + i, &ch, 1);
                    uint8_t wch[2] = { 0, ch };
                    mem.write_bytes(ubuf + i * 2, wch, 2);
                }
                uint8_t nul[2] = { 0, 0 };
                mem.write_bytes(ubuf + slen * 2, nul, 2);
            }
            if (dst_ptr) {
                uint8_t dhdr[4] = {
                    static_cast<uint8_t>(ulen >> 8), static_cast<uint8_t>(ulen & 0xFFU),
                    static_cast<uint8_t>(umax >> 8), static_cast<uint8_t>(umax & 0xFFU)
                };
                mem.write_bytes(dst_ptr, dhdr, 4);
                mem.write_be32(dst_ptr + 4, ubuf);
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0152: // KeTlsAlloc
        case 0x013E:
            cpu.gpr[3] = next_tls_slot_++;
            return true;
        case 0x0153: // KeTlsFree
            cpu.gpr[3] = 1; // TRUE
            return true;
        case 0x0155:   // KeTlsSetValue(slot, value)
        case 0x0140: {
            uint32_t slot = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t val = static_cast<uint32_t>(cpu.gpr[4]);
            thread.tls_values[slot] = val;
            cpu.gpr[3] = 1; // TRUE
            return true;
        }
        case 0x0154:   // KeTlsGetValue(slot)
        case 0x013F: {
            uint32_t slot = static_cast<uint32_t>(cpu.gpr[3]);
            auto it = thread.tls_values.find(slot);
            cpu.gpr[3] = (it != thread.tls_values.end()) ? it->second : 0;
            return true;
        }
        case 0x0135: { // RtlNtStatusToDosError(NTSTATUS Status)
            uint32_t st = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t dos = 317U; // ERROR_MR_MID_NOT_FOUND
            switch (st) {
                case 0x00000000U: dos = 0U;    break; // ERROR_SUCCESS
                case 0x80000006U: dos = 18U;   break; // STATUS_NO_MORE_FILES -> ERROR_NO_MORE_FILES
                case 0xC0000002U:                     // STATUS_NOT_IMPLEMENTED
                case 0xC0000010U: dos = 1U;    break; // STATUS_INVALID_DEVICE_REQUEST -> ERROR_INVALID_FUNCTION
                case 0xC0000008U: dos = 6U;    break; // STATUS_INVALID_HANDLE -> ERROR_INVALID_HANDLE
                case 0xC000000DU: dos = 87U;   break; // STATUS_INVALID_PARAMETER -> ERROR_INVALID_PARAMETER
                case 0xC000000FU: dos = 2U;    break; // STATUS_NO_SUCH_FILE -> ERROR_FILE_NOT_FOUND
                case 0xC0000011U: dos = 38U;   break; // STATUS_END_OF_FILE -> ERROR_HANDLE_EOF
                case 0xC0000022U:                     // STATUS_ACCESS_DENIED
                case 0xC00000BAU: dos = 5U;    break; // STATUS_FILE_IS_A_DIRECTORY -> ERROR_ACCESS_DENIED
                case 0xC0000034U: dos = 2U;    break; // STATUS_OBJECT_NAME_NOT_FOUND -> ERROR_FILE_NOT_FOUND
                case 0x00000103U: dos = 997U;  break; // STATUS_PENDING -> ERROR_IO_PENDING
                case 0x80000005U: dos = 234U;  break; // STATUS_BUFFER_OVERFLOW -> ERROR_MORE_DATA
                case 0xC0000001U: dos = 31U;   break; // STATUS_UNSUCCESSFUL -> ERROR_GEN_FAILURE
                case 0xC0000035U: dos = 183U;  break; // STATUS_OBJECT_NAME_COLLISION -> ERROR_ALREADY_EXISTS
                case 0xC000003AU: dos = 3U;    break; // STATUS_OBJECT_PATH_NOT_FOUND -> ERROR_PATH_NOT_FOUND
                case 0xC0000043U: dos = 32U;   break; // STATUS_SHARING_VIOLATION -> ERROR_SHARING_VIOLATION
                case 0xC0000103U: dos = 267U;  break; // STATUS_NOT_A_DIRECTORY -> ERROR_DIRECTORY
                case 0xC0000225U: dos = 1168U; break; // STATUS_NOT_FOUND -> ERROR_NOT_FOUND
                default: break;
            }
            cpu.gpr[3] = dos;
            return true;
        }
        case 0x013A: { // _snprintf(char* buffer, size_t count, const char* format, ...)
            uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t max_cnt = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t fmt_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            if (!out_ptr || !fmt_ptr || max_cnt == 0) {
                cpu.gpr[3] = static_cast<uint64_t>(-1);
                return true;
            }
            const std::string fmt = probe_guest_ascii(mem, fmt_ptr, 512);
            auto get_arg = [&](int idx) -> uint32_t {
                if (idx < 5) {
                    return static_cast<uint32_t>(cpu.gpr[6 + idx]);
                }
                uint32_t v = 0;
                mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U + static_cast<uint32_t>(idx - 5) * 4U, v);
                return v;
            };
            std::string formatted;
            int arg_idx = 0;
            for (size_t i = 0; i < fmt.size(); ++i) {
                if (fmt[i] != '%' || i + 1 >= fmt.size()) {
                    formatted.push_back(fmt[i]);
                    continue;
                }
                size_t j = i + 1;
                std::string spec = "%";
                while (j < fmt.size() && (fmt[j] == '0' || fmt[j] == '-' || fmt[j] == '+' ||
                       (fmt[j] >= '0' && fmt[j] <= '9') || fmt[j] == 'l')) {
                    if (fmt[j] != 'l') spec.push_back(fmt[j]);
                    ++j;
                }
                if (j >= fmt.size()) break;
                char conv = fmt[j];
                i = j;
                if (conv == '%') {
                    formatted.push_back('%');
                    continue;
                }
                uint32_t val = get_arg(arg_idx++);
                char tmp[128]{};
                if (conv == 's') {
                    formatted += probe_guest_ascii(mem, val, 256);
                } else if (conv == 'c') {
                    formatted.push_back(static_cast<char>(val & 0xFFU));
                } else if (conv == 'd' || conv == 'i') {
                    spec.push_back('d');
                    std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<int32_t>(val));
                    formatted += tmp;
                } else if (conv == 'u' || conv == 'x' || conv == 'X') {
                    spec.push_back(conv);
                    std::snprintf(tmp, sizeof(tmp), spec.c_str(), val);
                    formatted += tmp;
                } else {
                    formatted.push_back(conv);
                }
            }
            const uint32_t write_len = std::min<uint32_t>(static_cast<uint32_t>(formatted.size()), max_cnt - 1U);
            if (write_len > 0) {
                mem.write_bytes(out_ptr, formatted.data(), write_len);
            }
            uint8_t nul = 0;
            mem.write_bytes(out_ptr + write_len, &nul, 1);
            cpu.gpr[3] = static_cast<uint64_t>(formatted.size() < max_cnt ? formatted.size() : static_cast<size_t>(-1));
            return true;
        }
        case 0x0136: { // RtlTimeToTimeFields(PLARGE_INTEGER Time, PTIME_FIELDS TimeFields)
            uint32_t tf_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (tf_ptr) {
                auto w16 = [&](uint32_t off, uint16_t v) {
                    uint8_t b[2] = { static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v & 0xFFU) };
                    mem.write_bytes(tf_ptr + off, b, 2);
                };
                w16(0, 2026); w16(2, 11); w16(4, 28);
                w16(6, 20);   w16(8, 0);  w16(10, 0);
                w16(12, 0);   w16(14, 6);
            }
            cpu.gpr[3] = 1;
            return true;
        }
        case 0x018F: { // XeCryptShaInit(pState)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            Sha1Ctx ctx;
            sha1_init(&ctx);
            sha1_contexts_[state_ptr] = ctx;
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x018F, "XeCryptShaInit", "void(PXECRYPT_SHA_STATE)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0190: { // XeCryptShaUpdate(pState, pbIn, cbIn)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t data_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t len       = static_cast<uint32_t>(cpu.gpr[5]);
            if (len > 0) {
                std::vector<uint8_t> buf(len);
                if (mem.read_bytes(data_ptr, buf.data(), len)) {
                    sha1_update(&sha1_contexts_[state_ptr], buf.data(), len);
                }
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0190, "XeCryptShaUpdate", "void(PXECRYPT_SHA_STATE, const BYTE*, DWORD)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, data_ptr, len, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0191: { // XeCryptShaFinal(pState, pbOut)
            uint32_t state_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_ptr   = static_cast<uint32_t>(cpu.gpr[4]);
            uint8_t digest[20]{};
            sha1_final(&sha1_contexts_[state_ptr], digest);
            if (out_ptr) {
                mem.write_bytes(out_ptr, digest, 20);
            }
            sha1_contexts_.erase(state_ptr);
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0191, "XeCryptShaFinal", "void(PXECRYPT_SHA_STATE, BYTE*)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {state_ptr, out_ptr, 0, 0, 0, 0, 0, 0}, 0, 0, "Confirmed via Xenia xboxkrnl_table.inc"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0192: { // XeCryptSha(pbInp1, cbInp1, pbInp2, cbInp2, pbInp3, cbInp3, pbOut, cbOut)
            const uint32_t in_ptrs[3] = {
                static_cast<uint32_t>(cpu.gpr[3]),
                static_cast<uint32_t>(cpu.gpr[5]),
                static_cast<uint32_t>(cpu.gpr[7])
            };
            const uint32_t in_lens[3] = {
                static_cast<uint32_t>(cpu.gpr[4]),
                static_cast<uint32_t>(cpu.gpr[6]),
                static_cast<uint32_t>(cpu.gpr[8])
            };
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[9]);
            const uint32_t out_len = static_cast<uint32_t>(cpu.gpr[10]);

            std::vector<uint8_t> combined;
            for (int i = 0; i < 3; ++i) {
                if (in_ptrs[i] != 0 && in_lens[i] > 0 && in_lens[i] <= 0x01000000U) {
                    const size_t old_sz = combined.size();
                    combined.resize(old_sz + in_lens[i]);
                    if (!mem.read_bytes(in_ptrs[i], combined.data() + old_sz, in_lens[i])) {
                        cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                        return true;
                    }
                }
            }
            uint8_t digest[20]{};
            compute_sha1(combined, digest);
            if (out_ptr != 0 && out_len > 0) {
                const uint32_t to_write = std::min<uint32_t>(out_len, 20U);
                mem.write_bytes(out_ptr, digest, to_write);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0192, "XeCryptSha",
                "void(const BYTE*, DWORD, const BYTE*, DWORD, const BYTE*, DWORD, BYTE*, DWORD)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {in_ptrs[0], in_lens[0], in_ptrs[1], in_lens[1], in_ptrs[2], in_lens[2], out_ptr, out_len},
                0, 0, "Confirmed via 88-byte input and 20-byte (0x14) SHA-1 output"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0256: { // XeKeysConsolePrivateKeySign(const BYTE* pbHash, PVOID pbOutputCertSig)
            const uint32_t hash_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t out_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            if (!hash_ptr || !out_ptr) {
                cpu.gpr[3] = 0; // FALSE
                return true;
            }
            uint8_t hash_buf[20]{};
            uint8_t out_buf[0x228]{};
            if (!mem.read_bytes(hash_ptr, hash_buf, sizeof(hash_buf)) ||
                !mem.read_bytes(out_ptr, out_buf, sizeof(out_buf))) {
                cpu.gpr[3] = 0; // FALSE
                return true;
            }
            std::memset(out_buf, 0, sizeof(out_buf));
            // XE_CONSOLE_CERTIFICATE size = 0x1A8 (big-endian uint16 at +0x00)
            out_buf[0] = 0x01;
            out_buf[1] = 0xA8;
            mem.write_bytes(out_ptr, out_buf, sizeof(out_buf));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0256, "XeKeysConsolePrivateKeySign",
                "BOOL(const BYTE* pbHash, PVOID pbOutputCertSig)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {hash_ptr, out_ptr, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via 20-byte SHA-1 input and 0x228-byte XE_CONSOLE_SIGNATURE output"
            });
            cpu.gpr[3] = 1; // TRUE
            return true;
        }
        case 0x024E: { // XeKeysObscureKey(input, output)
            const uint32_t in_ptr  = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint8_t buf[16]{};
            if (in_ptr != 0U && out_ptr != 0U && mem.read_bytes(in_ptr, buf, 16U)) {
                for (uint8_t& b : buf) b ^= 0x5AU;
                mem.write_bytes(out_ptr, buf, 16U);
            }
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x0251: { // XeKeysAesCbcUsingKey(obscured_key, inp_ptr, inp_size, out_ptr, feed_ptr, encrypt)
            const uint32_t key_ptr  = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t inp_ptr  = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t inp_size = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t out_ptr  = static_cast<uint32_t>(cpu.gpr[6]);
            uint8_t key[16]{};
            if (key_ptr != 0U) mem.read_bytes(key_ptr, key, 16U);
            if (inp_ptr != 0U && out_ptr != 0U && inp_size > 0U && inp_size <= 0x1000000U) {
                std::vector<uint8_t> buf(inp_size);
                if (mem.read_bytes(inp_ptr, buf.data(), inp_size)) {
                    for (uint32_t i = 0; i < inp_size; ++i) {
                        buf[i] ^= static_cast<uint8_t>(key[i & 15U] ^ 0x5AU);
                    }
                    mem.write_bytes(out_ptr, buf.data(), inp_size);
                }
            }
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x0249: // XeKeysHmacSha(key_num, inp1, sz1, inp2, sz2, inp3, sz3, out, out_sz)
        case 0x024F: { // XeKeysHmacShaUsingKey(obscured_key, inp1, sz1, inp2, sz2, inp3, sz3, out, out_sz)
            uint8_t key[16]{};
            if (ordinal == 0x024FU && cpu.gpr[3] != 0U) {
                mem.read_bytes(static_cast<uint32_t>(cpu.gpr[3]), key, 16U);
            } else {
                key[0] = static_cast<uint8_t>(cpu.gpr[3] & 0xFFU);
            }
            uint32_t out_sz = 0U;
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, out_sz);
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[10]);
            uint64_t h = 14695981039346656037ULL;
            auto mix_mem = [&](uint32_t ptr, uint32_t sz) {
                if (ptr == 0U || sz == 0U || sz > 0x1000000U) return;
                std::vector<uint8_t> tmp(sz);
                if (mem.read_bytes(ptr, tmp.data(), sz)) {
                    for (uint8_t b : tmp) { h ^= b; h *= 1099511628211ULL; }
                }
            };
            for (uint8_t b : key) { h ^= b; h *= 1099511628211ULL; }
            mix_mem(static_cast<uint32_t>(cpu.gpr[4]), static_cast<uint32_t>(cpu.gpr[5]));
            mix_mem(static_cast<uint32_t>(cpu.gpr[6]), static_cast<uint32_t>(cpu.gpr[7]));
            mix_mem(static_cast<uint32_t>(cpu.gpr[8]), static_cast<uint32_t>(cpu.gpr[9]));
            if (out_ptr != 0U && out_sz > 0U && out_sz <= 64U) {
                std::vector<uint8_t> digest(out_sz);
                for (uint32_t i = 0; i < out_sz; ++i) {
                    h ^= (h >> 12); h ^= (h << 25); h ^= (h >> 27);
                    digest[i] = static_cast<uint8_t>((h * 0x2545F4914F6CDD1DULL) >> 56);
                }
                mem.write_bytes(out_ptr, digest.data(), out_sz);
            }
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x0194: // XexCheckExecutablePrivilege
            cpu.gpr[3] = 0; // FALSE (retail privilege)
            return true;
        case 0x0195: { // XexGetModuleHandle(PSZ moduleName, PHANDLE moduleHandle)
            uint32_t name_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_handle_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (name_ptr == 0) {
                if (out_handle_ptr) mem.write_be32(out_handle_ptr, 0x80000001U);
                cpu.gpr[3] = 0; // STATUS_SUCCESS
            } else {
                char mod[64]{};
                for (int i = 0; i < 63; ++i) {
                    uint8_t ch = 0;
                    if (!mem.read_bytes(name_ptr + i, &ch, 1) || ch == 0) break;
                    mod[i] = static_cast<char>(ch);
                }
                if (std::strcmp(mod, "xam.xex") == 0) {
                    if (out_handle_ptr) mem.write_be32(out_handle_ptr, 0x30008000U);
                    cpu.gpr[3] = 0; // STATUS_SUCCESS
                } else if (std::strcmp(mod, "xboxkrnl.exe") == 0) {
                    if (out_handle_ptr) mem.write_be32(out_handle_ptr, 0x30008100U);
                    cpu.gpr[3] = 0; // STATUS_SUCCESS
                } else {
                    uint32_t found_handle = 0;
                    for (const auto& lm : loaded_modules_) {
                        if (lm.name == mod) {
                            found_handle = lm.handle;
                            break;
                        }
                    }
                    if (found_handle != 0) {
                        if (out_handle_ptr) mem.write_be32(out_handle_ptr, found_handle);
                        cpu.gpr[3] = 0; // STATUS_SUCCESS
                    } else {
                        if (out_handle_ptr) mem.write_be32(out_handle_ptr, 0);
                        cpu.gpr[3] = 0xC0000225U; // STATUS_NOT_FOUND
                    }
                }
            }
            return true;
        }
        case 0x0197: { // XexGetProcedureAddress(moduleHandle, ordinal_or_name, out_fn_ptr)
            uint32_t mod_handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t ordinal_or_name = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t out_fn_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            if (!out_fn_ptr) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }

            // System modules (xam.xex / xboxkrnl.exe) use dynamic HLE thunk traps
            if (mod_handle == 0x30008000U || mod_handle == 0x30008100U) {
                const char* target_lib = (mod_handle == 0x30008000U) ? "xam.xex" : "xboxkrnl.exe";
                uint8_t target_idx = xam_lib_idx_;
                bool found_lib = false;
                for (size_t i = 0; i < lib_names_.size(); ++i) {
                    if (lib_names_[i] == target_lib) {
                        target_idx = static_cast<uint8_t>(i);
                        found_lib = true;
                        break;
                    }
                }
                if (!found_lib) {
                    target_idx = static_cast<uint8_t>(lib_names_.size());
                    lib_names_.push_back(target_lib);
                }
                uint32_t thunk_addr = 0x31000000U + (next_dyn_thunk_++ * 4U);
                uint32_t trap_insn = (1U << 26) | (static_cast<uint32_t>(target_idx) << 16) | (ordinal_or_name & 0xFFFFU);
                mem.write_be32(thunk_addr, trap_insn);
                mem.write_be32(out_fn_ptr, thunk_addr);
                cpu.gpr[3] = 0; // STATUS_SUCCESS
                return true;
            }

            // Loaded user XEX2 module (e.g. XMediaFacade_default.xex)
            const GuestModule* mod = nullptr;
            for (const auto& lm : loaded_modules_) {
                if (lm.handle == mod_handle) {
                    mod = &lm;
                    break;
                }
            }
            if (!mod) {
                std::fprintf(stderr, "[XexGetProcedureAddress] Invalid module handle=0x%08X ord/name=0x%08X (LR=0x%08X)\n",
                             mod_handle, ordinal_or_name, static_cast<uint32_t>(cpu.lr));
                mem.write_be32(out_fn_ptr, 0);
                cpu.gpr[3] = 0xC0000008U; // STATUS_INVALID_HANDLE
                return true;
            }

            uint32_t resolved_addr = 0;
            const bool is_name = (ordinal_or_name & 0xFFFF0000U) != 0;
            if (!is_name) {
                const uint32_t ord = ordinal_or_name & 0xFFFFU;
                uint32_t count = 0;
                uint32_t base = 0;
                if (mod->parsed.export_table_addr != 0) {
                    mem.read_be32(mod->parsed.export_table_addr + 0x24U, count);
                    mem.read_be32(mod->parsed.export_table_addr + 0x28U, base);
                }
                if (ord >= base && (ord - base) < mod->export_addresses.size()) {
                    resolved_addr = mod->export_addresses[ord - base];
                }
                if (resolved_addr == 0 && mod->parsed.pe_exports_offset != 0) {
                    const uint32_t exp_va = mod->parsed.info.base_address + mod->parsed.pe_exports_offset;
                    uint32_t pe_base = 0, num_funcs = 0, addr_funcs = 0;
                    mem.read_be32(exp_va + 0x10U, pe_base);
                    mem.read_be32(exp_va + 0x14U, num_funcs);
                    mem.read_be32(exp_va + 0x1CU, addr_funcs);
                    if (ord >= pe_base && (ord - pe_base) < num_funcs) {
                        uint32_t rva = 0;
                        if (mem.read_be32(exp_va + addr_funcs + (ord - pe_base) * 4U, rva) && rva != 0) {
                            resolved_addr = mod->parsed.info.base_address + rva;
                        }
                    }
                }
            } else {
                char fn_name[128]{};
                for (int i = 0; i < 127; ++i) {
                    uint8_t ch = 0;
                    if (!mem.read_bytes(ordinal_or_name + i, &ch, 1) || ch == 0) break;
                    fn_name[i] = static_cast<char>(ch);
                }
                if (mod->parsed.pe_exports_offset != 0) {
                    const uint32_t exp_va = mod->parsed.info.base_address + mod->parsed.pe_exports_offset;
                    uint32_t num_names = 0, addr_funcs = 0, addr_names = 0, addr_ords = 0;
                    mem.read_be32(exp_va + 0x18U, num_names);
                    mem.read_be32(exp_va + 0x1CU, addr_funcs);
                    mem.read_be32(exp_va + 0x20U, addr_names);
                    mem.read_be32(exp_va + 0x24U, addr_ords);
                    for (uint32_t i = 0; i < num_names && i < 4096U; ++i) {
                        uint32_t name_off = 0;
                        if (!mem.read_be32(exp_va + addr_names + i * 4U, name_off)) break;
                        char cand[128]{};
                        for (int j = 0; j < 127; ++j) {
                            uint8_t ch = 0;
                            if (!mem.read_bytes(exp_va + name_off + j, &ch, 1) || ch == 0) break;
                            cand[j] = static_cast<char>(ch);
                        }
                        if (std::strcmp(cand, fn_name) == 0) {
                            uint32_t ord_word = 0;
                            mem.read_be32(exp_va + addr_ords + (i & ~1U) * 2U, ord_word);
                            uint16_t ord_idx = (i & 1U) ? static_cast<uint16_t>(ord_word & 0xFFFFU)
                                                        : static_cast<uint16_t>((ord_word >> 16) & 0xFFFFU);
                            uint32_t fn_rva = 0;
                            if (mem.read_be32(exp_va + addr_funcs + ord_idx * 4U, fn_rva) && fn_rva != 0) {
                                resolved_addr = mod->parsed.info.base_address + fn_rva;
                            }
                            break;
                        }
                    }
                }
            }

            if (resolved_addr == 0) {
                std::fprintf(stderr, "[XexGetProcedureAddress] NOT FOUND mod='%s' ord/name=0x%08X (LR=0x%08X)\n",
                             mod->name.c_str(), ordinal_or_name, static_cast<uint32_t>(cpu.lr));
                mem.write_be32(out_fn_ptr, 0);
                cpu.gpr[3] = 0xC0000139U; // STATUS_ENTRYPOINT_NOT_FOUND
                return true;
            }

            static uint32_t xex_gpa_log = 0;
            if (xex_gpa_log < 32U) {
                ++xex_gpa_log;
                std::fprintf(stderr, "[XexGetProcedureAddress] mod='%s' ord/name=0x%08X -> 0x%08X (LR=0x%08X)\n",
                             mod->name.c_str(), ordinal_or_name, resolved_addr, static_cast<uint32_t>(cpu.lr));
            }
            mem.write_be32(out_fn_ptr, resolved_addr);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0199: { // XexLoadImage(name, type_info, ver, phandle)
            uint32_t name_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            char mod_name[256]{};
            for (int i = 0; i < 255; ++i) {
                uint8_t ch = 0;
                if (!mem.read_bytes(name_ptr + i, &ch, 1) || ch == 0) break;
                mod_name[i] = static_cast<char>(ch);
            }
            if (std::strcmp(mod_name, "xam.xex") == 0) {
                if (handle_ptr) mem.write_be32(handle_ptr, 0x30008000U);
                cpu.gpr[3] = 0;
                return true;
            }
            if (std::strcmp(mod_name, "xboxkrnl.exe") == 0) {
                if (handle_ptr) mem.write_be32(handle_ptr, 0x30008100U);
                cpu.gpr[3] = 0;
                return true;
            }

            for (const auto& lm : loaded_modules_) {
                if (lm.name == mod_name) {
                    if (handle_ptr) mem.write_be32(handle_ptr, lm.handle);
                    cpu.gpr[3] = 0;
                    return true;
                }
            }

            auto resolved = vfs_.resolver().resolve(mod_name);
            if (!resolved) {
                std::fprintf(stderr, "[XexLoadImage] '%s' path not resolved (LR=0x%08X)\n",
                             mod_name, static_cast<uint32_t>(cpu.lr));
                if (handle_ptr) mem.write_be32(handle_ptr, 0);
                cpu.gpr[3] = 0xC000003AU; // STATUS_OBJECT_PATH_NOT_FOUND
                return true;
            }

            Xex2Parsed mod_parsed{};
            std::string err;
            if (parse_xex2_file(resolved->host_path.string(), mod_parsed, err) != X360_OK) {
                std::fprintf(stderr, "[XexLoadImage] '%s' parse failed: %s (LR=0x%08X)\n",
                             mod_name, err.c_str(), static_cast<uint32_t>(cpu.lr));
                if (handle_ptr) mem.write_be32(handle_ptr, 0);
                cpu.gpr[3] = 0xC0000034U; // STATUS_OBJECT_NAME_NOT_FOUND
                return true;
            }

            const uint32_t mod_base = mod_parsed.info.base_address != 0 ? mod_parsed.info.base_address : 0x84000000U;
            const uint32_t mod_size = mod_parsed.info.image_size != 0 ? mod_parsed.info.image_size : 0x00400000U;
            if (!mem.allocate_range(mod_base, mod_size) ||
                load_xex2_into_memory(resolved->host_path.string(), mod_parsed, mem, err) != X360_OK) {
                std::fprintf(stderr, "[XexLoadImage] '%s' load failed: %s (LR=0x%08X)\n",
                             mod_name, err.c_str(), static_cast<uint32_t>(cpu.lr));
                if (handle_ptr) mem.write_be32(handle_ptr, 0);
                cpu.gpr[3] = 0xC0000001U; // STATUS_UNSUCCESSFUL
                return true;
            }

            resolve_module_imports(mod_parsed, mem);
            uint32_t mod_ptr = 0x30080000U + static_cast<uint32_t>(loaded_modules_.size()) * 0x100U;
            std::vector<Xex2SectionInfo> mod_sections;
            register_module_sections(mod_name, mod_parsed, mem, mod_sections);
            std::vector<uint32_t> mod_exports;
            if (mod_parsed.export_table_addr != 0U) {
                uint32_t count = 0;
                uint32_t base = 0;
                mem.read_be32(mod_parsed.export_table_addr + 0x24U, count);
                mem.read_be32(mod_parsed.export_table_addr + 0x28U, base);
                mod_exports.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t off = 0;
                    if (mem.read_be32(mod_parsed.export_table_addr + 0x2CU + i * 4U, off))
                        mod_exports[i] = off + (mod_parsed.info.base_address & 0xFFFF0000U);
                }
                std::fprintf(stderr, "[XEX-EXPORTS] %s base=%u count=%u\n", mod_name, base, count);
            }
            loaded_modules_.push_back({mod_ptr, mod_name, std::move(mod_parsed), std::move(mod_sections), std::move(mod_exports)});
            const auto& stored = loaded_modules_.back().parsed;
            std::fprintf(stderr,
                         "[XexLoadImage] Loaded '%s' handle=0x%08X base=0x%08X size=0x%X entry=0x%08X export_tbl=0x%08X pe_exp=0x%X imports=%zu (LR=0x%08X)\n",
                         mod_name, mod_ptr, stored.info.base_address, stored.info.image_size,
                         stored.info.entry_point, stored.export_table_addr, stored.pe_exports_offset,
                         stored.import_libraries.size(), static_cast<uint32_t>(cpu.lr));
            if (handle_ptr) mem.write_be32(handle_ptr, mod_ptr);
            if (stored.info.entry_point != 0U) {
                uint8_t krnl_idx = 0;
                for (size_t i = 0; i < lib_names_.size(); ++i) {
                    if (lib_names_[i] == "xboxkrnl.exe") { krnl_idx = static_cast<uint8_t>(i); break; }
                }
                const uint32_t dll_ret_stub = 0x3100FFA0U;
                mem.allocate_range(0x3100F000U, 0x1000U);
                mem.write_be32(dll_ret_stub, (1U << 26) | (static_cast<uint32_t>(krnl_idx) << 16) | 0x01F7U);
                dll_attach_return_lrs_[thread.thread_id] = static_cast<uint32_t>(cpu.lr);
                cpu.pc = stored.info.entry_point;
                cpu.lr = dll_ret_stub;
                cpu.gpr[3] = mod_ptr;
                cpu.gpr[4] = 1U; // DLL_PROCESS_ATTACH
                cpu.gpr[5] = 0U;
            } else {
                cpu.gpr[3] = 0; // STATUS_SUCCESS
            }
            return true;
        }
        case 0x0196: { // XexGetModuleSection(HANDLE moduleHandle, PSZ sectionName, PVOID* sectionData, PULONG sectionSize)
            uint32_t name_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t out_addr_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t out_size_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            char sec_name[16]{};
            for (int i = 0; i < 15; ++i) {
                uint8_t ch = 0;
                if (!mem.read_bytes(name_ptr + i, &ch, 1) || ch == 0) break;
                sec_name[i] = static_cast<char>(ch);
            }
            for (const auto& res : resources_) {
                if (std::strncmp(res.name, sec_name, 8) == 0) {
                    if (out_addr_ptr) mem.write_be32(out_addr_ptr, res.address);
                    if (out_size_ptr) mem.write_be32(out_size_ptr, res.size);
                    cpu.gpr[3] = 0; // STATUS_SUCCESS
                    return true;
                }
            }
            std::fprintf(stderr, "[XexGetModuleSection] NOT FOUND: '%s' (LR=0x%08X)\n", sec_name, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0xC0000225U; // STATUS_NOT_FOUND
            return true;
        }
        case 0x01B1: { // VdCallGraphicsNotificationRoutines(...)
            std::fprintf(stderr, "[VD] VdCallGraphicsNotificationRoutines (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01B6: { // VdEnableRingBufferRPtrWriteBack(ptr, block_size_log2)
            uint32_t ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t block_size = static_cast<uint32_t>(cpu.gpr[4]);
            gpu_rptr_writeback_phys_ = ptr;
            uint32_t wb_addr = mem.is_mapped(ptr) ? ptr :
                mem.is_mapped(ptr | 0x40000000U) ? (ptr | 0x40000000U) :
                mem.is_mapped(ptr | 0x80000000U) ? (ptr | 0x80000000U) :
                mem.is_mapped(ptr | 0xC0000000U) ? (ptr | 0xC0000000U) : 0U;
            if (wb_addr) {
                mem.write_be32(wb_addr, gpu_ring_read_index_);
            }
            std::fprintf(stderr, "[VD] VdEnableRingBufferRPtrWriteBack ptr=0x%08X block_size_log2=%u (LR=0x%08X)\n",
                         ptr, block_size, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01B6, "VdEnableRingBufferRPtrWriteBack",
                "void(lpvoid_t, int_t)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ptr, block_size, 0, 0, 0, 0, 0, 0}, 0, 0, "GPU ring buffer rptr writeback"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01B8: { // VdGetClosedCaptionReadyStatus()
            std::fprintf(stderr, "[VD] VdGetClosedCaptionReadyStatus (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01B8, "VdGetClosedCaptionReadyStatus",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Closed caption ready status"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01B9: { // VdGetCurrentDisplayGamma(type_ptr, power_ptr)
            uint32_t type_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t power_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (type_ptr) {
                mem.write_be32(type_ptr, 2U); // 2 = TV (BT.709)
            }
            if (power_ptr) {
                const float power = 2.222222f;
                uint32_t power_bits = 0;
                std::memcpy(&power_bits, &power, 4);
                mem.write_be32(power_ptr, power_bits);
            }
            std::fprintf(stderr, "[VD] VdGetCurrentDisplayGamma type_ptr=0x%08X power_ptr=0x%08X (LR=0x%08X)\n",
                         type_ptr, power_ptr, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01B9, "VdGetCurrentDisplayGamma",
                "void(uint32_t*, float*)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {type_ptr, power_ptr, 0, 0, 0, 0, 0, 0}, 0, 0, "Query display gamma settings"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01BA: { // VdGetCurrentDisplayInformation(X_DISPLAY_INFO* pInfo)
            uint32_t p = static_cast<uint32_t>(cpu.gpr[3]);
            if (p) {
                std::vector<uint8_t> zeros(0x58, 0);
                mem.write_bytes(p, zeros.data(), 0x58);
                mem.write_be16(p + 0x00, 1280U); // front_buffer_width
                mem.write_be16(p + 0x02, 720U);  // front_buffer_height
                mem.write_be16(p + 0x48, 1280U); // display_width
                mem.write_be16(p + 0x4A, 720U);  // display_height
                const float refresh = 60.0f;
                uint32_t refresh_bits = 0;
                std::memcpy(&refresh_bits, &refresh, 4);
                mem.write_be32(p + 0x4C, refresh_bits); // display_refresh_rate
                mem.write_be32(p + 0x50, 0U);    // display_interlaced
                mem.write_be16(p + 0x56, 1280U); // actual_display_width
            }
            std::fprintf(stderr, "[VD] VdGetCurrentDisplayInformation p=0x%08X (LR=0x%08X)\n", p, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01BA, "VdGetCurrentDisplayInformation",
                "void(X_DISPLAY_INFO*)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {p, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "Populated 1280x720 display info"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01BB: { // VdGetDisplayModeOverride(pOverride)
            uint32_t p = static_cast<uint32_t>(cpu.gpr[3]);
            if (p) {
                mem.write_be32(p, 0U);
            }
            std::fprintf(stderr, "[VD] VdGetDisplayModeOverride p=0x%08X (LR=0x%08X)\n", p, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01BB, "VdGetDisplayModeOverride",
                "void(uint32_t*)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {p, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "No display mode override"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01BC: { // VdGetGraphicsAsicID()
            std::fprintf(stderr, "[VD] VdGetGraphicsAsicID -> 0x11 (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01BC, "VdGetGraphicsAsicID",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Returned retail GPU ASIC ID 0x11"
            });
            cpu.gpr[3] = 0x11;
            return true;
        }
        case 0x01BD: { // VdGetSystemCommandBuffer(ptr)
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01C2: { // VdInitializeEngines(unk0, callback, arg, pfp_ptr, me_ptr)
            uint32_t unk0 = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t cb = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t arg = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t pfp = static_cast<uint32_t>(cpu.gpr[6]);
            uint32_t me_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            gpu_diagnostics_.record({"engine_init", cpu.pc, static_cast<uint32_t>(cpu.lr), 0, unk0, pfp, me_ptr, thread.thread_id});
            std::fprintf(stderr, "[VD] VdInitializeEngines unk0=0x%08X cb=0x%08X arg=0x%08X pfp=0x%08X me=0x%08X (LR=0x%08X)\n",
                         unk0, cb, arg, pfp, me_ptr, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01C2, "VdInitializeEngines",
                "DWORD(DWORD, PVOID, PVOID, PVOID, PVOID)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {unk0, cb, arg, pfp, me_ptr, 0, 0, 0}, 0, 0, "GPU microcode engine initialization"
            });
            cpu.gpr[3] = 1;
            return true;
        }
        case 0x01C3: { // VdInitializeRingBuffer(ptr, size_log2)
            uint32_t ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t size_log2 = static_cast<uint32_t>(cpu.gpr[4]);
            gpu_ring_phys_ptr_ = ptr;
            gpu_ring_size_log2_ = size_log2;
            gpu_ring_read_index_ = 0;
            const uint32_t physical_memory_alias = ptr | 0x40000000U;
            const uint32_t cached_alias = ptr | 0x80000000U;
            const uint32_t uncached_alias = ptr | 0xC0000000U;
            const uint32_t mapped_base = mem.is_mapped(ptr) ? ptr :
                mem.is_mapped(physical_memory_alias) ? physical_memory_alias :
                mem.is_mapped(cached_alias) ? cached_alias :
                mem.is_mapped(uncached_alias) ? uncached_alias : 0U;
            gpu_diagnostics_.record({"ring_buffer_init", cpu.pc, static_cast<uint32_t>(cpu.lr), ptr, size_log2, 0, 0, thread.thread_id});
            gpu_diagnostics_.record({"ring_buffer_mapping", cpu.pc, static_cast<uint32_t>(cpu.lr),
                                     ptr, mapped_base, size_log2,
                                     mapped_base && size_log2 <= 28U ? (1U << (size_log2 + 3U)) : 0U,
                                     thread.thread_id});
            std::fprintf(stderr, "[VD] VdInitializeRingBuffer ptr=0x%08X size_log2=%u mapped=0x%08X (LR=0x%08X)\n",
                         ptr, size_log2, mapped_base, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01C3, "VdInitializeRingBuffer",
                "void(lpvoid_t, int_t)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ptr, size_log2, 0, 0, 0, 0, 0, 0}, 0, 0, "DMA command ring buffer init"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01C6: { // VdIsHSIOTrainingSucceeded()
            std::fprintf(stderr, "[VD] VdIsHSIOTrainingSucceeded -> 1 (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01C6, "VdIsHSIOTrainingSucceeded",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "HSIO training check succeeded"
            });
            cpu.gpr[3] = 1;
            return true;
        }
        case 0x01C7: { // VdPersistDisplay(...)
            std::fprintf(stderr, "[VD] VdPersistDisplay (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01C8: { // VdQuerySystemCommandBuffer(...)
            std::fprintf(stderr, "[VD] VdQuerySystemCommandBuffer (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01C9: { // VdQueryVideoFlags()
            // Bit 0: widescreen (1), Bit 1: width >= 1024 (2), Bit 2: width >= 1920 (4)
            std::fprintf(stderr, "[VD] VdQueryVideoFlags -> 0x3 (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01C9, "VdQueryVideoFlags",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Video capability flags: widescreen + HD (0x3)"
            });
            cpu.gpr[3] = 3;
            return true;
        }
        case 0x01C5: { // VdInitializeScalerCommandBuffer
            uint32_t destination = 0;
            uint32_t word_count = 0;
            const uint32_t sp = static_cast<uint32_t>(cpu.gpr[1]);
            mem.read_be32(sp + 0x5CU, destination);
            mem.read_be32(sp + 0x60U, word_count);
            uint32_t stack5c = 0, stack60 = 0, stack64 = 0;
            mem.read_be32(sp + 0x5CU, stack5c);
            mem.read_be32(sp + 0x60U, stack60);
            mem.read_be32(sp + 0x64U, stack64);
            if (word_count > 0x100000U) {
                word_count = 0;
            }
            bool write_ok = destination != 0;
            for (uint32_t i = 0; i < word_count && write_ok; ++i) {
                write_ok = mem.write_be32(destination + i * 4U, 0x80000000U);
            }
            std::fprintf(stderr, "[VD] VdInitializeScalerCommandBuffer sp=%08X +5C=%08X +60=%08X +64=%08X dest=0x%08X words=%u status=%s LR=0x%08X\n",
                         sp, stack5c, stack60, stack64, destination, word_count,
                         write_ok ? "ok" : "invalid", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = write_ok ? word_count : 0U;
            return true;
        }
        case 0x01CA: { // VdQueryVideoMode(XVIDEO_MODE* pVideoMode)
            uint32_t p = static_cast<uint32_t>(cpu.gpr[3]);
            if (p) {
                // X_VIDEO_MODE is 0x30 bytes. Clear the reserved fields as well,
                // since the title inspects the trailing Xenon-specific values.
                const uint8_t zeros[0x30]{};
                mem.write_bytes(p, zeros, sizeof(zeros));
                const float refresh = 60.0f;
                uint32_t refresh_bits = 0;
                std::memcpy(&refresh_bits, &refresh, 4);
                mem.write_be32(p + 0x00, 1280U);       // width
                mem.write_be32(p + 0x04, 720U);        // height
                mem.write_be32(p + 0x08, 0U);          // interlaced
                mem.write_be32(p + 0x0C, 1U);          // widescreen
                mem.write_be32(p + 0x10, 1U);          // hidef
                mem.write_be32(p + 0x14, refresh_bits);// refresh
                mem.write_be32(p + 0x18, 1U);          // video standard (NTSC-M)
                mem.write_be32(p + 0x1C, 0x4AU);       // Xenon unknown_0x8A
                mem.write_be32(p + 0x20, 1U);          // Xenon unknown_0x01
            }
            std::fprintf(stderr, "[VD] VdQueryVideoMode p=0x%08X -> 1280x720@60 (LR=0x%08X)\n", p, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01CA, "VdQueryVideoMode",
                "void(XVIDEO_MODE*)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {p, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "Query 1280x720 video mode"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01D0: // VdSetCGMSOption
        case 0x01D1: // VdSetColorProfileAdjustment
        case 0x01D2: // VdSetCscMatricesOverride
        case 0x01D3: { // VdSetDisplayMode(...)
            std::fprintf(stderr, "[VD] VdSetDisplayMode/Option ordinal=0x%04X (LR=0x%08X)\n", ordinal, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01D4: { // VdSetDisplayModeOverride(...)
            std::fprintf(stderr, "[VD] VdSetDisplayModeOverride (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01D5: { // VdSetGraphicsInterruptCallback(cb, user_data)
            uint32_t cb = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t user_data = static_cast<uint32_t>(cpu.gpr[4]);
            std::fprintf(stderr, "[VD] VdSetGraphicsInterruptCallback cb=0x%08X user_data=0x%08X (LR=0x%08X)\n",
                         cb, user_data, static_cast<uint32_t>(cpu.lr));
            gpu_irq_cb_ = cb;
            gpu_irq_user_data_ = user_data;
            if (cb != 0U && gpu_irq_thread_id_ == 0U) {
                const uint32_t tid = next_thread_id_++;
                const uint32_t thandle = next_handle_++;
                const uint32_t stack_base = 0x71000000U + (tid * 0x100000U);
                const uint32_t pcr_addr   = 0x70100000U + (tid * 0x1000U);
                GuestThread irq_t{};
                irq_t.handle = thandle;
                irq_t.thread_id = tid;
                irq_t.stack_base = stack_base;
                irq_t.stack_size = 0x10000U;
                irq_t.waiting = true;
                init_thread_cpu(irq_t.cpu, mem, cb, stack_base, 0x10000U, pcr_addr, tid);
                uint8_t krnl_idx = 0;
                for (size_t i = 0; i < lib_names_.size(); ++i) {
                    if (lib_names_[i] == "xboxkrnl.exe") { krnl_idx = static_cast<uint8_t>(i); break; }
                }
                const uint32_t ret_stub = 0x3100FFE0U;
                mem.allocate_range(0x3100F000U, 0x1000U);
                mem.write_be32(ret_stub, (1U << 26) | (static_cast<uint32_t>(krnl_idx) << 16) | 0x01F6U);
                irq_t.cpu.lr = ret_stub;
                threads_.push_back(std::move(irq_t));
                gpu_irq_thread_id_ = tid;
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01D5, "VdSetGraphicsInterruptCallback",
                "void(PVOID, PVOID)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {cb, user_data, 0, 0, 0, 0, 0, 0}, 0, 0, "GPU interrupt callback registered"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01D6: // VdSetHDCPOption
        case 0x01D7: // VdSetMacrovisionOption
        case 0x01D8: { // VdSetSystemCommandBuffer(...)
            std::fprintf(stderr, "[VD] VdSetSystemCommandBuffer/Option ordinal=0x%04X (LR=0x%08X)\n", ordinal, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01D9: { // VdSetSystemCommandBufferGpuIdentifierAddress(ptr)
            uint32_t ptr = static_cast<uint32_t>(cpu.gpr[3]);
            std::fprintf(stderr, "[VD] VdSetSystemCommandBufferGpuIdentifierAddress ptr=0x%08X (LR=0x%08X)\n", ptr, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x01D9, "VdSetSystemCommandBufferGpuIdentifierAddress",
                "void(lpvoid_t)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {ptr, 0, 0, 0, 0, 0, 0, 0}, 0, 0, "GPU identifier address set"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01DA: // VdSetWSSData
        case 0x01DB: // VdSetWSSOption
        case 0x01DD: // VdTurnDisplayOff
        case 0x01DE: // VdTurnDisplayOn
        case 0x01DF: { // KiApcNormalRoutineNop
            std::fprintf(stderr, "[VD] Vd display control ordinal=0x%04X (LR=0x%08X)\n", ordinal, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01DC: { // VdShutdownEngines()
            std::fprintf(stderr, "[VD] VdShutdownEngines (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x025B: { // VdSwap(ptr, flags, ...)
            uint32_t arg0 = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t arg1 = static_cast<uint32_t>(cpu.gpr[4]);
            static uint32_t vd_cnt = 0;
            ++vd_cnt;
            extern std::atomic<uint32_t> g_diag_vd_cnt;
            g_diag_vd_cnt.store(vd_cnt, std::memory_order_relaxed);
            if ((vd_cnt % 150U) == 0U || (vd_cnt >= 1265U && (vd_cnt % 10U) == 0U)) {
                std::fprintf(stderr, "[VD-HB] frame=%u\n", vd_cnt);
            }
            if (vd_cnt == 60U || (vd_cnt % 300U) == 0U) dump_cpu_pc_samples();
            if (vd_cnt == 1U || vd_cnt == 1800U) {
                uint32_t sp = static_cast<uint32_t>(cpu.gpr[1]);
                std::fprintf(stderr, "[VDSWAP-BT] #%u T%u LR=0x%08X sp=0x%08X:", vd_cnt, thread.thread_id, static_cast<uint32_t>(cpu.lr), sp);
                for (int i = 0; i < 8 && sp >= 0x70000000U; ++i) {
                    uint32_t next_sp = 0, ret_lr = 0;
                    if (!mem.read_be32(sp, next_sp) || next_sp <= sp || next_sp - sp > 0x10000U) break;
                    mem.read_be32(next_sp - 8U, ret_lr);
                    std::fprintf(stderr, " %08X", ret_lr);
                    sp = next_sp;
                }
                std::fprintf(stderr, "\n");
            }
            gpu_diagnostics_.record({"frame_present", cpu.pc, static_cast<uint32_t>(cpu.lr), arg0, 0, arg0, arg1, thread.thread_id});
            xenos_gpu_.on_vd_swap(mem, arg0, arg1);
            dispatch_gpu_interrupt(mem, 0U);
            tick_audio_callbacks(mem);
            if (frame_callback_) {
                frame_callback_(arg0, arg1);
            }
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x025B, "VdSwap",
                "void(PVOID, DWORD)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {arg0, arg1, 0, 0, 0, 0, 0, 0}, 0, 0, "VdSwap frame presentation"
            });
            cpu.gpr[3] = 0;
            {
                // Use a persistent VBlank deadline so the guest gets a stable
                // 30 Hz cadence even when rendering a frame takes longer than
                // one refresh interval. A deadline relative to `now` causes
                // slow frames to accumulate extra delay and makes startup
                // videos crawl on the software renderer.
                static uint64_t next_vblank_ns = 0;
                constexpr uint64_t kVblankIntervalNs = 33333333ULL;
                const uint64_t now_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                if (next_vblank_ns == 0 || now_ns > next_vblank_ns + kVblankIntervalNs) {
                    next_vblank_ns = now_ns;
                }
                next_vblank_ns += kVblankIntervalNs;
                thread.waiting = true;
                thread.wait_handle = 0;
                thread.wait_handles.clear();
                thread.waiting_critical_section = false;
                thread.waiting_guest_objects = false;
                thread.wait_deadline_ns = next_vblank_ns;
                out_yield = true;
            }
            return true;
        }
        case 0x0268: { // VdInitializeEDRAM(...)
            std::fprintf(stderr, "[VD] VdInitializeEDRAM (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0269: { // VdRetrainEDRAM(...)
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0269, "VdRetrainEDRAM",
                "DWORD(DWORD, DWORD, DWORD, DWORD, DWORD, DWORD)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Retrain EDRAM stub"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x026A: { // VdRetrainEDRAMWorker(unk0)
            std::fprintf(stderr, "[VD] VdRetrainEDRAMWorker (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x026A, "VdRetrainEDRAMWorker",
                "DWORD(DWORD)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Retrain EDRAM worker stub"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0365: { // VdQueryVideoCapabilities()
            std::fprintf(stderr, "[VD] VdQueryVideoCapabilities (LR=0x%08X)\n", static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xboxkrnl.exe", 0x0365, "VdQueryVideoCapabilities",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Video capabilities query"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        default:
            break;
        }
    } else if (lib == "xam.xex") {
        switch (ordinal) {
        case 0x025C:   // XamContentCreateEnumerator
        case 0x0497: { // XamContentCreateEnumeratorEx
            const uint32_t items_per_call = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t buffer_size_ptr = static_cast<uint32_t>(cpu.gpr[8]);
            const uint32_t handle_out = static_cast<uint32_t>(cpu.gpr[9]);
            constexpr uint32_t kXContentDataSize = 0x134U;
            const uint32_t handle = next_handle_++;
            if ((buffer_size_ptr && !mem.write_be32(buffer_size_ptr, items_per_call * kXContentDataSize)) ||
                !handle_out || !mem.write_be32(handle_out, handle)) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            empty_content_enumerators_[handle] = items_per_call;
            knowledge_db_.upsert({
                "xam.xex", 0x025C, "XamContentCreateEnumerator",
                "DWORD(user, device, type, flags, items, buffer_size*, handle*)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                 static_cast<uint32_t>(cpu.gpr[5]), static_cast<uint32_t>(cpu.gpr[6]),
                 items_per_call, buffer_size_ptr, handle_out, 0}, 0, 0,
                "Returns an empty content enumerator; local game install exposes no XAM content packages"
            });
            std::fprintf(stderr, "[XAM] XamContentCreateEnumerator handle=0x%X items=%u -> empty\n",
                         handle, items_per_call);
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x024F: { // XamGetPrivateEnumStructureFromHandle(handle, out_object_ptr)
            const uint32_t out_obj_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (out_obj_ptr != 0U) {
                const uint32_t obj = (next_heap_addr_ + 0xFFFU) & ~0xFFFU;
                if (mem.allocate_range(obj, 0x1000U, true)) {
                    next_heap_addr_ = obj + 0x1000U;
                    uint8_t zeros[0x40]{};
                    mem.write_bytes(obj, zeros, sizeof(zeros));
                    mem.write_be32(obj + 0x00U, 0x000000FFU);
                    mem.write_be32(obj + 0x04U, 0x0002000EU);
                    mem.write_be32(obj + 0x08U, 0x00020010U);
                    mem.write_be32(out_obj_ptr, obj);
                }
            }
            cpu.gpr[3] = 0U; // STATUS_SUCCESS
            return true;
        }
        case 0x0250: { // XamEnumerate(hEnum, dwFlags, pvBuffer, cbBuffer, pcItemsReturned, pOverlapped)
            const uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t flags = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t buffer = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t buffer_length = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t items_out = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t overlapped = static_cast<uint32_t>(cpu.gpr[8]);
            if (!empty_content_enumerators_.contains(handle)) {
                cpu.gpr[3] = 6U; // ERROR_INVALID_HANDLE
                return true;
            }
            if (items_out && !mem.write_be32(items_out, 0)) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }
            if (overlapped != 0U) {
                mem.write_be32(overlapped + 0x00U, 0x80070012U); // ERROR_NO_MORE_FILES
                mem.write_be32(overlapped + 0x04U, 0U);
                mem.write_be32(overlapped + 0x1CU, 0x80070012U);
                uint32_t h_event = 0U;
                if (mem.read_be32(overlapped + 0x10U, h_event) && h_event != 0U) {
                    for (auto& ev : events_) {
                        if (ev.handle == h_event) {
                            ev.signaled = true;
                            break;
                        }
                    }
                }
                std::fprintf(stderr, "[XAM] XamEnumerate T%u handle=0x%X ov=0x%08X -> ERROR_IO_PENDING (NO_MORE_FILES)\n",
                             thread.thread_id, handle, overlapped);
                cpu.gpr[3] = 0x000003E5U; // ERROR_IO_PENDING
                return true;
            }
            std::fprintf(stderr, "[XAM] XamEnumerate T%u handle=0x%X flags=0x%X buffer=0x%08X length=0x%X items_out=0x%08X PC=%08X LR=%08X -> ERROR_NO_MORE_FILES\n",
                         thread.thread_id, handle, flags, buffer, buffer_length, items_out,
                         cpu.pc, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 18U; // ERROR_NO_MORE_FILES for an empty enumerator
            return true;
        }
        case 0x0001: { // NetDll_WSAStartup
            const uint32_t version = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t data = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t vendor = 0;
            if (data && !mem.read_be32(data + 0x190U, vendor)) {
                cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                return true;
            }
            if (data) {
                std::array<uint8_t, 0x190> zero{};
                if (!mem.write_bytes(data, zero.data(), static_cast<uint32_t>(zero.size())) ||
                    !mem.write_be16(data, static_cast<uint16_t>(version)) ||
                    !mem.write_be16(data + 2U, static_cast<uint16_t>(version)) ||
                    !mem.write_be32(data + 0x190U, vendor)) {
                    cpu.gpr[3] = 0xC0000005U; // STATUS_ACCESS_VIOLATION
                    return true;
                }
            }
            std::fprintf(stderr, "[XAM] NetDll_WSAStartup version=0x%04X data=0x%08X -> 0 (offline)\n",
                         version, data);
            knowledge_db_.upsert({
                "xam.xex", 0x0001, "NetDll_WSAStartup",
                "int(WORD version, X_WSADATA*)", ApiConfidence::Confirmed,
                cpu.pc, static_cast<uint32_t>(cpu.lr),
                {version, data, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Initialized guest WSADATA for offline startup; preserved vendor_info_ptr"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0033: { // NetDll_XNetStartup
            const uint32_t params = static_cast<uint32_t>(cpu.gpr[3]);
            std::fprintf(stderr, "[XAM] NetDll_XNetStartup params=0x%08X -> STATUS_SUCCESS (LR=0x%08X)\n",
                         params, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xam.xex", 0x0033, "NetDll_XNetStartup",
                "DWORD(const XNET_STARTUP_PARAMS*)", ApiConfidence::Confirmed,
                cpu.pc, static_cast<uint32_t>(cpu.lr),
                {params, 0, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Ordinal confirmed by XAM export table; no-network startup stub returns STATUS_SUCCESS"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0035: { // NetDll_XNetRandom(xnc, pb, cb)
            const uint32_t buf_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t len     = static_cast<uint32_t>(cpu.gpr[5]);
            if (buf_ptr != 0U && len > 0U && len <= 0x10000U) {
                static uint32_t rng = 0x12345678U;
                std::vector<uint8_t> bytes(len);
                for (uint32_t i = 0; i < len; ++i) {
                    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                    bytes[i] = static_cast<uint8_t>(rng & 0xFFU);
                }
                mem.write_bytes(buf_ptr, bytes.data(), len);
            }
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x0208: { // XamUserGetDeviceContext(dwUserIndex, dwUnk, pOut)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t out_ptr    = static_cast<uint32_t>(cpu.gpr[5]);
            if (!out_ptr) {
                cpu.gpr[3] = 0x57U; // ERROR_INVALID_PARAMETER
                return true;
            }
            if (user_index >= 4U) {
                mem.write_be32(out_ptr, 0U);
                cpu.gpr[3] = 0x525U; // ERROR_NO_SUCH_USER
                return true;
            }
            mem.write_be32(out_ptr, user_index);
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x0210: { // XamUserGetSigninState(dwUserIndex)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            cpu.gpr[3] = (user_index == 0U) ? 1U : 0U; // 1 = eXUserSigninState_SignedInLocally
            return true;
        }
        case 0x0212: { // XamUserCheckPrivilege(user_index, mask, out_value)
            const uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t out_value  = static_cast<uint32_t>(cpu.gpr[5]);
            if (user_index != 0xFFU) {
                if (user_index >= 4U) { cpu.gpr[3] = 0x57U; return true; }
                if (user_index != 0U) { cpu.gpr[3] = 0x525U; return true; }
            }
            if (out_value != 0U) mem.write_be32(out_value, 0U);
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x020A: { // XamUserGetXUID(dwUserIndex, dwXuidType, pXuid)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t pxuid      = static_cast<uint32_t>(cpu.gpr[5]);
            if (user_index >= 4U) {
                if (pxuid != 0) {
                    mem.write_be32(pxuid + 0U, 0U);
                    mem.write_be32(pxuid + 4U, 0U);
                }
                cpu.gpr[3] = 0x80070525U; // HRESULT_FROM_WIN32(ERROR_NO_SUCH_USER)
                return true;
            }
            if (pxuid != 0) {
                mem.write_be32(pxuid + 0U, 0xE0000000U);
                mem.write_be32(pxuid + 4U, 1U + user_index);
            }
            cpu.gpr[3] = 0; // S_OK
            return true;
        }
        case 0x020E: { // XamUserGetName(dwUserIndex, pBuffer, cchBuffer)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t buf_ptr    = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t buf_len    = static_cast<uint32_t>(cpu.gpr[5]);
            if (user_index >= 4U) {
                cpu.gpr[3] = 0x525U; // ERROR_NO_SUCH_USER
                return true;
            }
            if (buf_ptr != 0 && buf_len > 0) {
                const char name[] = "Player1";
                uint32_t copy_len = std::min<uint32_t>(static_cast<uint32_t>(sizeof(name)), buf_len);
                mem.write_bytes(buf_ptr, name, copy_len);
                const uint8_t zero = 0;
                mem.write_bytes(buf_ptr + copy_len - 1U, &zero, 1);
            }
            cpu.gpr[3] = 0; // ERROR_SUCCESS
            return true;
        }
        case 0x0227: { // XamUserGetSigninInfo(user_index, flags, X_USER_SIGNIN_INFO* info)
            const uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t info_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            if (info_ptr == 0U) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            uint8_t zeros[40]{};
            mem.write_bytes(info_ptr, zeros, 40U);
            if (user_index != 0U) {
                cpu.gpr[3] = 0x80070525U; // E_NO_SUCH_USER
                return true;
            }
            mem.write_be32(info_ptr + 0x00U, 0xE0000000U);
            mem.write_be32(info_ptr + 0x04U, 1U);
            mem.write_be32(info_ptr + 0x0CU, 1U); // SignedInLocally
            const char name[] = "Player1";
            mem.write_bytes(info_ptr + 0x18U, name, sizeof(name));
            cpu.gpr[3] = 0; // S_OK
            return true;
        }
        case 0x0219: { // XamUserReadProfileSettingsEx(dwTitleId, dwUserIndex, xuid, dwFlags, dwNumSettingIds, pdwSettingIds, pcbResults, pResults, pOverlapped)
            uint32_t user_index   = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t num_settings = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t setting_ids  = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t pcb_results  = static_cast<uint32_t>(cpu.gpr[9]);
            uint32_t p_results    = static_cast<uint32_t>(cpu.gpr[10]);
            uint32_t needed = 8U + num_settings * 40U;
            if (needed < 64U) needed = 64U;
            uint32_t cur_size = 0;
            if (pcb_results != 0) {
                mem.read_be32(pcb_results, cur_size);
            }
            if (p_results == 0 || cur_size < needed) {
                if (pcb_results != 0) {
                    mem.write_be32(pcb_results, needed);
                }
                cpu.gpr[3] = 0x7AU; // ERROR_INSUFFICIENT_BUFFER
                return true;
            }
            std::vector<uint8_t> zeros(needed, 0);
            mem.write_bytes(p_results, zeros.data(), needed);
            mem.write_be32(p_results + 0U, num_settings);
            mem.write_be32(p_results + 4U, p_results + 8U);
            for (uint32_t i = 0; i < num_settings; ++i) {
                uint32_t sid = 0;
                if (setting_ids != 0) mem.read_be32(setting_ids + i * 4U, sid);
                uint32_t entry = p_results + 8U + i * 40U;
                mem.write_be32(entry + 0x00U, 0U); // XSOURCE_NO_VALUE
                mem.write_be32(entry + 0x04U, user_index);
                mem.write_be32(entry + 0x10U, sid);
            }
            if (pcb_results != 0) {
                mem.write_be32(pcb_results, needed);
            }
            cpu.gpr[3] = 0; // ERROR_SUCCESS
            return true;
        }
        case 0x0280: { // XamGetExecutionId(lpdword_t info_ptr)
            const uint32_t info_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            static uint32_t exec_id_addr = 0U;
            if (exec_id_addr == 0U) {
                const uint32_t addr = (next_heap_addr_ + 0xFFFU) & ~0xFFFU;
                if (mem.allocate_range(addr, 0x1000U, true)) {
                    next_heap_addr_ = addr + 0x1000U;
                    exec_id_addr = addr;
                    mem.write_be32(addr + 0x00U, 0x2DC7007BU); // media_id
                    mem.write_be32(addr + 0x04U, 0x00000000U); // version
                    mem.write_be32(addr + 0x08U, 0x00000000U); // base_version
                    mem.write_be32(addr + 0x0CU, 0x4D5309C9U); // title_id (Forza Horizon)
                    mem.write_be32(addr + 0x10U, 0x01000101U); // platform=1, table=0, disc=1/1
                    mem.write_be32(addr + 0x14U, 0x00000000U); // savegame_id
                }
            }
            if (info_ptr != 0U) mem.write_be32(info_ptr, exec_id_addr);
            cpu.gpr[3] = (exec_id_addr != 0U) ? 0U : 0xC0000001U;
            return true;
        }
        case 0x0282: { // XamGetSystemVersion(void)
            // The XAM export is a DWORD with no arguments; the reference runtime
            // reports zero when no host system-version service is present.
            std::fprintf(stderr, "[XAM] XamGetSystemVersion -> 0 (LR=0x%08X)\n",
                         static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xam.xex", 0x0282, "XamGetSystemVersion",
                "DWORD(void)", ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Ordinal/name confirmed by XAM export table; zero return checked against reference runtime"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x028B: { // XNotifyGetNext(hNotification, dwMsgFilter, pdwId, pParam)
            uint32_t pid    = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t pparam = static_cast<uint32_t>(cpu.gpr[6]);
            if (pid != 0) mem.write_be32(pid, 0U);
            if (pparam != 0) mem.write_be32(pparam, 0U);
            cpu.gpr[3] = 0; // FALSE (no pending notification)
            return true;
        }
        case 0x02AD: // XamEnableInactivityProcessing / XamConfig (returns 0)
        case 0x048C: // XamSet... (2 args, returns HRESULT)
        case 0x028A: { // XamNotifyCreateListener(dwAreaMask, dwReserved)
            const uint32_t handle = next_handle_++;
            std::fprintf(stderr, "[XAM] XamNotifyCreateListener(area=0x%08X, r4=0x%08X) -> handle=0x%X (LR=0x%08X)\n",
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         handle, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = handle;
            return true;
        }
        case 0x0037: // XGetAVPack
            cpu.gpr[3] = 6; // VGA
            return true;
        case 0x0190: { // XamInputGetCapabilities(dwUserIndex, dwFlags, pCapabilities)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t p_caps     = static_cast<uint32_t>(cpu.gpr[5]);
            if (user_index != 0U) {
                cpu.gpr[3] = 0x48FU; // ERROR_DEVICE_NOT_CONNECTED
                return true;
            }
            if (p_caps != 0) {
                uint8_t caps[20]{};
                caps[0] = 1; // XINPUT_DEVTYPE_GAMEPAD
                caps[1] = 1; // XINPUT_DEVSUBTYPE_GAMEPAD
                mem.write_bytes(p_caps, caps, sizeof(caps));
                mem.write_be16(p_caps + 0x04U, 0xFFFFU); // wButtons
                mem.write_be16(p_caps + 0x06U, 0xFFFFU); // triggers
                mem.write_be16(p_caps + 0x10U, 0xFFFFU); // wLeftMotorSpeed
                mem.write_be16(p_caps + 0x12U, 0xFFFFU); // wRightMotorSpeed
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0191: { // XamInputGetState(dwUserIndex, dwFlags, pState)
            uint32_t user_index = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t p_state    = static_cast<uint32_t>(cpu.gpr[5]);
            if (user_index != 0U) {
                cpu.gpr[3] = 0x48FU; // ERROR_DEVICE_NOT_CONNECTED
                return true;
            }
            if (p_state != 0) {
                uint8_t state[16]{};
#ifdef _WIN32
                const auto key_down = [](int key) {
                    return (GetAsyncKeyState(key) & 0x8000) != 0;
                };
                uint16_t buttons = 0;
                if (key_down(VK_UP)) buttons |= 0x0001U;
                if (key_down(VK_DOWN)) buttons |= 0x0002U;
                if (key_down(VK_LEFT)) buttons |= 0x0004U;
                if (key_down(VK_RIGHT)) buttons |= 0x0008U;
                if (key_down(VK_TAB)) buttons |= 0x0010U; // START
                if (key_down(VK_BACK)) buttons |= 0x0020U; // BACK
                if (key_down(VK_ESCAPE)) buttons |= 0x2000U; // B
                if (key_down(VK_RETURN) || key_down(VK_SPACE)) buttons |= 0x1000U; // A
                if (user_index == 0U) {
                    static uint32_t u0_calls = 0;
                    ++u0_calls;
                    if (u0_calls >= 1100U && (u0_calls % 500U) < 20U) {
                        buttons |= 0x1010U; // Synthetic A+START test
                    }
                    if (u0_calls <= 5U || (u0_calls % 500U) == 0U || buttons != 0U) {
                        static int u0_logs = 0;
                        if (u0_logs < 30) {
                            ++u0_logs;
                            std::fprintf(stderr, "[INPUT-POLL] u0_call=%u buttons=0x%04X\n", u0_calls, buttons);
                        }
                    }
                }
                state[4] = static_cast<uint8_t>(buttons >> 8);
                state[5] = static_cast<uint8_t>(buttons);
                int16_t thumb_x = 0;
                int16_t thumb_y = 0;
                if (key_down('A')) thumb_x = -32767;
                if (key_down('D')) thumb_x = 32767;
                if (key_down('S')) thumb_y = -32767;
                if (key_down('W')) thumb_y = 32767;
                state[8] = static_cast<uint8_t>(static_cast<uint16_t>(thumb_x) >> 8);
                state[9] = static_cast<uint8_t>(thumb_x);
                state[10] = static_cast<uint8_t>(static_cast<uint16_t>(thumb_y) >> 8);
                state[11] = static_cast<uint8_t>(thumb_y);
#endif
                mem.write_bytes(p_state, state, sizeof(state));
                static uint32_t pkt_num = 1U;
                mem.write_be32(p_state + 0x00U, ++pkt_num); // dwPacketNumber
            }
            cpu.gpr[3] = 0; // ERROR_SUCCESS
            return true;
        }
        case 0x0192: // XamInputSetState(dwUserIndex, dwFlags, pVibration)
            cpu.gpr[3] = (static_cast<uint32_t>(cpu.gpr[3]) == 0U) ? 0U : 0x48FU;
            return true;
        case 0x01EA: { // XamAlloc(dwFlags, dwBytes, ppBuffer)
            uint32_t bytes   = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t alloc_sz = (bytes == 0) ? 0x1000U : ((bytes + 0xFFFU) & ~0xFFFU);
            uint32_t addr = (next_heap_addr_ + 0xFFFU) & ~0xFFFU;
            if (!out_ptr || !mem.allocate_range(addr, alloc_sz, true)) {
                cpu.gpr[3] = 0x8007000EU; // E_OUTOFMEMORY
                return true;
            }
            next_heap_addr_ = addr + alloc_sz;
            mem.write_be32(out_ptr, addr);
            cpu.gpr[3] = 0; // S_OK
            return true;
        }
        case 0x01EB: // XamAllocSize / XamFree
        case 0x01EC: // XamFree(pBuffer)
            cpu.gpr[3] = 0;
            return true;
        case 0x01F4: // XMsgInProcessCall(dwAppId, dwMessage, pvMessage, cbMessage)
        case 0x01FC: // XMsgStartIORequest(dwAppId, dwMessage, pOverlapped, pvMessage, cbMessage)
            cpu.gpr[3] = 0;
            return true;
        case 0x01F7: // XamNotifyCreateListener
            cpu.gpr[3] = next_handle_++;
            return true;
        case 0x01F8: // XamOverlapped/Task cleanup (pOverlapped, bWait)
            cpu.gpr[3] = 0;
            return true;
        case 0x01A4: { // XamLoaderLaunchTitle(szLaunchPath, dwFlags)
            for (auto& t : threads_) {
                t.terminated = true;
            }
            out_yield = true;
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x01AF: { // XamTaskSchedule(pfnCallback, pvParam, pTaskObj, phTask)
            uint32_t cb_addr  = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t param    = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t ph_task  = static_cast<uint32_t>(cpu.gpr[6]);
            if (!cb_addr || !is_executable_address(cb_addr)) {
                cpu.gpr[3] = 0xC000000DU; // STATUS_INVALID_PARAMETER
                return true;
            }
            const uint32_t tid = next_thread_id_++;
            const uint32_t thandle = next_handle_++;
            const uint32_t stack_base = 0x71000000U + (tid * 0x100000U);
            const uint32_t pcr_addr   = 0x70100000U + (tid * 0x1000U);
            GuestThread task_t{};
            task_t.handle = thandle;
            task_t.thread_id = tid;
            task_t.suspended = false;
            init_thread_cpu(task_t.cpu, mem, cb_addr, stack_base, 0x10000U, pcr_addr, tid);
            task_t.cpu.gpr[3] = param;
            // Set LR to a synthetic ExTerminateThread trap in dyn thunk range
            uint8_t krnl_idx = 0;
            for (size_t i = 0; i < lib_names_.size(); ++i) {
                if (lib_names_[i] == "xboxkrnl.exe") { krnl_idx = static_cast<uint8_t>(i); break; }
            }
            const uint32_t exit_stub = 0x3100FFF0U;
            mem.write_be32(exit_stub, (1U << 26) | (static_cast<uint32_t>(krnl_idx) << 16) | 0x0019U);
            task_t.cpu.lr = exit_stub;
            threads_.push_back(std::move(task_t));
            if (ph_task) mem.write_be32(ph_task, thandle);
            std::fprintf(stderr, "[XAM] XamTaskSchedule T%u -> T%u handle=0x%X cb=0x%08X param=0x%08X LR=0x%08X\n",
                         thread.thread_id, tid, thandle, cb_addr, param, static_cast<uint32_t>(cpu.lr));
            knowledge_db_.upsert({
                "xam.xex", 0x01AF, "XamTaskSchedule",
                "HRESULT(PXAM_TASK_CALLBACK, PVOID, PXAM_TASK_OBJ, PHANDLE)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {cb_addr, param, static_cast<uint32_t>(cpu.gpr[5]), ph_task, 0, 0, 0, 0},
                0, 0, "Confirmed via executable callback 0x82A7A280 + out_handle"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x01B1: { // XamTaskCloseHandle(HANDLE hTask)
            knowledge_db_.upsert({
                "xam.xex", 0x01B1, "XamTaskCloseHandle",
                "HRESULT(HANDLE hTask)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {static_cast<uint32_t>(cpu.gpr[3]), 0, 0, 0, 0, 0, 0, 0},
                0, 0, "Confirmed via xam_table.inc (0x01B1) closing XamTaskSchedule handle"
            });
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x01B3: { // XamTaskShouldExit(void)
            knowledge_db_.upsert({
                "xam.xex", 0x01B3, "XamTaskShouldExit",
                "BOOL(void)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {}, 0, 0, "Confirmed via xam_table.inc (0x01B3) in XamTaskSchedule worker"
            });
            cpu.gpr[3] = 0; // FALSE: continue running
            return true;
        }
        case 0x02CA: { // XamShowMessageBoxUI(user_index, title, text, button_count, button_ptrs, active_button, flags, result_ptr, overlapped)
            const uint32_t user_idx      = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t title_ptr     = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t text_ptr      = static_cast<uint32_t>(cpu.gpr[5]);
            const uint32_t active_button = static_cast<uint32_t>(cpu.gpr[8]);
            const uint32_t result_ptr    = static_cast<uint32_t>(cpu.gpr[10]);
            uint32_t overlapped = 0U;
            mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, overlapped);
            auto read_u16_ascii = [&](uint32_t p) {
                std::string s;
                for (uint32_t i = 0; p && i < 64U; ++i) {
                    uint16_t ch = 0;
                    if (!mem.read_be16(p + i * 2U, ch) || ch == 0U) break;
                    s.push_back((ch >= 32U && ch < 127U) ? static_cast<char>(ch) : '?');
                }
                return s;
            };
            if (result_ptr != 0U) mem.write_be32(result_ptr, active_button);
            if (overlapped != 0U) {
                mem.write_be32(overlapped + 0x00U, 0U);
                mem.write_be32(overlapped + 0x04U, 0U);
                mem.write_be32(overlapped + 0x1CU, 0U);
                uint32_t h_event = 0U;
                if (mem.read_be32(overlapped + 0x10U, h_event) && h_event != 0U) {
                    for (auto& ev : events_) {
                        if (ev.handle == h_event) {
                            ev.signaled = true;
                            break;
                        }
                    }
                }
                cpu.gpr[3] = 0x000003E5U; // ERROR_IO_PENDING
            } else {
                cpu.gpr[3] = 0U; // ERROR_SUCCESS
            }
            std::fprintf(stderr, "[XAM] XamShowMessageBoxUI(user=%u, title='%s', text='%s', btn=%u) -> 0x%X\n",
                         user_idx, read_u16_ascii(title_ptr).c_str(), read_u16_ascii(text_ptr).c_str(),
                         active_button, static_cast<uint32_t>(cpu.gpr[3]));
            return true;
        }
        case 0x02CB: { // XamShowDeviceSelectorUI(user_index, content_type, content_flags, total_requested, device_id_ptr, overlapped)
            uint32_t user_idx      = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t device_id_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t overlapped    = static_cast<uint32_t>(cpu.gpr[8]);
            if (device_id_ptr != 0U) {
                mem.write_be32(device_id_ptr, 0x00000001U); // Primary storage device ID
            }
            if (overlapped != 0U) {
                mem.write_be32(overlapped + 0x00U, 0U); // Internal (ERROR_SUCCESS)
                mem.write_be32(overlapped + 0x04U, 0U); // InternalHigh
                mem.write_be32(overlapped + 0x1CU, 0U); // dwExtendedError
                uint32_t h_event = 0U;
                if (mem.read_be32(overlapped + 0x10U, h_event) && h_event != 0U) {
                    for (auto& ev : events_) {
                        if (ev.handle == h_event) {
                            ev.signaled = true;
                            break;
                        }
                    }
                }
                cpu.gpr[3] = 0x000003E5U; // ERROR_IO_PENDING
            } else {
                cpu.gpr[3] = 0U; // ERROR_SUCCESS
            }
            std::fprintf(stderr, "[XAM] XamShowDeviceSelectorUI(user=%u, dev_ptr=0x%08X, ov=0x%08X) -> 0x%X LR=0x%08X\n",
                         user_idx, device_id_ptr, overlapped, static_cast<uint32_t>(cpu.gpr[3]),
                         static_cast<uint32_t>(cpu.lr));
            return true;
        }
        case 0x02EE: { // XamUserCreateAchievementEnumerator(title_id, user_index, xuid, flags, offset, count, buffer_size_ptr, handle_ptr)
            const uint32_t user_idx        = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t flags           = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t count           = static_cast<uint32_t>(cpu.gpr[8]);
            const uint32_t buffer_size_ptr = static_cast<uint32_t>(cpu.gpr[9]);
            const uint32_t handle_ptr      = static_cast<uint32_t>(cpu.gpr[10]);
            if (count == 0U || !buffer_size_ptr || !handle_ptr || user_idx >= 4U) {
                cpu.gpr[3] = 0x57U; // ERROR_INVALID_PARAMETER
                return true;
            }
            const uint32_t entry_size = (flags & 7U) ? 548U : 36U;
            const uint32_t handle = next_handle_++;
            if (!mem.write_be32(buffer_size_ptr, entry_size * count) ||
                !mem.write_be32(handle_ptr, handle)) {
                cpu.gpr[3] = 0x57U;
                return true;
            }
            empty_content_enumerators_[handle] = count;
            std::fprintf(stderr, "[XAM] XamUserCreateAchievementEnumerator(user=%u, count=%u) -> handle=0x%X LR=0x%08X\n",
                         user_idx, count, handle, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x030C: { // XamVoiceCreate(unk1, unk2, out_voice_ptr)
            const uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            if (out_ptr != 0U) mem.write_be32(out_ptr, 0U);
            cpu.gpr[3] = 5U; // ERROR_ACCESS_DENIED (no voice hardware)
            return true;
        }
        case 0x030D: // XamVoiceHeadsetPresent
        case 0x030E: // XamVoiceSubmitPacket
        case 0x030F: // XamVoiceClose
            cpu.gpr[3] = 0U;
            return true;
        case 0x0258: // XamContentCreate(user_index, root_name, content_data, flags, disposition, license_mask, overlapped)
        case 0x0259: { // XamContentCreateEx(user_index, root_name, content_data, flags, disposition, license_mask, cache_size, content_size, overlapped)
            const uint32_t root_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t flags    = static_cast<uint32_t>(cpu.gpr[6]);
            const uint32_t disp_ptr = static_cast<uint32_t>(cpu.gpr[7]);
            const uint32_t lic_ptr  = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t overlapped = 0U;
            if (ordinal == 0x0258U) {
                overlapped = static_cast<uint32_t>(cpu.gpr[9]);
            } else {
                mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, overlapped);
            }
            const std::string root = probe_guest_ascii(mem, root_ptr, 128);
            const std::filesystem::path save_dir = std::filesystem::current_path() / "saves" / root;
            std::error_code ec;
            const bool exists = !root.empty() && std::filesystem::exists(save_dir, ec) &&
                                !std::filesystem::is_empty(save_dir, ec);
            uint32_t res = 0U; // ERROR_SUCCESS
            uint32_t disp = 0U;
            switch (flags & 0xFU) {
            case 1U: // CREATE_NEW
                if (exists) res = 80U; // ERROR_FILE_EXISTS
                else disp = 1U;
                break;
            case 2U: // CREATE_ALWAYS
                if (exists) std::filesystem::remove_all(save_dir, ec);
                disp = 1U;
                break;
            case 3U: // OPEN_EXISTING
                if (!exists) res = 3U; // ERROR_PATH_NOT_FOUND
                else disp = 2U;
                break;
            case 4U: // OPEN_ALWAYS
                disp = exists ? 2U : 1U;
                break;
            case 5U: // TRUNCATE_EXISTING
                if (!exists) res = 3U;
                else { std::filesystem::remove_all(save_dir, ec); disp = 1U; }
                break;
            default:
                res = 87U; // ERROR_INVALID_PARAMETER
                break;
            }
            if (res == 0U && !root.empty()) {
                vfs_.register_writable_device(root + ":", save_dir);
            }
            if (disp_ptr != 0U) mem.write_be32(disp_ptr, disp);
            if (lic_ptr != 0U && res == 0U) mem.write_be32(lic_ptr, 0U);
            if (overlapped != 0U) {
                mem.write_be32(overlapped + 0x00U, res);
                mem.write_be32(overlapped + 0x04U, disp);
                mem.write_be32(overlapped + 0x1CU, (res == 0U) ? 0U : (0x80070000U | res));
                uint32_t h_event = 0U;
                if (mem.read_be32(overlapped + 0x10U, h_event) && h_event != 0U) {
                    for (auto& ev : events_) {
                        if (ev.handle == h_event) {
                            ev.signaled = true;
                            break;
                        }
                    }
                }
                cpu.gpr[3] = 0x000003E5U; // ERROR_IO_PENDING
            } else {
                cpu.gpr[3] = res;
            }
            std::fprintf(stderr, "[XAM] XamContentCreate%s root='%s' flags=0x%X ov=0x%08X -> 0x%X LR=0x%08X\n",
                         (ordinal == 0x0259U) ? "Ex" : "", root.c_str(), flags, overlapped,
                         static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.lr));
            return true;
        }
        case 0x0279: { // XamContentAggregateCreateEnumerator(xuid, device_id, content_type, unk3, handle_out)
            const uint32_t handle_out = static_cast<uint32_t>(cpu.gpr[7]);
            if (handle_out == 0U) {
                cpu.gpr[3] = 0x80070057U; // E_INVALIDARG
                return true;
            }
            const uint32_t handle = next_handle_++;
            mem.write_be32(handle_out, handle);
            empty_content_enumerators_[handle] = 1U;
            std::fprintf(stderr, "[XAM] XamContentAggregateCreateEnumerator -> handle=0x%X (empty)\n", handle);
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x025E: { // XamContentGetDeviceData(device_id, device_data)
            const uint32_t dev_id = static_cast<uint32_t>(cpu.gpr[3]);
            const uint32_t data_ptr = static_cast<uint32_t>(cpu.gpr[4]);
            if (data_ptr != 0U) {
                uint8_t zeros[0x50]{};
                mem.write_bytes(data_ptr, zeros, sizeof(zeros));
                mem.write_be32(data_ptr + 0x00U, dev_id ? dev_id : 1U);
                mem.write_be32(data_ptr + 0x04U, 1U); // XCONTENTDEVICETYPE_HDD
                const uint64_t total_b = 120ULL * 1024ULL * 1024ULL * 1024ULL;
                const uint64_t free_b  = 64ULL * 1024ULL * 1024ULL * 1024ULL;
                mem.write_be32(data_ptr + 0x08U, static_cast<uint32_t>(total_b >> 32));
                mem.write_be32(data_ptr + 0x0CU, static_cast<uint32_t>(total_b));
                mem.write_be32(data_ptr + 0x10U, static_cast<uint32_t>(free_b >> 32));
                mem.write_be32(data_ptr + 0x14U, static_cast<uint32_t>(free_b));
                mem.write_be16(data_ptr + 0x18U, 'H');
                mem.write_be16(data_ptr + 0x1AU, 'D');
                mem.write_be16(data_ptr + 0x1CU, 'D');
            }
            cpu.gpr[3] = 0U; // ERROR_SUCCESS
            return true;
        }
        case 0x025F: { // XamContentGetDeviceName(device_id, name_buffer, name_capacity)
            const uint32_t buf = static_cast<uint32_t>(cpu.gpr[4]);
            const uint32_t cap = static_cast<uint32_t>(cpu.gpr[5]);
            if (buf != 0U && cap >= 4U) {
                mem.write_be16(buf + 0U, 'H');
                mem.write_be16(buf + 2U, 'D');
                mem.write_be16(buf + 4U, 'D');
                mem.write_be16(buf + 6U, 0U);
            }
            cpu.gpr[3] = 0U;
            return true;
        }
        case 0x0260: // XamContentSetThumbnail(user_index, content_data, buf, size, overlapped)
        case 0x0261: // XamContentGetThumbnail(user_index, content_data, buf, size_ptr, overlapped)
        case 0x025B: // XamContentDelete(user_index, content_data_ptr, overlapped_ptr)
        case 0x0262: // XamContentGetCreator(user_index, content_data_ptr, is_creator_ptr, creator_xuid_ptr, overlapped_ptr)
        case 0x0264: // XamContentGetAttributes(user_index, content_data_ptr, device_id_ptr, attributes_ptr, overlapped_ptr)
        case 0x0265: // XamContentGetDeviceState(device_id, overlapped_ptr)
        case 0x0267: // XamContentFlush(root_name, overlapped_ptr)
        case 0x025A: { // XamContentClose(root_name, overlapped_ptr)
            const bool is_creator_call = (ordinal == 0x0262U);
            const bool is_not_found = (ordinal == 0x0262U || ordinal == 0x0264U || ordinal == 0x0261U);
            const uint32_t overlapped = static_cast<uint32_t>(
                (ordinal == 0x0265U || ordinal == 0x0267U || ordinal == 0x025AU) ? cpu.gpr[4]
                : (ordinal == 0x025BU) ? cpu.gpr[5] : cpu.gpr[7]);
            if (is_creator_call) {
                const uint32_t is_creator_ptr = static_cast<uint32_t>(cpu.gpr[5]);
                const uint32_t creator_xuid_ptr = static_cast<uint32_t>(cpu.gpr[6]);
                if (is_creator_ptr != 0U) mem.write_be32(is_creator_ptr, 0U);
                if (creator_xuid_ptr != 0U) {
                    mem.write_be32(creator_xuid_ptr, 0U);
                    mem.write_be32(creator_xuid_ptr + 4U, 0U);
                }
            }
            const uint32_t res = is_not_found ? 3U : 0U; // ERROR_PATH_NOT_FOUND / ERROR_SUCCESS
            if (overlapped != 0U) {
                mem.write_be32(overlapped + 0x00U, res);
                mem.write_be32(overlapped + 0x04U, is_not_found ? 0xFFFFFFFFU : 0U);
                mem.write_be32(overlapped + 0x1CU, res);
                uint32_t h_event = 0U;
                if (mem.read_be32(overlapped + 0x10U, h_event) && h_event != 0U) {
                    for (auto& ev : events_) {
                        if (ev.handle == h_event) {
                            ev.signaled = true;
                            break;
                        }
                    }
                }
                cpu.gpr[3] = 0x000003E5U; // ERROR_IO_PENDING
            } else {
                cpu.gpr[3] = res;
            }
            return true;
        }
        case 0x02D9: { // XamShowDirtyDiscErrorUI(DWORD dwUserIndex)
            uint32_t user_idx = static_cast<uint32_t>(cpu.gpr[3]);
            std::fprintf(stderr, "[XAM] XamShowDirtyDiscErrorUI(user=%u) T%u LR=0x%08X\n",
                         user_idx, thread.thread_id, static_cast<uint32_t>(cpu.lr));
            dump_recent_calls();
            knowledge_db_.upsert({
                "xam.xex", 0x02D9, "XamShowDirtyDiscErrorUI",
                "void(DWORD dwUserIndex)",
                ApiConfidence::Confirmed, cpu.pc, static_cast<uint32_t>(cpu.lr),
                {user_idx, 0, 0, 0, 0, 0, 0, 0}, 0, 0,
                "Confirmed via xam_table.inc (0x02D9) and dirty disc error flow"
            });
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x03D1: { // XGetVideoMode(XVIDEO_MODE* pVideoMode)
            uint32_t p = static_cast<uint32_t>(cpu.gpr[3]);
            if (p) {
                const float refresh = 60.0f;
                uint32_t refresh_bits = 0;
                std::memcpy(&refresh_bits, &refresh, 4);
                mem.write_be32(p + 0x00, 1280U);       // width
                mem.write_be32(p + 0x04, 720U);        // height
                mem.write_be32(p + 0x08, 0U);          // interlaced
                mem.write_be32(p + 0x0C, 1U);          // widescreen
                mem.write_be32(p + 0x10, 1U);          // hidef
                mem.write_be32(p + 0x14, refresh_bits);// refresh
                mem.write_be32(p + 0x18, 1U);          // video standard (NTSC-M)
                mem.write_be32(p + 0x1C, 0U);
            }
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x03CC: { // Unidentified XAM call (user/profile query): zero-fill out buffer, report success
            uint32_t buf = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t len = static_cast<uint32_t>(cpu.gpr[6]);
            if (buf && len && len <= 0x1000U) {
                std::vector<uint8_t> zeros(len, 0);
                mem.write_bytes(buf, zeros.data(), len);
            }
            std::fprintf(stderr, "[XAM] stub 0x03CC T%u r3=0x%X r4=0x%X buf=0x%08X len=%u LR=0x%08X\n",
                         thread.thread_id, static_cast<uint32_t>(cpu.gpr[3]), static_cast<uint32_t>(cpu.gpr[4]),
                         buf, len, static_cast<uint32_t>(cpu.lr));
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0885: { // XamNuiGetDeviceStatus(X_NUI_DEVICE_STATUS* status_ptr)
            const uint32_t status_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (status_ptr != 0U) {
                uint8_t zeros[24]{};
                mem.write_bytes(status_ptr, zeros, sizeof(zeros));
            }
            cpu.gpr[3] = 0U; // ERROR_SUCCESS (status = 0, disconnected)
            return true;
        }
        case 0x01A7: // Xam stubs
        case 0x01A8:
        case 0x0266:
            cpu.gpr[3] = 0;
            return true;
        default:
            break;
        }
    }

    char msg[512];
    uint32_t sp_arg8 = 0, sp_arg9 = 0;
    mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x54U, sp_arg8);
    mem.read_be32(static_cast<uint32_t>(cpu.gpr[1]) + 0x58U, sp_arg9);

    ApiDiscoveryEntry disc{};
    disc.module = lib;
    disc.ordinal = ordinal;
    disc.name = "unknown";
    disc.confidence = ApiConfidence::Unknown;
    disc.sample_pc = cpu.pc;
    disc.sample_lr = static_cast<uint32_t>(cpu.lr);
    for (size_t i = 0; i < 8; ++i) {
        disc.sample_gpr[i] = static_cast<uint32_t>(cpu.gpr[3 + i]);
    }
    disc.sp54 = sp_arg8;
    disc.sp58 = sp_arg9;
    std::fprintf(stderr, "=== [API Discovery] %s!0x%04X (T%u PC=0x%08X LR=0x%08X) ===\n",
                 lib.c_str(), ordinal, thread.thread_id, cpu.pc, disc.sample_lr);
    for (size_t i = 0; i < 8; ++i) {
        const uint32_t val = disc.sample_gpr[i];
        const std::string oa = probe_guest_object_attributes(mem, val);
        const std::string ascii = oa.empty() ? probe_guest_ascii(mem, val) : std::string();
        if (!oa.empty()) {
            std::fprintf(stderr, "  r%zu = 0x%08X (OBJECT_ATTRIBUTES -> '%s')\n", 3 + i, val, oa.c_str());
        } else if (!ascii.empty()) {
            std::fprintf(stderr, "  r%zu = 0x%08X (ASCII -> '%s')\n", 3 + i, val, ascii.c_str());
        }
    }
    if (disc.sample_lr >= 0x18U) {
        for (const auto& line : disassemble_ppc_range(mem, disc.sample_lr - 0x18U, 10)) {
            std::fprintf(stderr, "  %s\n", line.c_str());
        }
        for (const auto& fnote : analyze_caller_flow(mem, disc.sample_lr)) {
            std::fprintf(stderr, "  [Flow] %s\n", fnote.c_str());
        }
    }
    knowledge_db_.upsert(disc);

    std::snprintf(msg, sizeof(msg),
                  "Unimplemented kernel import %s!0x%04X at PC 0x%08X (LR=0x%08X, r3=0x%08X, r4=0x%08X, r5=0x%08X, r6=0x%08X, r7=0x%08X, r8=0x%08X, r9=0x%08X, r10=0x%08X, sp54=0x%08X, sp58=0x%08X)",
                  lib.c_str(), ordinal, cpu.pc,
                  static_cast<uint32_t>(cpu.lr),
                  static_cast<uint32_t>(cpu.gpr[3]),
                  static_cast<uint32_t>(cpu.gpr[4]),
                  static_cast<uint32_t>(cpu.gpr[5]),
                  static_cast<uint32_t>(cpu.gpr[6]),
                  static_cast<uint32_t>(cpu.gpr[7]),
                  static_cast<uint32_t>(cpu.gpr[8]),
                  static_cast<uint32_t>(cpu.gpr[9]),
                  static_cast<uint32_t>(cpu.gpr[10]),
                  sp_arg8, sp_arg9);
    out_detail = msg;
    return false;
}

} // namespace x360
