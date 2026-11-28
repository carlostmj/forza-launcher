#include "xenon_kernel.hpp"
#include "xenon_cpu.hpp"
#include "xenon_device_control.hpp"

#include <cstdio>
#include <cstring>

namespace x360 {

void XenonKernel::reset() {
    lib_names_.clear();
    resources_.clear();
    recent_calls_.clear();
    vfs_.reset();
    next_heap_addr_ = 0x40000000U;
    next_handle_ = 0x100U;
    next_thread_id_ = 2U;
    next_tls_slot_ = 0U;
    next_dyn_thunk_ = 0U;
    xam_lib_idx_ = 1U;
    tls_values_.clear();
    threads_.clear();
    events_.clear();
    semaphores_.clear();
}

void XenonKernel::dump_recent_calls() const {
    std::fprintf(stderr, "=== Last %zu kernel calls ===\n", recent_calls_.size());
    for (const auto& c : recent_calls_) {
        std::fprintf(stderr, "  [T%u PC=0x%08X LR=0x%08X] %s!0x%04X r3=0x%08X r4=0x%08X r5=0x%08X\n",
                     c.tid, c.pc, c.lr, c.lib.c_str(), c.ordinal, c.r3, c.r4, c.r5);
    }
}

void XenonKernel::init_main_thread(GuestMemory& mem, uint32_t entry_point, uint32_t stack_size) {
    threads_.clear();
    const uint32_t sz = stack_size != 0 ? stack_size : 0x10000U;
    GuestThread main_t{};
    main_t.handle = next_handle_++;
    main_t.thread_id = 1U;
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
    lib_names_ = xex.import_libraries;
    resources_ = xex.resources;
    tls_info_ = xex.tls_info;

    constexpr uint32_t kKernelDataBase = 0x30000000U;
    mem.allocate_range(kKernelDataBase, 0x10000U);
    mem.allocate_range(0x31000000U, 0x10000U); // Dynamic XexGetProcedureAddress thunks
    uint32_t next_data_addr = kKernelDataBase;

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
                const uint32_t data_addr = next_data_addr;
                next_data_addr += 0x100U;
                if (ordinal == 0x0193U) {
                    // XboxHardwareInfo: flags (0x20000000 = 64MB? or retail 0x00000000), num_cpus = 6
                    mem.write_be32(data_addr + 0x00, 0x00000000U);
                    mem.write_be32(data_addr + 0x04, 0x00000006U);
                } else if (ordinal == 0x0158U) {
                    // XboxKrnlVersion: major=2, minor=0, build=17559, qfe=0
                    mem.write_be32(data_addr + 0x00, (2U << 16) | 0U);
                    mem.write_be32(data_addr + 0x04, (17559U << 16) | 0U);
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

    if (lib == "xboxkrnl.exe") {
        switch (ordinal) {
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
            gt.cpu.gpr[3] = start_addr;
            gt.cpu.gpr[4] = start_ctx;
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
        case 0x0019: { // ExTerminateThread
            std::fprintf(stderr, "[THREAD] ExTerminateThread T%u (handle=0x%X) at PC=0x%08X LR=0x%08X r3=0x%08X\n",
                         thread.thread_id, thread.handle, cpu.pc, static_cast<uint32_t>(cpu.lr), static_cast<uint32_t>(cpu.gpr[3]));
            thread.terminated = true;
            out_yield = true;
            return true;
        }
        case 0x0083: { // Keep stack untouched; return STATUS_SUCCESS
            cpu.gpr[3] = 0;
            return true;
        }
        case 0x0084: { // Do not clobber stack beyond r3
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0099: { // KeSetEvent / KeResetEvent / sync primitive on 0x7000FAE0
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x0097: { // KeWaitForSingleObject
            cpu.gpr[3] = 0; // STATUS_WAIT_0
            out_yield = true; // let other ready threads run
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
        case 0x0052: { // KeGetCurrentProcessType / KeEnterCriticalRegion
            cpu.gpr[3] = 1U; // USER_PROC
            return true;
        }
        case 0x0065: { // KeQueryPerformanceFrequency
            cpu.gpr[3] = 50000000ULL; // 50 MHz Xenon timebase
            return true;
        }
        case 0x0066: { // KeQuerySystemTime(PLARGE_INTEGER CurrentTime)
            uint32_t out_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            // Fixed deterministic FILETIME (2026-01-01)
            constexpr uint64_t kFileTime = 0x01DC7B0000000000ULL;
            mem.write_be32(out_ptr + 0x00, static_cast<uint32_t>(kFileTime >> 32));
            mem.write_be32(out_ptr + 0x04, static_cast<uint32_t>(kFileTime & 0xFFFFFFFFU));
            return true;
        }
        case 0x00CC:   // NtAllocateVirtualMemory(BaseAddress*, ZeroBits, RegionSize*, AllocationType, Protect)
        case 0x00C6: { // alias
            uint32_t base_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t size_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t base = 0, size = 0;
            mem.read_be32(base_ptr, base);
            mem.read_be32(size_ptr, size);
            if (size == 0) size = 0x10000U;
            size = (size + 0xFFFU) & ~0xFFFU;
            if (base == 0) {
                base = next_heap_addr_;
                next_heap_addr_ += (size + 0xFFFFU) & ~0xFFFFU;
            }
            mem.allocate_range(base, size);
            mem.write_be32(base_ptr, base);
            mem.write_be32(size_ptr, size);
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
                cpu.gpr[3] = 0; // STATUS_SUCCESS for kernel event/thread/mutant handles
            }
            return true;
        }
        case 0x00D1: { // NtCreateEvent(Handle*, ObjectAttributes, EventType, InitialState)
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t event_type = static_cast<uint32_t>(cpu.gpr[5]);
            bool initial_state  = (cpu.gpr[6] & 0xFFU) != 0;
            uint32_t h = next_handle_++;
            events_.push_back({h, event_type == 0U, initial_state});
            mem.write_be32(handle_ptr, h);
            std::fprintf(stderr, "[EVENT] NtCreateEvent T%u handle=0x%X manual=%d init=%d LR=0x%08X\n",
                         thread.thread_id, h, (event_type == 0U) ? 1 : 0, initial_state ? 1 : 0,
                         static_cast<uint32_t>(cpu.lr));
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

            uint32_t root_dir = 0;
            uint32_t name_str_ptr = 0;
            if (!mem.read_be32(obj_attr_ptr + 0x00, root_dir) ||
                !mem.read_be32(obj_attr_ptr + 0x04, name_str_ptr) ||
                name_str_ptr == 0) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }

            uint8_t hdr[4]{};
            uint32_t str_buf = 0;
            if (!mem.read_bytes(name_str_ptr, hdr, 4) || !mem.read_be32(name_str_ptr + 4, str_buf)) {
                cpu.gpr[3] = 0xC000000DU;
                return true;
            }
            const uint16_t str_len = static_cast<uint16_t>((static_cast<uint16_t>(hdr[0]) << 8) | hdr[1]);
            std::string vpath;
            if (str_buf && str_len > 0 && str_len < 1024) {
                std::vector<uint8_t> raw(str_len);
                if (mem.read_bytes(str_buf, raw.data(), str_len)) {
                    // Check if UTF-16BE (every even byte is 0 for ASCII)
                    if (str_len >= 2 && (str_len % 2 == 0) && raw[0] == 0 && raw[1] != 0) {
                        for (size_t i = 0; i + 1 < raw.size(); i += 2) {
                            if (raw[i + 1] == 0) break;
                            vpath.push_back(static_cast<char>(raw[i + 1]));
                        }
                    } else {
                        for (uint8_t b : raw) {
                            if (b == 0) break;
                            vpath.push_back(static_cast<char>(b));
                        }
                    }
                }
            }

            if (root_dir != 0 && vfs_.is_valid_handle(root_dir)) {
                std::string root_vpath = vfs_.get_handle_virtual_path(root_dir);
                if (!root_vpath.empty() && root_vpath.back() != '\\') {
                    root_vpath.push_back('\\');
                }
                while (!vpath.empty() && (vpath.front() == '\\' || vpath.front() == '/')) {
                    vpath.erase(vpath.begin());
                }
                vpath = root_vpath + vpath;
            }

            const VfsOpenResult res = vfs_.open_or_create(vpath, access, disp, opts, is_create, thread.thread_id);
            mem.write_be32(handle_ptr, res.handle);
            if (iosb_ptr) {
                mem.write_be32(iosb_ptr + 0x00, res.nt_status);
                mem.write_be32(iosb_ptr + 0x04, res.info);
            }
            cpu.gpr[3] = res.nt_status;
            return true;
        }
        case 0x00E4: { // NtQueryInformationFile(FileHandle, IoStatusBlock*, FileInformation, Length, FileInfoClass)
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
            uint32_t iosb_ptr   = static_cast<uint32_t>(cpu.gpr[7]);
            uint32_t buf_ptr    = static_cast<uint32_t>(cpu.gpr[8]);
            uint32_t length     = static_cast<uint32_t>(cpu.gpr[9]);
            uint32_t offset_ptr = static_cast<uint32_t>(cpu.gpr[10]);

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
            cpu.gpr[3] = rres.nt_status;
            return true;
        }
        case 0x00D5: { // NtCreateSemaphore(Handle*, ObjectAttributes, InitialCount, MaximumCount)
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            int32_t init_cnt    = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[5]));
            int32_t max_cnt     = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[6]));
            uint32_t h = next_handle_++;
            semaphores_.push_back({h, init_cnt, max_cnt > 0 ? max_cnt : 1});
            std::fprintf(stderr, "[SEM] NtCreateSemaphore T%u handle=0x%X init=%d max=%d LR=0x%08X\n",
                         thread.thread_id, h, init_cnt, max_cnt, static_cast<uint32_t>(cpu.lr));
            if (handle_ptr) mem.write_be32(handle_ptr, h);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x010D: { // NtReleaseSemaphore(Handle, ReleaseCount, PreviousCount*)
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
                    std::fprintf(stderr, "[EVENT] NtSetEvent T%u handle=0x%X prev=%d -> 1 LR=0x%08X\n",
                                 thread.thread_id, handle, ev.signaled ? 1 : 0, static_cast<uint32_t>(cpu.lr));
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
        case 0x00FD: { // NtWaitForSingleObjectEx(Handle, WaitMode, Alertable, Timeout*)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t timeout_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            std::fprintf(stderr, "[WAIT] NtWaitForSingleObjectEx T%u handle=0x%X timeout_ptr=0x%08X LR=0x%08X\n",
                         thread.thread_id, handle, timeout_ptr, static_cast<uint32_t>(cpu.lr));
            bool is_zero_timeout = false;
            if (timeout_ptr != 0) {
                uint32_t hi = 0, lo = 0;
                if (mem.read_be32(timeout_ptr + 0, hi) && mem.read_be32(timeout_ptr + 4, lo)) {
                    if (hi == 0 && lo == 0) is_zero_timeout = true;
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
                    out_yield = true;
                    return true;
                }
            }
            cpu.gpr[3] = 0; // STATUS_WAIT_0
            out_yield = true;
            return true;
        }
        case 0x0105: { // Sync/wait or spinlock release
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            out_yield = true;
            return true;
        }
        case 0x0110: { // NtResumeThread(HANDLE ThreadHandle, PULONG SuspendCount)
            uint32_t handle = static_cast<uint32_t>(cpu.gpr[3]);
            for (auto& t : threads_) {
                if (t.handle == handle) {
                    t.suspended = false;
                    break;
                }
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0125: { // RtlEnterCriticalSection(PRTL_CRITICAL_SECTION cs)
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (cs_ptr) {
                mem.write_be32(cs_ptr + 0x18, thread.thread_id); // OwningThread
            }
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x012F:   // RtlInitializeCriticalSectionAndSpinCount(cs*, spin)
        case 0x0127: { // RtlFreeUnicodeString(PUNICODE_STRING str)
            uint32_t u_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            if (u_ptr) {
                mem.write_be32(u_ptr + 0, 0);
                mem.write_be32(u_ptr + 4, 0);
            }
            return true;
        }
        case 0x012B: { // alias
            uint32_t cs_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            mem.write_be32(cs_ptr + 0x00, 0x00010000U);
            mem.write_be32(cs_ptr + 0x10, 0xFFFFFFFFU); // LockCount = -1
            mem.write_be32(cs_ptr + 0x14, 0U);          // RecursionCount = 0
            mem.write_be32(cs_ptr + 0x18, 0U);          // OwningThread = 0
            cpu.gpr[3] = 0; // STATUS_SUCCESS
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
        case 0x012E: { // RtlNtStatusToDosError / RtlInitializeCriticalSection
            uint32_t status = static_cast<uint32_t>(cpu.gpr[3]);
            cpu.gpr[3] = (status == 0) ? 0U : 317U;
            return true;
        }
        case 0x0130: { // RtlLeaveCriticalSection
            cpu.gpr[3] = 0; // STATUS_SUCCESS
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
            cpu.gpr[3] = (st == 0U) ? 0U : (st == 0xC0000225U ? 1168U : 317U);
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
                    if (out_handle_ptr) mem.write_be32(out_handle_ptr, 0);
                    cpu.gpr[3] = 0xC0000225U; // STATUS_NOT_FOUND
                }
            }
            return true;
        }
        case 0x0197: { // XexGetProcedureAddress(moduleHandle, ordinal, out_fn_ptr)
            uint32_t ordinal_or_name = static_cast<uint32_t>(cpu.gpr[4]);
            uint32_t out_fn_ptr = static_cast<uint32_t>(cpu.gpr[5]);
            uint32_t thunk_addr = 0x31000000U + (next_dyn_thunk_++ * 4U);
            uint32_t trap_insn = (1U << 26) | (static_cast<uint32_t>(xam_lib_idx_) << 16) | (ordinal_or_name & 0xFFFFU);
            mem.write_be32(thunk_addr, trap_insn);
            if (out_fn_ptr) mem.write_be32(out_fn_ptr, thunk_addr);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
            return true;
        }
        case 0x0199: { // XexLoadImage(name, type_info, ver, phandle)
            uint32_t name_ptr = static_cast<uint32_t>(cpu.gpr[3]);
            uint32_t handle_ptr = static_cast<uint32_t>(cpu.gpr[6]);
            char mod_name[64]{};
            for (int i = 0; i < 63; ++i) {
                uint8_t ch = 0;
                if (!mem.read_bytes(name_ptr + i, &ch, 1) || ch == 0) break;
                mod_name[i] = static_cast<char>(ch);
            }
            std::fprintf(stderr, "[XexLoadImage] '%s' (LR=0x%08X)\n", mod_name, static_cast<uint32_t>(cpu.lr));
            // XexLoadImage returns a guest pointer to a LDR_DATA_TABLE_ENTRY-like structure
            uint32_t mod_ptr = 0x30008000U + (next_handle_++ & 0xFFU) * 0x100U;
            if (handle_ptr) mem.write_be32(handle_ptr, mod_ptr);
            cpu.gpr[3] = 0; // STATUS_SUCCESS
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
        default:
            break;
        }
    } else if (lib == "xam.xex") {
        switch (ordinal) {
        case 0x0037: // XGetAVPack
            cpu.gpr[3] = 6; // VGA
            return true;
        case 0x01F7: // XamNotifyCreateListener
            cpu.gpr[3] = next_handle_++;
            return true;
        case 0x01A4: { // XamLoaderLaunchTitle(szLaunchPath, dwFlags)
            for (auto& t : threads_) {
                t.terminated = true;
            }
            out_yield = true;
            cpu.gpr[3] = 0;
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
