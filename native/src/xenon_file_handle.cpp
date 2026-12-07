#include "xenon_file_handle.hpp"

namespace x360 {

void XenonFileHandleTable::clear() {
    handles_.clear();
    next_handle_ = 0x1000U;
}

uint32_t XenonFileHandleTable::open_file(const std::string& virtual_path,
                                         const std::filesystem::path& host_path,
                                         uint32_t desired_access,
                                         bool is_directory,
                                         uint64_t file_size,
                                         std::ifstream&& stream,
                                         VfsObjectKind object_kind,
                                         bool synchronous_io) {
    const uint32_t h = next_handle_++;
    auto entry = std::make_unique<XenonFileHandle>();
    entry->handle = h;
    entry->virtual_path = virtual_path;
    entry->host_path = host_path;
    entry->desired_access = desired_access;
    entry->object_kind = object_kind;
    entry->synchronous_io = synchronous_io;
    entry->is_directory = is_directory;
    entry->file_size = file_size;
    entry->position = 0;
    entry->stream = std::move(stream);
    handles_.emplace(h, std::move(entry));
    return h;
}

XenonFileHandle* XenonFileHandleTable::get(uint32_t handle) {
    auto it = handles_.find(handle);
    return (it != handles_.end()) ? it->second.get() : nullptr;
}

bool XenonFileHandleTable::close(uint32_t handle) {
    return handles_.erase(handle) > 0;
}

} // namespace x360
