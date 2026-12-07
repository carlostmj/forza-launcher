#pragma once

#include "xenon_file_handle.hpp"
#include "xenon_path_resolver.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace x360 {

enum class VfsLogLevel : uint32_t {
    ErrorsOnly = 0,
    Calls = 1,
    Verbose = 2
};

struct VfsOpenResult {
    uint32_t nt_status = 0;
    uint32_t handle = 0;
    uint32_t info = 0; // FILE_OPENED = 1, etc.
};

struct VfsReadResult {
    uint32_t nt_status = 0;
    uint32_t bytes_read = 0;
};

struct VfsFileInfo {
    uint64_t file_size = 0;
    uint64_t allocation_size = 0;
    uint64_t current_position = 0;
    uint32_t attributes = 0; // FILE_ATTRIBUTE_NORMAL = 0x80, DIRECTORY = 0x10
    bool is_directory = false;
};

struct VfsDirEntry {
    std::string name;
    bool is_directory = false;
    uint64_t size = 0;
};

class XenonVfs {
public:
    XenonVfs();

    void set_log_level(VfsLogLevel level) noexcept { log_level_ = level; }
    VfsLogLevel log_level() const noexcept { return log_level_; }

    void reset();
    bool register_device(const std::string& device_prefix, const std::filesystem::path& host_dir);
    bool register_writable_device(const std::string& device_prefix, const std::filesystem::path& host_dir);
    bool is_writable_path(const std::string& virtual_path) const;
    bool register_logical_device(const std::string& device_path);
    bool is_logical_device_path(const std::string& virtual_path) const;

    VfsOpenResult open_or_create(const std::string& virtual_path,
                                 uint32_t desired_access,
                                 uint32_t create_disposition,
                                 uint32_t create_options,
                                 bool is_create_call,
                                 uint32_t thread_id = 0);

    VfsReadResult read_file(uint32_t handle,
                            uint64_t* opt_offset,
                            uint32_t length,
                            std::vector<uint8_t>& out_data,
                            uint32_t thread_id = 0);

    VfsReadResult write_file(uint32_t handle,
                             uint64_t* opt_offset,
                             const uint8_t* data,
                             uint32_t length,
                             uint32_t thread_id = 0);

    uint32_t query_information(uint32_t handle, VfsFileInfo& out_info, uint32_t thread_id = 0);
    uint32_t set_information(uint32_t handle,
                             uint32_t info_class,
                             const uint8_t* info_data,
                             uint32_t length,
                             uint32_t thread_id = 0);
    uint32_t query_full_attributes(const std::string& virtual_path, VfsFileInfo& out_info, uint32_t thread_id = 0);
    uint32_t close_handle(uint32_t handle, uint32_t thread_id = 0);

    bool is_valid_handle(uint32_t handle);
    std::string get_handle_virtual_path(uint32_t handle);
    uint64_t get_handle_position(uint32_t handle);
    bool is_synchronous_handle(uint32_t handle);
    bool list_directory(uint32_t handle, std::vector<VfsDirEntry>& out);
    const XenonPathResolver& resolver() const noexcept { return resolver_; }

private:
    XenonPathResolver resolver_;
    XenonFileHandleTable handles_;
    std::vector<std::string> logical_devices_;
    std::vector<std::string> writable_devices_;
    VfsLogLevel log_level_ = VfsLogLevel::Calls;
};

} // namespace x360
