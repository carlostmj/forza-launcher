#pragma once

#include "guest_memory.hpp"
#include "xenon_cpu.hpp"
#include "xenon_re_lab.hpp"
#include "xenon_vfs.hpp"
#include "xenos_gpu.hpp"
#include "xex2_loader.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace x360 {

struct GuestEvent {
    uint32_t handle = 0;
    bool manual_reset = false;
    bool signaled = false;
};

struct GuestSemaphore {
    uint32_t handle = 0;
    int32_t count = 0;
    int32_t max_count = 1;
};

struct GuestModule {
    uint32_t handle = 0;
    std::string name;
    Xex2Parsed parsed{};
    std::vector<Xex2SectionInfo> sections;
    std::vector<uint32_t> export_addresses;
};

struct ExecRegion {
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t characteristics = 0;
    std::string module_name;
    std::string section_name;
};

struct GuestThread {
    uint32_t handle = 0;
    uint32_t thread_id = 0;
    uint32_t stack_base = 0;
    uint32_t stack_size = 0;
    XenonCpuState cpu{};
    bool suspended = false;
    bool terminated = false;
    bool waiting = false;
    uint32_t wait_handle = 0;
    std::vector<uint32_t> wait_handles;
    uint32_t wait_type = 0; // NtWaitForMultipleObjectsEx: 0 = all, 1 = any
    bool waiting_critical_section = false;
    bool waiting_guest_objects = false;
    uint64_t wait_deadline_ns = 0;
    int32_t base_priority = 0;
    std::unordered_map<uint32_t, uint32_t> tls_values;
};

class XenonKernel {
public:
    void reset();
    void init_main_thread(GuestMemory& mem, uint32_t entry_point, uint32_t stack_size);
    void resolve_imports(const Xex2Parsed& xex, GuestMemory& mem);

    /// Returns true if handled (CPU should return to LR), false if unimplemented (CPU stops and reports).
    bool handle_thunk(uint8_t lib_index, uint16_t ordinal, GuestThread& thread, GuestMemory& mem, bool& out_yield, std::string& out_detail);

    std::vector<GuestThread>& threads() { return threads_; }
    const std::vector<GuestThread>& threads() const noexcept { return threads_; }
    std::vector<GuestEvent>& events() { return events_; }
    std::vector<GuestSemaphore>& semaphores() { return semaphores_; }
    const std::vector<GuestModule>& loaded_modules() const noexcept { return loaded_modules_; }
    const std::vector<ExecRegion>& exec_regions() const noexcept { return exec_regions_; }

    bool is_executable_address(uint32_t addr) const noexcept;
    void register_exec_region(uint32_t start, uint32_t end, uint32_t characteristics,
                              const std::string& module_name, const std::string& section_name);
    std::string describe_address(uint32_t addr) const;

    XenonVfs& vfs() { return vfs_; }
    const XenonVfs& vfs() const { return vfs_; }
    KnowledgeDb& knowledge_db() noexcept { return knowledge_db_; }
    const KnowledgeDb& knowledge_db() const noexcept { return knowledge_db_; }
    ExecTraceRing& trace_ring() noexcept { return trace_ring_; }
    const ExecTraceRing& trace_ring() const noexcept { return trace_ring_; }
    GpuDiagnostics& gpu_diagnostics() noexcept { return gpu_diagnostics_; }
    const GpuDiagnostics& gpu_diagnostics() const noexcept { return gpu_diagnostics_; }
    void dump_recent_calls() const;
    void process_gpu_mmio_write(uint32_t address, uint32_t value, uint32_t pc,
                                uint32_t lr, uint32_t thread_id, GuestMemory& mem);

    using FrameCallback = void(*)(uint32_t arg0, uint32_t arg1);
    void set_frame_callback(FrameCallback cb) noexcept { frame_callback_ = cb; }
    const XenosGpu& xenos_gpu() const noexcept { return xenos_gpu_; }
    void tick_audio_callbacks(GuestMemory& mem);
    void tick_xma_contexts(GuestMemory& mem);
    void dispatch_gpu_interrupt(GuestMemory& mem, uint32_t source);
    void record_cpu_pc_sample(uint32_t pc);
    void dump_cpu_pc_samples();

private:
    struct AudioClientInfo {
        uint32_t handle = 0;
        uint32_t callback = 0;
        uint32_t context = 0;
        uint32_t thread_id = 0;
    };
    FrameCallback frame_callback_ = nullptr;
    XenosGpu xenos_gpu_;
    std::vector<AudioClientInfo> audio_client_infos_;
    uint32_t gpu_irq_cb_ = 0;
    uint32_t gpu_irq_user_data_ = 0;
    uint32_t gpu_irq_thread_id_ = 0;
    uint32_t pending_gpu_irq_mask_ = 0;
    std::unordered_map<uint32_t, uint32_t> dll_attach_return_lrs_;
    struct CallRecord {
        uint32_t tid;
        uint32_t pc;
        uint32_t lr;
        std::string lib;
        uint16_t ordinal;
        uint32_t r3, r4, r5;
    };
    std::vector<CallRecord> recent_calls_;
    std::vector<std::string> lib_names_;
    struct VirtualReservation {
        uint32_t base = 0;
        uint32_t size = 0;
        uint32_t page_size = 0x1000;
    };
    std::vector<VirtualReservation> virtual_reservations_;
    std::vector<Xex2ResourceEntry> resources_;
    Xex2TlsInfo tls_info_{};
    XenonVfs vfs_;
    uint32_t next_heap_addr_ = 0x60000000U;
    uint32_t next_virtual_4k_addr_ = 0x00010000U;
    uint32_t next_virtual_64k_addr_ = 0x40000000U;
    uint32_t top_virtual_4k_addr_ = 0x40000000U;
    uint32_t top_virtual_64k_addr_ = 0x7F000000U;
    uint32_t next_phys_addr_ = 0x41000000U;
    uint32_t xma_pool_base_ = 0U;
    std::vector<uint8_t> xma_pool_used_;
    uint32_t next_data_addr_ = 0x30000000U;
    uint32_t timestamp_bundle_addr_ = 0U;
    uint32_t next_handle_ = 0x100U;
    std::unordered_map<uint32_t, uint32_t> empty_content_enumerators_;
    uint32_t next_thread_id_ = 2U;
    uint32_t next_tls_slot_ = 0U;
    uint32_t next_dyn_thunk_ = 0U;
    std::unordered_map<uint32_t, uint64_t> file_read_counts_;
    std::unordered_map<uint32_t, uint64_t> cpu_pc_samples_;
    uint8_t xam_lib_idx_ = 1U;
    std::unordered_map<uint32_t, uint32_t> tls_values_;
    std::vector<GuestThread> threads_;
    std::vector<GuestEvent> events_;
    std::vector<GuestSemaphore> semaphores_;
    std::vector<uint32_t> audio_clients_;
    std::vector<GuestModule> loaded_modules_;
    std::vector<ExecRegion> exec_regions_;
    KnowledgeDb knowledge_db_;
    ExecTraceRing trace_ring_;
    GpuDiagnostics gpu_diagnostics_;
    uint32_t gpu_ring_phys_ptr_ = 0;
    uint32_t gpu_ring_size_log2_ = 0;
    uint32_t gpu_ring_read_index_ = 0;
    uint32_t gpu_rptr_writeback_phys_ = 0;
    uint64_t last_gpu_wptr_ns_ = 0;
    std::unordered_map<uint32_t, std::vector<uint32_t>> dpc_return_lrs_;

public:
    struct Sha256Ctx {
        uint32_t state[8];
        uint64_t count;
        uint8_t buffer[64];
    };
    struct Sha1Ctx {
        uint32_t state[5];
        uint64_t count;
        uint8_t buffer[64];
    };

private:
    std::unordered_map<uint32_t, Sha256Ctx> sha256_contexts_;
    std::unordered_map<uint32_t, size_t> dir_enum_pos_;
    std::unordered_map<uint32_t, std::vector<VfsDirEntry>> dir_enum_cache_;
    std::unordered_map<uint32_t, Sha1Ctx> sha1_contexts_;

    void resolve_module_imports(const Xex2Parsed& xex, GuestMemory& mem);
    void register_module_sections(const std::string& module_name, const Xex2Parsed& xex,
                                  const GuestMemory& mem, std::vector<Xex2SectionInfo>& out_sections);
};

} // namespace x360
