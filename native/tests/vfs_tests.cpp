#include "guest_memory.hpp"
#include "xenon_kernel.hpp"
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
    assert(!vfs.resolver().resolve(std::string("game:\\media\x01bad")).has_value());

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
    thread.cpu.gpr[3] = dir_handle;
    assert(kernel.handle_thunk(0, 0x00CF, thread, mem, yield, detail));

    fs::remove_all(temp_root);
    fs::remove(outside_file);
    std::printf("All VFS unit and integration tests passed!\n");
    return 0;
}
