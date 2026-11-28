#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>

namespace x360 {

struct XenonFileHandle {
    uint32_t handle = 0;
    std::string virtual_path;
    std::filesystem::path host_path;
    uint32_t desired_access = 0;
    bool is_directory = false;
    uint64_t file_size = 0;
    uint64_t position = 0;
    std::ifstream stream;
};

class XenonFileHandleTable {
public:
    void clear();

    /// Opens an existing file or directory and allocates a unique virtual handle (>= 0x1000).
    uint32_t open_file(const std::string& virtual_path,
                       const std::filesystem::path& host_path,
                       uint32_t desired_access,
                       bool is_directory,
                       uint64_t file_size,
                       std::ifstream&& stream);

    XenonFileHandle* get(uint32_t handle);
    bool close(uint32_t handle);
    size_t open_count() const noexcept { return handles_.size(); }

private:
    uint32_t next_handle_ = 0x1000U;
    std::unordered_map<uint32_t, std::unique_ptr<XenonFileHandle>> handles_;
};

} // namespace x360
