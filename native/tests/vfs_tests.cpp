#include "guest_memory.hpp"
#include "xenon_cpu.hpp"
#include "xenon_device_control.hpp"
#include "xenon_kernel.hpp"
#include "xenon_re_lab.hpp"
#include "xenon_vfs.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

void write_be16(x360::GuestMemory& mem, uint32_t addr, uint16_t v) {
    uint8_t b[2] = { static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v & 0xFFU) };
    assert(mem.write_bytes(addr, b, 2));
}

void write_be64(x360::GuestMemory& mem, uint32_t addr, uint64_t v) {
    assert(mem.write_be32(addr + 0, static_cast<uint32_t>(v >> 32)));
    assert(mem.write_be32(addr + 4, static_cast<uint32_t>(v & 0xFFFFFFFFU)));
}

} // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path temp_root = fs::temp_directory_path() / "x360runner_vfs_test";
    const fs::path outside_file = fs::temp_directory_path() / "x360runner_outside_secret.txt";

    fs::remove_all(temp_root);
    fs::create_directories(temp_root / "media");

    {
        std::ofstream f(temp_root / "media" / "sample.bin", std::ios::binary);
        const char payload[] = "FORZA_HORIZON_VFS_TEST_0123456789";
        f.write(payload, sizeof(payload) - 1);
    }
    {
        std::ofstream f(outside_file, std::ios::binary);
        f << "SECRET";
    }

    x360::XenonVfs vfs;
    vfs.set_log_level(x360::VfsLogLevel::ErrorsOnly);
    assert(vfs.register_device("game:\\", temp_root));
    assert(vfs.register_device("\\Device\\Cdrom0\\", temp_root));
    assert(!vfs.register_device("game:\\", temp_root / "missing_dir"));

    // 1. Resolution tests
    auto r1 = vfs.resolver().resolve("game:\\media\\sample.bin");
    assert(r1.has_value());
    auto r2 = vfs.resolver().resolve("\\Device\\Cdrom0\\media\\sample.bin");
    assert(r2.has_value());
    assert(!vfs.resolver().resolve("").has_value());
    assert(!vfs.resolver().resolve("unknown:\\media\\sample.bin").has_value());

    // 2. Path traversal & malformed path protection
    assert(!vfs.resolver().resolve("game:\\..\\x360runner_outside_secret.txt").has_value());
    assert(!vfs.resolver().resolve("game:\\media\\..\\..\\x360runner_outside_secret.txt").has_value());
    assert(!vfs.resolver().resolve("game:\\C:\\Windows\\System32\\cmd.exe").has_value());
    assert(!vfs.resolver().resolve(std::string("game:\\media\x01" "bad")).has_value());

    // 3. Non-existent file & directory
    auto not_found = vfs.open_or_create("game:\\media\\does_not_exist.bin", 0x00100001U, 1U, 0U, true);
    assert(not_found.nt_status == 0xC0000034U); // STATUS_OBJECT_NAME_NOT_FOUND
    auto bad_dir = vfs.open_or_create("game:\\no_such_dir\\file.bin", 0x00100001U, 1U, 0U, true);
    assert(bad_dir.nt_status == 0xC0000034U);

    // 4. Open existing file, query size, partial/offset/full reads, close, invalid handle
    auto opened = vfs.open_or_create("game:\\media\\sample.bin", 0x00100001U, 1U, 0x40U, true);
    assert(opened.nt_status == 0);
    assert(opened.handle >= 0x1000U);

    x360::VfsFileInfo info{};
    assert(vfs.query_information(opened.handle, info) == 0);
    assert(info.file_size == 33);
    assert(!info.is_directory);

    std::vector<uint8_t> buf;
    // Partial read (5 bytes from start)
    auto rd1 = vfs.read_file(opened.handle, nullptr, 5, buf);
    assert(rd1.nt_status == 0 && rd1.bytes_read == 5);
    assert(std::string(buf.begin(), buf.end()) == "FORZA");

    // Offset read (at offset 14, 8 bytes)
    uint64_t off = 14;
    auto rd2 = vfs.read_file(opened.handle, &off, 8, buf);
    assert(rd2.nt_status == 0 && rd2.bytes_read == 8);
    assert(std::string(buf.begin(), buf.end()) == "VFS_TEST");

    // Full read from offset 0
    off = 0;
    auto rd3 = vfs.read_file(opened.handle, &off, 100, buf);
    assert(rd3.nt_status == 0 && rd3.bytes_read == 33);
    assert(std::string(buf.begin(), buf.end()) == "FORZA_HORIZON_VFS_TEST_0123456789");

    // Close and verify invalid handle after close
    assert(vfs.close_handle(opened.handle) == 0);
    assert(vfs.close_handle(opened.handle) == 0xC0000008U); // STATUS_INVALID_HANDLE
    assert(vfs.read_file(opened.handle, nullptr, 4, buf).nt_status == 0xC0000008U);
    assert(vfs.query_information(0xDEADBEEFU, info) == 0xC0000008U);

    // 5. Integration test with GuestMemory + XenonKernel NT handlers
    x360::GuestMemory mem;
    mem.allocate_range(0x70000000U, 0x20000U);
    x360::Xex2Parsed dummy_xex{};
    dummy_xex.import_libraries = {"xboxkrnl.exe", "xam.xex"};
    x360::XenonKernel kernel;
    kernel.resolve_imports(dummy_xex, mem);
    kernel.init_main_thread(mem, 0x82000000U, 0x10000U);
    kernel.vfs().set_log_level(x360::VfsLogLevel::ErrorsOnly);
    assert(kernel.vfs().register_device("\\Device\\Cdrom0\\", temp_root));

    auto& thread = kernel.threads()[0];
    const std::string vpath = "\\Device\\Cdrom0\\media\\sample.bin";
    const uint32_t str_buf_addr = 0x70002000U;
    mem.write_bytes(str_buf_addr, vpath.data(), static_cast<uint32_t>(vpath.size()));
    const uint32_t ansi_str_addr = 0x70002100U;
    write_be16(mem, ansi_str_addr + 0, static_cast<uint16_t>(vpath.size()));
    write_be16(mem, ansi_str_addr + 2, static_cast<uint16_t>(vpath.size() + 1));
    mem.write_be32(ansi_str_addr + 4, str_buf_addr);

    const uint32_t obj_attr_addr = 0x70002200U;
    mem.write_be32(obj_attr_addr + 0, 0);
    mem.write_be32(obj_attr_addr + 4, ansi_str_addr);
    mem.write_be32(obj_attr_addr + 8, 0);

    const uint32_t handle_out = 0x70002300U;
    const uint32_t iosb_addr = 0x70002400U;
    thread.cpu.gpr[3] = handle_out;
    thread.cpu.gpr[4] = 0x00100001U;
    thread.cpu.gpr[5] = obj_attr_addr;
    thread.cpu.gpr[6] = iosb_addr;
    thread.cpu.gpr[10] = 1U; // FILE_OPEN
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0x40U);

    bool yield = false;
    std::string detail;
    assert(kernel.handle_thunk(0, 0x00D2, thread, mem, yield, detail)); // NtCreateFile
    assert(thread.cpu.gpr[3] == 0);
    uint32_t guest_handle = 0;
    assert(mem.read_be32(handle_out, guest_handle) && guest_handle >= 0x1000U);

    // NtQueryInformationFile (FileStandardInformation = 5)
    const uint32_t info_buf = 0x70002500U;
    thread.cpu.gpr[3] = guest_handle;
    thread.cpu.gpr[4] = iosb_addr;
    thread.cpu.gpr[5] = info_buf;
    thread.cpu.gpr[6] = 24;
    thread.cpu.gpr[7] = 5;
    assert(kernel.handle_thunk(0, 0x00E4, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    uint32_t sz_lo = 0;
    assert(mem.read_be32(info_buf + 12, sz_lo) && sz_lo == 33);

    // NtReadFile at offset 6, 7 bytes ("HORIZON")
    const uint32_t read_buf = 0x70002600U;
    const uint32_t off_addr = 0x70002700U;
    write_be64(mem, off_addr, 6ULL);
    thread.cpu.gpr[3] = guest_handle;
    thread.cpu.gpr[4] = 0;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    thread.cpu.gpr[7] = iosb_addr;
    thread.cpu.gpr[8] = read_buf;
    thread.cpu.gpr[9] = 7;
    thread.cpu.gpr[10] = off_addr;
    assert(kernel.handle_thunk(0, 0x00F0, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    char out_str[8]{};
    assert(mem.read_bytes(read_buf, out_str, 7));
    assert(std::string(out_str, 7) == "HORIZON");

    // NtClose (0x00CF)
    thread.cpu.gpr[3] = guest_handle;
    assert(kernel.handle_thunk(0, 0x00CF, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    assert(!kernel.vfs().is_valid_handle(guest_handle));

    // Test \Device\Image root directory open + relative open via RootDirectory
    assert(kernel.vfs().register_device("\\Device\\Image\\", temp_root));
    const std::string img_root = "\\Device\\Image";
    mem.write_bytes(str_buf_addr, img_root.data(), static_cast<uint32_t>(img_root.size()));
    write_be16(mem, ansi_str_addr + 0, static_cast<uint16_t>(img_root.size()));
    write_be16(mem, ansi_str_addr + 2, static_cast<uint16_t>(img_root.size() + 1));
    mem.write_be32(ansi_str_addr + 4, str_buf_addr);
    mem.write_be32(obj_attr_addr + 0, 0);
    mem.write_be32(obj_attr_addr + 4, ansi_str_addr);
    thread.cpu.gpr[3] = handle_out;
    thread.cpu.gpr[4] = 0x00100001U;
    thread.cpu.gpr[5] = obj_attr_addr;
    thread.cpu.gpr[6] = iosb_addr;
    thread.cpu.gpr[10] = 1U;
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0x01U); // FILE_DIRECTORY_FILE
    assert(kernel.handle_thunk(0, 0x00D2, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    uint32_t dir_handle = 0;
    assert(mem.read_be32(handle_out, dir_handle) && dir_handle >= 0x1000U);

    // Open media\sample.bin relative to \Device\Image handle
    const std::string rel_path = "media\\sample.bin";
    mem.write_bytes(str_buf_addr, rel_path.data(), static_cast<uint32_t>(rel_path.size()));
    write_be16(mem, ansi_str_addr + 0, static_cast<uint16_t>(rel_path.size()));
    write_be16(mem, ansi_str_addr + 2, static_cast<uint16_t>(rel_path.size() + 1));
    mem.write_be32(obj_attr_addr + 0, dir_handle);
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0x40U);
    assert(kernel.handle_thunk(0, 0x00D2, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    uint32_t rel_handle = 0;
    assert(mem.read_be32(handle_out, rel_handle) && rel_handle != dir_handle);
    thread.cpu.gpr[3] = rel_handle;
    assert(kernel.handle_thunk(0, 0x00CF, thread, mem, yield, detail));

    // 6. NtDeviceIoControlFile (0x00D9) tests on \Device\Image (dir_handle)
    const uint32_t ioctl_iosb = 0x70002800U;
    // 6a. Known IOCTL 0x00024400 (CheckVerify) with valid handle and IoStatusBlock
    thread.cpu.gpr[14] = 0xCAFEBABE12345678ULL; // non-volatile register preservation check
    thread.cpu.gpr[3] = dir_handle;
    thread.cpu.gpr[4] = 0x0111U;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    thread.cpu.gpr[7] = ioctl_iosb;
    thread.cpu.gpr[8] = x360::kIoctlImageCheckVerify;
    thread.cpu.gpr[9] = 0;
    thread.cpu.gpr[10] = 0;
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0);
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x58U, 0);
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    assert(thread.cpu.gpr[14] == 0xCAFEBABE12345678ULL);
    uint32_t iosb_st = 0xFFFFFFFFU, iosb_info = 0xFFFFFFFFU;
    assert(mem.read_be32(ioctl_iosb + 0, iosb_st) && iosb_st == 0);
    assert(mem.read_be32(ioctl_iosb + 4, iosb_info) && iosb_info == 0);

    // 6b. Unknown IOCTL on \Device\Image -> STATUS_INVALID_DEVICE_REQUEST (0xC0000010)
    thread.cpu.gpr[3] = dir_handle;
    thread.cpu.gpr[8] = 0x00024999U;
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0xC0000010U);
    assert(mem.read_be32(ioctl_iosb + 0, iosb_st) && iosb_st == 0xC0000010U);

    // 6c. Invalid handle -> STATUS_INVALID_HANDLE (0xC0000008)
    thread.cpu.gpr[3] = 0x9999U;
    thread.cpu.gpr[8] = x360::kIoctlImageCheckVerify;
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0xC0000008U);

    // 6d. Invalid input/output buffer -> STATUS_ACCESS_VIOLATION (0xC0000005)
    thread.cpu.gpr[3] = dir_handle;
    thread.cpu.gpr[9] = 0x12340000U; // unmapped input buffer
    thread.cpu.gpr[10] = 16U;
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0xC0000005U);

    thread.cpu.gpr[9] = 0;
    thread.cpu.gpr[10] = 0;
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0x12340000U); // unmapped output buffer
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x58U, 16U);
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0xC0000005U);

    // 6e. Valid input buffer with non-zero length on CheckVerify -> STATUS_INVALID_PARAMETER (0xC000000D)
    thread.cpu.gpr[9] = 0x70002600U;
    thread.cpu.gpr[10] = 4U;
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x54U, 0);
    mem.write_be32(static_cast<uint32_t>(thread.cpu.gpr[1]) + 0x58U, 0);
    assert(kernel.handle_thunk(0, 0x00D9, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0xC000000DU);

    thread.cpu.gpr[3] = dir_handle;
    assert(kernel.handle_thunk(0, 0x00CF, thread, mem, yield, detail));

    // 7. Regression test for NtWaitForSingleObjectEx (0x00FD) blocking on an active child thread
    thread.cpu.gpr[3] = handle_out;
    thread.cpu.gpr[4] = 0x10000U;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0x82001000U;
    thread.cpu.gpr[7] = 0x82002000U;
    thread.cpu.gpr[8] = 0;
    thread.cpu.gpr[9] = 0; // not suspended
    assert(kernel.handle_thunk(0, 0x000D, thread, mem, yield, detail)); // ExCreateThread
    uint32_t child_handle = 0;
    assert(mem.read_be32(handle_out, child_handle));

    thread.cpu.gpr[3] = child_handle;
    thread.cpu.gpr[4] = 1; // UserMode
    thread.cpu.gpr[5] = 0; // Alertable=FALSE
    thread.cpu.gpr[6] = 0; // Timeout=NULL (infinite)
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == child_handle && yield);
    thread.waiting = false;
    thread.wait_handle = 0;

    // 8. Regression test for GuestEvent (NtCreateEvent + NtWaitForSingleObjectEx)
    const uint32_t ev_out = 0x70002900U;
    thread.cpu.gpr[3] = ev_out;
    thread.cpu.gpr[4] = 0;
    thread.cpu.gpr[5] = 1; // SynchronizationEvent
    thread.cpu.gpr[6] = 0; // initially not signaled
    assert(kernel.handle_thunk(0, 0x00D1, thread, mem, yield, detail));
    uint32_t ev_handle = 0;
    assert(mem.read_be32(ev_out, ev_handle));

    thread.cpu.gpr[3] = ev_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == ev_handle && yield);
    thread.waiting = false;
    thread.wait_handle = 0;

    // 9. Regression test for manual-reset vs auto-reset GuestEvent (NtSetEvent 0x00F5 + NtClearEvent 0x00CE)
    thread.cpu.gpr[3] = ev_handle;
    thread.cpu.gpr[4] = 0;
    assert(kernel.handle_thunk(0, 0x00F5, thread, mem, yield, detail)); // NtSetEvent
    assert(thread.cpu.gpr[3] == 0);

    // Waiting on signaled auto-reset event succeeds immediately and resets it
    thread.cpu.gpr[3] = ev_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(!thread.waiting && thread.cpu.gpr[3] == 0);

    // Waiting again blocks because auto-reset cleared it
    thread.cpu.gpr[3] = ev_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == ev_handle);
    thread.waiting = false;
    thread.wait_handle = 0;

    // Manual-reset event (NotificationEvent = 0) stays signaled until NtClearEvent
    const uint32_t manual_ev_out = 0x70002910U;
    thread.cpu.gpr[3] = manual_ev_out;
    thread.cpu.gpr[4] = 0;
    thread.cpu.gpr[5] = 0; // NotificationEvent (manual-reset)
    thread.cpu.gpr[6] = 1; // initially signaled
    assert(kernel.handle_thunk(0, 0x00D1, thread, mem, yield, detail));
    uint32_t manual_ev_handle = 0;
    assert(mem.read_be32(manual_ev_out, manual_ev_handle));

    for (int i = 0; i < 2; ++i) {
        thread.cpu.gpr[3] = manual_ev_handle;
        thread.cpu.gpr[4] = 1;
        thread.cpu.gpr[5] = 0;
        thread.cpu.gpr[6] = 0;
        assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
        assert(!thread.waiting && thread.cpu.gpr[3] == 0);
    }

    thread.cpu.gpr[3] = manual_ev_handle;
    assert(kernel.handle_thunk(0, 0x00CE, thread, mem, yield, detail)); // NtClearEvent
    assert(thread.cpu.gpr[3] == 0);
    thread.cpu.gpr[3] = manual_ev_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == manual_ev_handle);
    thread.waiting = false;
    thread.wait_handle = 0;

    // 10. Regression test for GuestSemaphore (NtCreateSemaphore 0x00D5 + NtReleaseSemaphore 0x010D + NtWaitForSingleObjectEx 0x00FD)
    const uint32_t sem_out = 0x70002920U;
    const uint32_t prev_cnt_out = 0x70002928U;
    thread.cpu.gpr[3] = sem_out;
    thread.cpu.gpr[4] = 0;
    thread.cpu.gpr[5] = 0; // initial count = 0
    thread.cpu.gpr[6] = 2; // max count = 2
    assert(kernel.handle_thunk(0, 0x00D5, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    uint32_t sem_handle = 0;
    assert(mem.read_be32(sem_out, sem_handle));
    assert(sem_handle != 0);

    // Waiting on empty semaphore blocks
    thread.cpu.gpr[3] = sem_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == sem_handle && yield);
    thread.waiting = false;
    thread.wait_handle = 0;

    // Release 2 units and verify two waits succeed while the third blocks
    thread.cpu.gpr[3] = sem_handle;
    thread.cpu.gpr[4] = 2;
    thread.cpu.gpr[5] = prev_cnt_out;
    assert(kernel.handle_thunk(0, 0x010D, thread, mem, yield, detail));
    assert(thread.cpu.gpr[3] == 0);
    uint32_t prev_cnt = 99;
    assert(mem.read_be32(prev_cnt_out, prev_cnt));
    assert(prev_cnt == 0);

    for (int i = 0; i < 2; ++i) {
        thread.cpu.gpr[3] = sem_handle;
        thread.cpu.gpr[4] = 1;
        thread.cpu.gpr[5] = 0;
        thread.cpu.gpr[6] = 0;
        assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
        assert(!thread.waiting && thread.cpu.gpr[3] == 0);
    }

    thread.cpu.gpr[3] = sem_handle;
    thread.cpu.gpr[4] = 1;
    thread.cpu.gpr[5] = 0;
    thread.cpu.gpr[6] = 0;
    assert(kernel.handle_thunk(0, 0x00FD, thread, mem, yield, detail));
    assert(thread.waiting && thread.wait_handle == sem_handle);
    thread.waiting = false;
    thread.wait_handle = 0;

    // 11. Regression test for NtOpenFile (0x00DF) + \Device\Harddisk0\partition0 logical device
    {
        // Invalid parameter check on 0x00DF (null FileHandle pointer)
        thread.cpu.gpr[3] = 0;
        thread.cpu.gpr[4] = 0x00100001U;
        thread.cpu.gpr[5] = 0x70002A00U;
        assert(kernel.handle_thunk(0, 0x00DF, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC000000DU);

        // Open existing file via NtOpenFile (0x00DF)
        const std::string vpath = "game:\\media\\test_open.bin";
        {
            std::ofstream ofs(temp_root / "media" / "test_open.bin", std::ios::binary);
            ofs << "FH";
        }
        const uint32_t str_addr = 0x70002A20U;
        const uint32_t ansi_addr = 0x70002A10U;
        const uint32_t oa_addr = 0x70002A30U;
        const uint32_t iosb_addr = 0x70002A40U;
        const uint32_t handle_out = 0x70002A48U;
        mem.write_bytes(str_addr, vpath.data(), static_cast<uint32_t>(vpath.size()));
        const uint32_t len_pair = (static_cast<uint32_t>(vpath.size()) << 16) | static_cast<uint32_t>(vpath.size() + 1);
        mem.write_be32(ansi_addr + 0, len_pair);
        mem.write_be32(ansi_addr + 4, str_addr);
        mem.write_be32(oa_addr + 0, 0);
        mem.write_be32(oa_addr + 4, ansi_addr);

        thread.cpu.gpr[3] = handle_out;
        thread.cpu.gpr[4] = 0x00100001U;
        thread.cpu.gpr[5] = oa_addr;
        thread.cpu.gpr[6] = iosb_addr;
        thread.cpu.gpr[7] = 0x00000003U;
        thread.cpu.gpr[8] = 0x00000020U;
        assert(kernel.handle_thunk(0, 0x00DF, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        uint32_t opened_h = 0;
        assert(mem.read_be32(handle_out, opened_h));
        assert(opened_h >= 0x1000U);
        assert(kernel.vfs().close_handle(opened_h) == 0);

        // \Device\Harddisk0\partition0 opens as LogicalDevice without creating a host folder
        const auto part0 = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\partition0", 0x00100001U, 1U, 0x00000020U, true);
        assert(part0.nt_status == 0);
        assert(part0.handle >= 0x1000U);
        assert(!fs::exists(temp_root / "partition0"));

        std::vector<uint8_t> dev_buf;
        const auto dev_read = kernel.vfs().read_file(part0.handle, nullptr, 16, dev_buf);
        assert(dev_read.nt_status == 0);
        assert(dev_read.bytes_read == 16 && dev_buf.size() == 16);
        assert(kernel.vfs().close_handle(part0.handle) == 0);

        // Nonexistent subpath under partition0 must still fail
        const auto part0_sub = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\partition0\\missing.bin", 0x00100001U, 1U, 0x00000020U, false);
        assert(part0_sub.nt_status != 0);
    }

    // 12. Regression test for XexGetModuleHandle (0x0195), XexGetProcedureAddress (0x0197), and XexLoadImage (0x0199)
    {
        const uint32_t name_addr = 0x70002B00U;
        const uint32_t out_h_addr = 0x70002B40U;
        const uint32_t out_fn_addr = 0x70002B48U;

        const std::string xam_name = "xam.xex";
        mem.write_bytes(name_addr, xam_name.c_str(), static_cast<uint32_t>(xam_name.size() + 1));
        thread.cpu.gpr[3] = name_addr;
        thread.cpu.gpr[4] = out_h_addr;
        assert(kernel.handle_thunk(0, 0x0195, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        uint32_t xam_h = 0;
        assert(mem.read_be32(out_h_addr, xam_h));
        assert(xam_h == 0x30008000U);

        // XexGetProcedureAddress rejects null out_fn_ptr and invalid module handle
        thread.cpu.gpr[3] = xam_h;
        thread.cpu.gpr[4] = 0x0001U;
        thread.cpu.gpr[5] = 0;
        assert(kernel.handle_thunk(0, 0x0197, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC000000DU);

        thread.cpu.gpr[3] = 0x30009900U;
        thread.cpu.gpr[4] = 0x0001U;
        thread.cpu.gpr[5] = out_fn_addr;
        assert(kernel.handle_thunk(0, 0x0197, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC0000008U);

        // XexLoadImage fails cleanly on missing XEX path
        const std::string missing_xex = "game:\\nonexistent_module.xex";
        mem.write_bytes(name_addr, missing_xex.c_str(), static_cast<uint32_t>(missing_xex.size() + 1));
        thread.cpu.gpr[3] = name_addr;
        thread.cpu.gpr[4] = 0;
        thread.cpu.gpr[5] = 0;
        thread.cpu.gpr[6] = out_h_addr;
        assert(kernel.handle_thunk(0, 0x0199, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC0000034U);
    }

    // 13. Regression test for executable section registry, CPU dynamic module jump, and RE lab
    {
        x360::GuestMemory dyn_mem;
        x360::XenonKernel dyn_kernel;
        x360::Xex2Parsed main_xex{};
        main_xex.info.base_address = 0x82000000U;
        main_xex.info.image_size = 0x00100000U;
        main_xex.info.entry_point = 0x82000100U;
        dyn_mem.allocate_range(0x82000000U, 0x00100000U);
        dyn_kernel.resolve_imports(main_xex, dyn_mem);

        // Register dynamic module executable section [0x88001000, 0x88002000) and leave 0x88003000 non-executable
        dyn_mem.allocate_range(0x88000000U, 0x00010000U);
        dyn_kernel.register_exec_region(0x88001000U, 0x88002000U, 0x20000020U, "dyn_mod.xex", ".text");
        assert(dyn_kernel.is_executable_address(0x88001000U));
        assert(!dyn_kernel.is_executable_address(0x88001002U)); // unaligned
        assert(!dyn_kernel.is_executable_address(0x88003000U)); // non-executable data

        // Main code at 0x82000100 calls dynamic module at 0x88001000 via mtctr + bctrl, then jumps to non-exec 0x88003000
        dyn_mem.write_be32(0x82000100U, 0x3D608800U); // lis r11, 0x8800
        dyn_mem.write_be32(0x82000104U, 0x616B1000U); // ori r11, r11, 0x1000
        dyn_mem.write_be32(0x82000108U, 0x7D6903A6U); // mtctr r11
        dyn_mem.write_be32(0x8200010CU, 0x4E800421U); // bctrl -> 0x88001000
        dyn_mem.write_be32(0x82000110U, 0x3D608800U); // lis r11, 0x8800
        dyn_mem.write_be32(0x82000114U, 0x616B3000U); // ori r11, r11, 0x3000
        dyn_mem.write_be32(0x82000118U, 0x7D6903A6U); // mtctr r11
        dyn_mem.write_be32(0x8200011CU, 0x4E800420U); // bctr -> 0x88003000 (must be rejected!)

        // Dynamic module function at 0x88001000: li r3, 42; blr
        dyn_mem.write_be32(0x88001000U, 0x3860002AU);
        dyn_mem.write_be32(0x88001004U, 0x4E800020U);

        dyn_kernel.init_main_thread(dyn_mem, 0x82000100U, 0x10000U);
        const auto run_res = x360::run_xenon_scheduler(dyn_kernel, dyn_mem, 100);
        assert(run_res.stop_reason == x360::CpuStopReason::UnmappedFetch);
        assert(run_res.fault_pc == 0x88003000U);
        assert(dyn_kernel.threads()[0].cpu.gpr[3] == 42U);

        // RE Lab smoke checks
        assert(x360::disassemble_ppc_insn(0x88001004U, 0x4E800020U).find("blr") != std::string::npos);
        x360::ExecTraceRing ring;
        ring.push(1, 0x8200010CU, 0x82000110U, 0x88001000U, "dyn_mod.xex");
        assert(ring.snapshot().size() == 1);
    }

    // 14. Regression test for NtQueryFullAttributesFile (0x00E7) and RE Lab KnowledgeDb + API Discovery
    {
        // Null parameter check
        thread.cpu.gpr[3] = 0;
        thread.cpu.gpr[4] = 0x70002C00U;
        assert(kernel.handle_thunk(0, 0x00E7, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC000000DU);

        // Unmapped output buffer check
        thread.cpu.gpr[3] = 0x70002C40U;
        thread.cpu.gpr[4] = 0x12340000U;
        assert(kernel.handle_thunk(0, 0x00E7, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC0000005U);

        // Query existing file game:\media\test_open.bin (2 bytes)
        const std::string qpath = "game:\\media\\test_open.bin";
        const uint32_t str_addr = 0x70002C10U;
        const uint32_t ansi_addr = 0x70002C00U;
        const uint32_t oa_addr = 0x70002C50U;
        const uint32_t info_addr = 0x70002C80U;
        mem.write_bytes(str_addr, qpath.data(), static_cast<uint32_t>(qpath.size()));
        mem.write_be32(ansi_addr + 0, (static_cast<uint32_t>(qpath.size()) << 16) | static_cast<uint32_t>(qpath.size() + 1));
        mem.write_be32(ansi_addr + 4, str_addr);
        mem.write_be32(oa_addr + 0, 0);
        mem.write_be32(oa_addr + 4, ansi_addr);

        thread.cpu.gpr[3] = oa_addr;
        thread.cpu.gpr[4] = info_addr;
        assert(kernel.handle_thunk(0, 0x00E7, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        uint32_t alloc_lo = 0, eof_lo = 0, attrs = 0;
        assert(mem.read_be32(info_addr + 0x24U, alloc_lo) && alloc_lo == 4096U);
        assert(mem.read_be32(info_addr + 0x2CU, eof_lo) && eof_lo == 2U);
        assert(mem.read_be32(info_addr + 0x30U, attrs) && attrs == 0x80U);

        // Verify KnowledgeDb recorded 0x00E7 as Confirmed and persists JSON
        const auto* entry = kernel.knowledge_db().find("xboxkrnl.exe", 0x00E7);
        assert(entry != nullptr && entry->confidence == x360::ApiConfidence::Confirmed);
        const auto json_path = (temp_root / "re_test.json").string();
        assert(kernel.knowledge_db().save_json(json_path));
        assert(fs::exists(temp_root / "re_test.json"));
        assert(!kernel.trace_ring().snapshot().empty());

        // Missing file returns STATUS_OBJECT_NAME_NOT_FOUND
        const std::string mpath = "game:\\media\\does_not_exist.bin";
        mem.write_bytes(str_addr, mpath.data(), static_cast<uint32_t>(mpath.size()));
        mem.write_be32(ansi_addr + 0, (static_cast<uint32_t>(mpath.size()) << 16) | static_cast<uint32_t>(mpath.size() + 1));
        thread.cpu.gpr[3] = oa_addr;
        thread.cpu.gpr[4] = info_addr;
        assert(kernel.handle_thunk(0, 0x00E7, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC0000034U);

        // Unimplemented ordinal triggers automatic API Discovery into KnowledgeDb
        assert(!kernel.handle_thunk(0, 0x07FF, thread, mem, yield, detail));
        const auto* unk = kernel.knowledge_db().find("xboxkrnl.exe", 0x07FF);
        assert(unk != nullptr && unk->confidence == x360::ApiConfidence::Unknown);
    }

    // 15. Regression test for KeQueryBasePriorityThread (0x0081), KeSetBasePriorityThread (0x0083), KnowledgeDb protection, and analyze_caller_flow
    {
        thread.cpu.gpr[3] = 0;
        assert(kernel.handle_thunk(0, 0x0081, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);

        thread.cpu.gpr[3] = 0;
        thread.cpu.gpr[4] = 16;
        assert(kernel.handle_thunk(0, 0x0083, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);

        thread.cpu.gpr[3] = 0;
        assert(kernel.handle_thunk(0, 0x0081, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 16);

        // KnowledgeDb must not downgrade Confirmed 0x0081 to Unknown
        kernel.knowledge_db().upsert({"xboxkrnl.exe", 0x0081, "downgrade", "", x360::ApiConfidence::Unknown, 0, 0, {}, 0, 0, ""});
        const auto* prio_entry = kernel.knowledge_db().find("xboxkrnl.exe", 0x0081);
        assert(prio_entry != nullptr && prio_entry->confidence == x360::ApiConfidence::Confirmed);
        assert(prio_entry->name == "KeQueryBasePriorityThread");

        // analyze_caller_flow detects pre-call, ret-save, ret-cmp, and ret-branch
        const uint32_t flow_base = 0x70003000U;
        mem.write_be32(flow_base + 0x00U, 0x48000011U); // bl +0x10
        mem.write_be32(flow_base + 0x10U, 0x48000021U); // target call (LR = flow_base + 0x14)
        mem.write_be32(flow_base + 0x14U, 0x7C7F1B78U); // mr r31, r3
        mem.write_be32(flow_base + 0x18U, 0x2F030010U); // cmpwi cr6, r3, 16
        mem.write_be32(flow_base + 0x1CU, 0x409A000CU); // bne cr6, +12
        const auto flow = x360::analyze_caller_flow(mem, flow_base + 0x14U);
        assert(flow.size() >= 4);
    }

    // 16. Regression test for XeCryptSha (0x0192) with NIST SHA-1 vector ("abc")
    {
        const uint32_t sha_in = 0x70003100U;
        const uint32_t sha_out = 0x70003140U;
        mem.write_bytes(sha_in, "abc", 3);
        thread.cpu.gpr[3] = sha_in;
        thread.cpu.gpr[4] = 3;
        thread.cpu.gpr[5] = 0;
        thread.cpu.gpr[6] = 0;
        thread.cpu.gpr[7] = 0;
        thread.cpu.gpr[8] = 0;
        thread.cpu.gpr[9] = sha_out;
        thread.cpu.gpr[10] = 20;
        assert(kernel.handle_thunk(0, 0x0192, thread, mem, yield, detail));
        uint8_t digest[20]{};
        assert(mem.read_bytes(sha_out, digest, 20));
        const uint8_t expected[20] = {
            0xA9, 0x99, 0x3E, 0x36, 0x47, 0x06, 0x81, 0x6A, 0xBA, 0x3E,
            0x25, 0x71, 0x78, 0x50, 0xC2, 0x6C, 0x9C, 0xD0, 0xD8, 0x9D
        };
        for (int i = 0; i < 20; ++i) {
            assert(digest[i] == expected[i]);
        }
    }

    // 17. Regression test for XeKeysConsolePrivateKeySign (0x0256)
    {
        const uint32_t cert_out = 0x70003200U;
        thread.cpu.gpr[3] = 0;
        thread.cpu.gpr[4] = cert_out;
        assert(kernel.handle_thunk(0, 0x0256, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0); // FALSE on null hash

        thread.cpu.gpr[3] = 0x70003140U;
        thread.cpu.gpr[4] = cert_out;
        assert(kernel.handle_thunk(0, 0x0256, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 1); // TRUE
        uint8_t hdr[2]{};
        assert(mem.read_bytes(cert_out, hdr, 2) && hdr[0] == 0x01 && hdr[1] == 0xA8);
    }

    // 18. Regression test for NtWriteFile (0x00FF) on LogicalDevice
    {
        const auto part0 = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\partition0", 0xC0100000U, 1U, 0x00000022U, true);
        assert(part0.nt_status == 0);
        const uint32_t wbuf = 0x70003300U;
        const uint32_t wiosb = 0x70003340U;
        mem.write_bytes(wbuf, "TEST", 4);
        thread.cpu.gpr[3] = part0.handle;
        thread.cpu.gpr[7] = wiosb;
        thread.cpu.gpr[8] = wbuf;
        thread.cpu.gpr[9] = 4;
        thread.cpu.gpr[10] = 0;
        assert(kernel.handle_thunk(0, 0x00FF, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        uint32_t written = 0;
        assert(mem.read_be32(wiosb + 4, written) && written == 4U);
        assert(kernel.vfs().close_handle(part0.handle) == 0);
    }

    // 19. Regression test for _snprintf (0x013A)
    {
        const uint32_t fmt_addr = 0x70003400U;
        const uint32_t out_addr = 0x70003440U;
        const std::string fmt = "\\Device\\Harddisk0\\Cache%u";
        mem.write_bytes(fmt_addr, fmt.c_str(), static_cast<uint32_t>(fmt.size() + 1));
        thread.cpu.gpr[3] = out_addr;
        thread.cpu.gpr[4] = 42;
        thread.cpu.gpr[5] = fmt_addr;
        thread.cpu.gpr[6] = 0;
        assert(kernel.handle_thunk(0, 0x013A, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 23);
        assert(x360::probe_guest_ascii(mem, out_addr, 42) == "\\Device\\Harddisk0\\Cache0");
    }

    // 20. Regression test for NtQueryVolumeInformationFile (0x00EF)
    {
        const auto cache0 = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\Cache0", 0x00100003U, 1U, 0x00000018U, false);
        assert(cache0.nt_status == 0);
        const uint32_t viosb = 0x70003500U;
        const uint32_t vinfo = 0x70003520U;
        thread.cpu.gpr[3] = cache0.handle;
        thread.cpu.gpr[4] = viosb;
        thread.cpu.gpr[5] = vinfo;
        thread.cpu.gpr[6] = 8;
        thread.cpu.gpr[7] = 4; // FileFsDeviceInformation
        assert(kernel.handle_thunk(0, 0x00EF, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        uint32_t dev_type = 0;
        assert(mem.read_be32(vinfo, dev_type) && dev_type == 7U);
        assert(kernel.vfs().close_handle(cache0.handle) == 0);
    }

    // 21. Regression test for Harddisk0 Disk IOCTLs (0x00070000 & 0x00074004)
    {
        const auto cache0 = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\Cache0", 0x00100003U, 1U, 0x00000018U, false);
        assert(cache0.nt_status == 0);
        const uint32_t out_buf = 0x70003600U;
        const uint32_t diosb = 0x70003640U;
        x360::DeviceIoControlRequest r1{};
        r1.file_handle = cache0.handle;
        r1.iosb_ptr = diosb;
        r1.io_control_code = 0x00070000U;
        r1.output_buffer = out_buf;
        r1.output_length = 8;
        assert(x360::XenonDeviceControl::dispatch(kernel.vfs(), mem, r1).nt_status == 0);
        uint32_t bps = 0;
        assert(mem.read_be32(out_buf + 0x04U, bps) && bps == 512U);

        x360::DeviceIoControlRequest r2{};
        r2.file_handle = cache0.handle;
        r2.iosb_ptr = diosb;
        r2.io_control_code = 0x00074004U;
        r2.output_buffer = out_buf;
        r2.output_length = 16;
        assert(x360::XenonDeviceControl::dispatch(kernel.vfs(), mem, r2).nt_status == 0);
        uint32_t plen = 0;
        assert(mem.read_be32(out_buf + 0x0CU, plen) && plen == 0x20000000U);
        assert(kernel.vfs().close_handle(cache0.handle) == 0);
    }

    // 22. Regression test for IoDismountVolumeByFileHandle (0x003C)
    {
        thread.cpu.gpr[3] = 0xDEADU;
        assert(kernel.handle_thunk(0, 0x003C, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0xC0000008U);
        const auto cache0 = kernel.vfs().open_or_create(
            "\\Device\\Harddisk0\\Cache0", 0x00100003U, 1U, 0x00000018U, false);
        assert(cache0.nt_status == 0);
        thread.cpu.gpr[3] = cache0.handle;
        assert(kernel.handle_thunk(0, 0x003C, thread, mem, yield, detail));
        assert(thread.cpu.gpr[3] == 0);
        assert(kernel.vfs().close_handle(cache0.handle) == 0);
    }

    // 23. Opcode 30 (MD-form) 64-bit rotate and bitmask decoding tests
    {
        x360::GuestMemory test_mem;
        x360::XenonKernel test_kernel;
        test_mem.allocate_range(0x82000000U, 0x10000U);
        test_kernel.init_main_thread(test_mem, 0x82000000U, 0x10000U);
        auto& t = test_kernel.threads()[0];

        // 23a. rldicl r9, r10, 0, 1 (0x79490020)
        // Expected: mask from bit 1 to 63 (0x7FFFFFFFFFFFFFFF), clears MSB
        test_mem.write_be32(0x82000000U, 0x79490020U);
        test_mem.write_be32(0x82000004U, 0x4E800020U); // blr
        t.cpu.pc = 0x82000000U;
        t.cpu.gpr[10] = 0x8000000000000005ULL;
        t.cpu.gpr[9] = 0;
        auto res = x360::run_xenon_scheduler(test_kernel, test_mem, 1);
        assert(t.cpu.gpr[9] == 5ULL);

        // 23b. rldicr r9, r10, 0, 0
        // Expected: mask from bit 0 to 0 (0x8000000000000000)
        // insn: op=30, rd=10, ra=9, sh=0, me=0, sub3=1 -> 0x79490004
        test_mem.write_be32(0x82000008U, 0x79490004U);
        t.cpu.pc = 0x82000008U;
        t.cpu.gpr[10] = 0x8000000000000005ULL;
        t.cpu.gpr[9] = 0;
        res = x360::run_xenon_scheduler(test_kernel, test_mem, 1);
        assert(t.cpu.gpr[9] == 0x8000000000000000ULL);

        // 23c. Automatic fault investigation on invalid memory read
        // Trigger lbzx r23, r10, r11 at unmapped address 0x99990000
        test_mem.write_be32(0x82000010U, 0x7EEA58AEU); // lbzx r23, r10, r11
        t.cpu.pc = 0x82000010U;
        t.cpu.gpr[10] = 0x99990000ULL;
        t.cpu.gpr[11] = 0;
        res = x360::run_xenon_scheduler(test_kernel, test_mem, 1);
        assert(res.stop_reason == x360::CpuStopReason::UnmappedMemory);
        assert(res.fault_addr == 0x99990000U);
        assert(std::filesystem::exists("re_lab_fault_investigation.log"));
    }

    fs::remove_all(temp_root);
    fs::remove(outside_file);
    std::printf("All VFS unit and integration tests passed!\n");
    return 0;
}
