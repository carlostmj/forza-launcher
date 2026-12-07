#include "xenon_vfs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace x360 {
namespace {

constexpr uint32_t kStatusSuccess              = 0x00000000U;
constexpr uint32_t kStatusInvalidHandle        = 0xC0000008U;
constexpr uint32_t kStatusInvalidParameter     = 0xC000000DU;
constexpr uint32_t kStatusEndOfFile            = 0xC0000011U;
constexpr uint32_t kStatusAccessDenied         = 0xC0000022U;
constexpr uint32_t kStatusObjectNameNotFound   = 0xC0000034U;
constexpr uint32_t kStatusObjectPathNotFound   = 0xC000003AU;
constexpr uint32_t kStatusFileIsADirectory     = 0xC00000BAU;
constexpr uint32_t kStatusNotADirectory        = 0xC0000103U;

constexpr uint32_t kFileOpen                   = 1U;
constexpr uint32_t kFileDirectoryFile          = 0x00000001U;
constexpr uint32_t kFileNonDirectoryFile       = 0x00000040U;

// CreateDisposition values
constexpr uint32_t kFileOpenDisp               = 1U;
constexpr uint32_t kFileOpenIfDisp             = 3U;

std::string normalize_logical_device(const std::string& path) {
    std::string s = path;
    std::replace(s.begin(), s.end(), '/', '\\');
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (s.size() > 1 && s.back() == '\\') {
        s.pop_back();
    }
    return s;
}

const char* object_kind_name(VfsObjectKind kind) {
    switch (kind) {
    case VfsObjectKind::File:          return "File";
    case VfsObjectKind::Directory:     return "Directory";
    case VfsObjectKind::LogicalDevice: return "LogicalDevice";
    }
    return "Unknown";
}

} // namespace

XenonVfs::XenonVfs() {
    // Raw partition / cache logical devices (not backed by a host subdirectory)
    register_logical_device("\\Device\\Harddisk0\\partition0");
    register_logical_device("\\Device\\Harddisk0\\Cache0");
    register_logical_device("\\Device\\Harddisk0\\Cache1");
    // The Cache0 DOS alias can be opened before the title creates its symbolic link.
    // Treat it as the same logical device from startup so concurrent initialization does not
    // turn an early cache probe into STATUS_OBJECT_PATH_NOT_FOUND.
    register_logical_device("cache:\\");
}

void XenonVfs::reset() {
    handles_.clear();
    writable_devices_.clear();
}

bool XenonVfs::register_device(const std::string& device_prefix, const std::filesystem::path& host_dir) {
    return resolver_.register_device(device_prefix, host_dir);
}

bool XenonVfs::register_writable_device(const std::string& device_prefix, const std::filesystem::path& host_dir) {
    std::error_code ec;
    std::filesystem::create_directories(host_dir, ec);
    if (!resolver_.register_device(device_prefix, host_dir)) return false;
    std::string norm = normalize_logical_device(device_prefix);
    if (!norm.empty()) writable_devices_.push_back(norm);
    return true;
}

bool XenonVfs::is_writable_path(const std::string& virtual_path) const {
    const std::string norm = normalize_logical_device(virtual_path);
    for (const auto& dev : writable_devices_) {
        if (norm.size() >= dev.size() && norm.compare(0, dev.size(), dev) == 0) {
            return true;
        }
    }
    return false;
}

bool XenonVfs::register_logical_device(const std::string& device_path) {
    const std::string norm = normalize_logical_device(device_path);
    if (norm.empty()) {
        return false;
    }
    for (const auto& existing : logical_devices_) {
        if (existing == norm) {
            return true;
        }
    }
    logical_devices_.push_back(norm);
    return true;
}

bool XenonVfs::is_logical_device_path(const std::string& virtual_path) const {
    const std::string norm = normalize_logical_device(virtual_path);
    for (const auto& dev : logical_devices_) {
        if (norm == dev) {
            return true;
        }
    }
    return false;
}

VfsOpenResult XenonVfs::open_or_create(const std::string& virtual_path,
                                       uint32_t desired_access,
                                       uint32_t create_disposition,
                                       uint32_t create_options,
                                       bool is_create_call,
                                       uint32_t thread_id) {
    const char* api_name = is_create_call ? "NtCreateFile" : "NtOpenFile";

    // Handle registered logical devices (e.g. \Device\Harddisk0\partition0, \Device\Harddisk0\Cache0)
    if (is_logical_device_path(virtual_path)) {
        if (is_create_call && create_disposition != kFileOpenDisp && create_disposition != kFileOpenIfDisp) {
            std::fprintf(stderr, "[VFS] T%u %s logical device denied disposition=%u path='%s' status=0x%08X\n",
                         thread_id, api_name, create_disposition, virtual_path.c_str(), kStatusAccessDenied);
            return {kStatusAccessDenied, 0, 0};
        }
        const bool has_trailing_slash = !virtual_path.empty() &&
                                        (virtual_path.back() == '\\' || virtual_path.back() == '/');
        if ((create_options & kFileDirectoryFile) && !has_trailing_slash) {
            std::fprintf(stderr, "[VFS] T%u %s logical device not a directory path='%s' opts=0x%08X status=0x%08X\n",
                         thread_id, api_name, virtual_path.c_str(), create_options, kStatusNotADirectory);
            return {kStatusNotADirectory, 0, 0};
        }
        const bool open_as_dir = has_trailing_slash && ((create_options & kFileDirectoryFile) != 0);
        const uint32_t handle = handles_.open_file(
            virtual_path, {}, desired_access, open_as_dir, 0, std::ifstream{}, VfsObjectKind::LogicalDevice,
            (create_options & 0x30U) != 0);
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u %s type=LogicalDevice path='%s' dir=%d access=0x%08X opts=0x%08X handle=0x%X status=0x%08X\n",
                         thread_id, api_name, virtual_path.c_str(), open_as_dir ? 1 : 0, desired_access, create_options, handle, kStatusSuccess);
        }
        return {kStatusSuccess, handle, kFileOpen};
    }

    auto resolved = resolver_.resolve(virtual_path);
    if (!resolved) {
        std::fprintf(stderr, "[VFS] T%u %s invalid/blocked path='%s' access=0x%08X opts=0x%08X status=0x%08X\n",
                     thread_id, api_name, virtual_path.c_str(), desired_access, create_options, kStatusObjectPathNotFound);
        return {kStatusObjectPathNotFound, 0, 0};
    }

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u Path resolved: '%s' -> '%s'\n",
                     thread_id, virtual_path.c_str(), resolved->host_path.string().c_str());
    }

    const bool writable = is_writable_path(virtual_path);
    // Write/create operations are not allowed unless proven necessary (or on writable save devices)
    if (!writable && is_create_call && create_disposition != kFileOpenDisp && create_disposition != kFileOpenIfDisp) {
        std::fprintf(stderr, "[VFS] T%u %s denied write/create disposition=%u path='%s' status=0x%08X\n",
                     thread_id, api_name, create_disposition, virtual_path.c_str(), kStatusAccessDenied);
        return {kStatusAccessDenied, 0, 0};
    }

    std::error_code ec;
    uint32_t open_action = kFileOpen;
    if (writable && is_create_call) {
        const bool exists_now = std::filesystem::exists(resolved->host_path, ec);
        if (!exists_now && (create_disposition == 2U || create_disposition == 3U || create_disposition == 5U)) {
            if (create_options & kFileDirectoryFile) {
                std::filesystem::create_directories(resolved->host_path, ec);
            } else {
                std::filesystem::create_directories(resolved->host_path.parent_path(), ec);
                std::ofstream create_f(resolved->host_path, std::ios::binary);
            }
            open_action = 2U; // FILE_CREATED
        } else if (exists_now && (create_disposition == 4U || create_disposition == 5U) &&
                   !std::filesystem::is_directory(resolved->host_path, ec)) {
            std::ofstream trunc_f(resolved->host_path, std::ios::binary | std::ios::trunc);
            open_action = 3U; // FILE_OVERWRITTEN
        }
    }
    if (!std::filesystem::exists(resolved->host_path, ec)) {
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u %s path='%s' host='%s' access=0x%08X opts=0x%08X status=0x%08X (NOT_FOUND)\n",
                         thread_id, api_name, virtual_path.c_str(), resolved->host_path.string().c_str(),
                         desired_access, create_options, kStatusObjectNameNotFound);
        }
        return {kStatusObjectNameNotFound, 0, 0};
    }

    const bool is_dir = std::filesystem::is_directory(resolved->host_path, ec);
    if ((create_options & kFileDirectoryFile) && !is_dir) {
        return {kStatusNotADirectory, 0, 0};
    }
    if ((create_options & kFileNonDirectoryFile) && is_dir) {
        return {kStatusFileIsADirectory, 0, 0};
    }

    uint64_t fsize = 0;
    std::ifstream stream;
    if (!is_dir) {
        fsize = std::filesystem::file_size(resolved->host_path, ec);
        if (ec) {
            return {kStatusAccessDenied, 0, 0};
        }
        stream.open(resolved->host_path, std::ios::binary);
        if (!stream.is_open()) {
            return {kStatusAccessDenied, 0, 0};
        }
    }

    const VfsObjectKind kind = is_dir ? VfsObjectKind::Directory : VfsObjectKind::File;
    const uint32_t handle = handles_.open_file(
        virtual_path, resolved->host_path, desired_access, is_dir, fsize, std::move(stream), kind,
        (create_options & 0x30U) != 0);
    if (writable) {
        if (XenonFileHandle* fh = handles_.get(handle)) fh->writable = true;
    }

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u %s type=%s path='%s' host='%s' access=0x%08X opts=0x%08X handle=0x%X size=%llu status=0x%08X\n",
                     thread_id, api_name, object_kind_name(kind), virtual_path.c_str(),
                     resolved->host_path.string().c_str(), desired_access, create_options,
                     handle, static_cast<unsigned long long>(fsize), kStatusSuccess);
    }

    return {kStatusSuccess, handle, open_action};
}

VfsReadResult XenonVfs::read_file(uint32_t handle,
                                  uint64_t* opt_offset,
                                  uint32_t length,
                                  std::vector<uint8_t>& out_data,
                                  uint32_t thread_id) {
    out_data.clear();
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] T%u NtReadFile invalid handle=0x%X status=0x%08X\n",
                     thread_id, handle, kStatusInvalidHandle);
        return {kStatusInvalidHandle, 0};
    }
    if (fh->object_kind == VfsObjectKind::LogicalDevice) {
        // Logical raw device (e.g. \Device\Harddisk0\partition0): behave as NullDevice (zero-filled read)
        // so raw partition probes do not trigger Dirty Disc I/O errors.
        const uint64_t read_offset = opt_offset ? *opt_offset : fh->position;
        out_data.assign(length, 0);
        fh->position = read_offset + length;
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtReadFile type=LogicalDevice handle=0x%X path='%s' off=%llu req=%u read=%u status=0x%08X\n",
                         thread_id, handle, fh->virtual_path.c_str(),
                         static_cast<unsigned long long>(read_offset), length, length, kStatusSuccess);
        }
        return {kStatusSuccess, length};
    }
    if (fh->is_directory) {
        return {kStatusInvalidParameter, 0};
    }

    const uint64_t read_offset = opt_offset ? *opt_offset : fh->position;
    if (read_offset >= fh->file_size) {
        if (log_level_ >= VfsLogLevel::Verbose) {
            std::fprintf(stderr, "[VFS] T%u NtReadFile handle=0x%X off=%llu req=%u read=0 status=0x%08X (EOF)\n",
                         thread_id, handle, static_cast<unsigned long long>(read_offset), length, kStatusEndOfFile);
        }
        return {kStatusEndOfFile, 0};
    }

    const uint64_t available = fh->file_size - read_offset;
    const uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(length, available));
    if (to_read == 0) {
        return {kStatusSuccess, 0};
    }

    out_data.resize(to_read);
    if (fh->wstream.is_open()) {
        fh->wstream.flush();
        fh->wstream.close();
    }
    if (!fh->stream.is_open() && !fh->host_path.empty()) {
        fh->stream.open(fh->host_path, std::ios::binary);
    }
    fh->stream.clear();
    fh->stream.seekg(static_cast<std::streamoff>(read_offset), std::ios::beg);
    fh->stream.read(reinterpret_cast<char*>(out_data.data()), static_cast<std::streamsize>(to_read));
    const auto actual = static_cast<uint32_t>(fh->stream.gcount());
    out_data.resize(actual);

    fh->position = read_offset + actual;

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u NtReadFile handle=0x%X path='%s' off=%llu req=%u read=%u status=0x%08X\n",
                     thread_id, handle, fh->virtual_path.c_str(),
                     static_cast<unsigned long long>(read_offset), length, actual, kStatusSuccess);
    }

    return {kStatusSuccess, actual};
}

VfsReadResult XenonVfs::write_file(uint32_t handle,
                                   uint64_t* opt_offset,
                                   const uint8_t* data,
                                   uint32_t length,
                                   uint32_t thread_id) {
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] T%u NtWriteFile invalid handle=0x%X status=0x%08X\n",
                     thread_id, handle, kStatusInvalidHandle);
        return {kStatusInvalidHandle, 0};
    }
    if (fh->is_directory) {
        return {kStatusInvalidParameter, 0};
    }
    if (fh->object_kind == VfsObjectKind::LogicalDevice) {
        const uint64_t write_offset = opt_offset ? *opt_offset : fh->position;
        fh->position = write_offset + length;
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtWriteFile type=LogicalDevice handle=0x%X path='%s' off=%llu req=%u written=%u status=0x%08X\n",
                         thread_id, handle, fh->virtual_path.c_str(),
                         static_cast<unsigned long long>(write_offset), length, length, kStatusSuccess);
        }
        return {kStatusSuccess, length};
    }
    if (fh->writable) {
        const uint64_t write_offset = opt_offset ? *opt_offset : fh->position;
        if (fh->stream.is_open()) fh->stream.close();
        if (!fh->wstream.is_open()) {
            fh->wstream.open(fh->host_path, std::ios::in | std::ios::out | std::ios::binary);
            if (!fh->wstream.is_open()) fh->wstream.open(fh->host_path, std::ios::out | std::ios::binary);
        }
        if (fh->wstream.is_open()) {
            fh->wstream.clear();
            fh->wstream.seekp(static_cast<std::streamoff>(write_offset));
            if (length > 0U && data) {
                fh->wstream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(length));
            }
        }
        fh->file_size = std::max(fh->file_size, write_offset + length);
        fh->position = write_offset + length;
        return {kStatusSuccess, length};
    }
    (void)data;
    std::fprintf(stderr, "[VFS] T%u NtWriteFile denied on read-only file handle=0x%X path='%s' status=0x%08X\n",
                 thread_id, handle, fh->virtual_path.c_str(), kStatusAccessDenied);
    return {kStatusAccessDenied, 0};
}

uint32_t XenonVfs::query_information(uint32_t handle, VfsFileInfo& out_info, uint32_t thread_id) {
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] T%u NtQueryInformationFile invalid handle=0x%X status=0x%08X\n",
                     thread_id, handle, kStatusInvalidHandle);
        return kStatusInvalidHandle;
    }

    out_info.file_size = fh->file_size;
    out_info.allocation_size = (fh->file_size + 0xFFFULL) & ~0xFFFULL;
    out_info.current_position = fh->position;
    out_info.is_directory = fh->is_directory;
    out_info.attributes = fh->is_directory ? 0x10U : 0x80U; // DIRECTORY vs NORMAL

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u NtQueryInformationFile handle=0x%X type=%s size=%llu dir=%d status=0x%08X\n",
                     thread_id, handle, object_kind_name(fh->object_kind),
                     static_cast<unsigned long long>(out_info.file_size),
                     fh->is_directory ? 1 : 0, kStatusSuccess);
    }
    return kStatusSuccess;
}

uint32_t XenonVfs::set_information(uint32_t handle,
                                   uint32_t info_class,
                                   const uint8_t* info_data,
                                   uint32_t length,
                                   uint32_t thread_id) {
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] T%u NtSetInformationFile invalid handle=0x%X status=0x%08X\n",
                     thread_id, handle, kStatusInvalidHandle);
        return kStatusInvalidHandle;
    }

    if (info_class == 14) { // FilePositionInformation
        if (length < 8) return 0xC0000004U; // STATUS_INFO_LENGTH_MISMATCH
        uint32_t hi = (static_cast<uint32_t>(info_data[0]) << 24) |
                      (static_cast<uint32_t>(info_data[1]) << 16) |
                      (static_cast<uint32_t>(info_data[2]) << 8) |
                       static_cast<uint32_t>(info_data[3]);
        uint32_t lo = (static_cast<uint32_t>(info_data[4]) << 24) |
                      (static_cast<uint32_t>(info_data[5]) << 16) |
                      (static_cast<uint32_t>(info_data[6]) << 8) |
                       static_cast<uint32_t>(info_data[7]);
        uint64_t pos = (static_cast<uint64_t>(hi) << 32) | lo;
        fh->position = pos;
        if (fh->stream.is_open()) {
            fh->stream.clear();
            fh->stream.seekg(static_cast<std::streamoff>(pos));
        }
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtSetInformationFile handle=0x%X class=14 pos=%llu status=0x00000000\n",
                         thread_id, handle, static_cast<unsigned long long>(pos));
        }
        return kStatusSuccess;
    }
    if (info_class == 20) { // FileEndOfFileInformation
        if (length < 8) return 0xC0000004U;
        uint32_t hi = (static_cast<uint32_t>(info_data[0]) << 24) |
                      (static_cast<uint32_t>(info_data[1]) << 16) |
                      (static_cast<uint32_t>(info_data[2]) << 8) |
                       static_cast<uint32_t>(info_data[3]);
        uint32_t lo = (static_cast<uint32_t>(info_data[4]) << 24) |
                      (static_cast<uint32_t>(info_data[5]) << 16) |
                      (static_cast<uint32_t>(info_data[6]) << 8) |
                       static_cast<uint32_t>(info_data[7]);
        uint64_t eof = (static_cast<uint64_t>(hi) << 32) | lo;
        if (fh->writable && !fh->is_directory) {
            if (fh->wstream.is_open()) { fh->wstream.flush(); fh->wstream.close(); }
            if (fh->stream.is_open()) fh->stream.close();
            std::error_code ec;
            std::filesystem::resize_file(fh->host_path, eof, ec);
            fh->stream.open(fh->host_path, std::ios::binary);
        }
        fh->file_size = eof;
        return kStatusSuccess;
    }
    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u NtSetInformationFile handle=0x%X class=%u len=%u status=0x00000000 (ignored)\n",
                     thread_id, handle, info_class, length);
    }
    return kStatusSuccess;
}

uint32_t XenonVfs::query_full_attributes(const std::string& virtual_path, VfsFileInfo& out_info, uint32_t thread_id) {
    out_info = {};
    if (is_logical_device_path(virtual_path)) {
        out_info.attributes = 0x80U;
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtQueryFullAttributesFile type=LogicalDevice path='%s' status=0x%08X\n",
                         thread_id, virtual_path.c_str(), kStatusSuccess);
        }
        return kStatusSuccess;
    }

    auto resolved = resolver_.resolve(virtual_path);
    if (!resolved) {
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtQueryFullAttributesFile invalid/blocked path='%s' status=0x%08X\n",
                         thread_id, virtual_path.c_str(), kStatusObjectPathNotFound);
        }
        return kStatusObjectPathNotFound;
    }

    std::error_code ec;
    if (!std::filesystem::exists(resolved->host_path, ec)) {
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] T%u NtQueryFullAttributesFile path='%s' host='%s' status=0x%08X (NOT_FOUND)\n",
                         thread_id, virtual_path.c_str(), resolved->host_path.string().c_str(), kStatusObjectNameNotFound);
        }
        return kStatusObjectNameNotFound;
    }

    const bool is_dir = std::filesystem::is_directory(resolved->host_path, ec);
    uint64_t fsize = 0;
    if (!is_dir) {
        fsize = std::filesystem::file_size(resolved->host_path, ec);
        if (ec) {
            return kStatusAccessDenied;
        }
    }

    out_info.file_size = fsize;
    out_info.allocation_size = (fsize + 0xFFFULL) & ~0xFFFULL;
    out_info.is_directory = is_dir;
    out_info.attributes = is_dir ? 0x10U : 0x80U;

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u NtQueryFullAttributesFile type=%s path='%s' host='%s' size=%llu status=0x%08X\n",
                     thread_id, is_dir ? "Directory" : "File", virtual_path.c_str(),
                     resolved->host_path.string().c_str(), static_cast<unsigned long long>(fsize), kStatusSuccess);
    }
    return kStatusSuccess;
}

uint32_t XenonVfs::close_handle(uint32_t handle, uint32_t thread_id) {
    if (!handles_.close(handle)) {
        std::fprintf(stderr, "[VFS] T%u NtClose invalid handle=0x%X status=0x%08X\n",
                     thread_id, handle, kStatusInvalidHandle);
        return kStatusInvalidHandle;
    }
    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] T%u NtClose handle=0x%X status=0x%08X\n", thread_id, handle, kStatusSuccess);
    }
    return kStatusSuccess;
}

bool XenonVfs::is_valid_handle(uint32_t handle) {
    return handles_.get(handle) != nullptr;
}

std::string XenonVfs::get_handle_virtual_path(uint32_t handle) {
    XenonFileHandle* fh = handles_.get(handle);
    return fh ? fh->virtual_path : std::string();
}

uint64_t XenonVfs::get_handle_position(uint32_t handle) {
    XenonFileHandle* fh = handles_.get(handle);
    return fh ? fh->position : UINT64_MAX;
}

bool XenonVfs::is_synchronous_handle(uint32_t handle) {
    XenonFileHandle* fh = handles_.get(handle);
    return fh && fh->synchronous_io;
}

bool XenonVfs::list_directory(uint32_t handle, std::vector<VfsDirEntry>& out) {
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh || !fh->is_directory) return false;
    out.clear();
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator(fh->host_path, ec)) {
        VfsDirEntry e;
        e.name = de.path().filename().string();
        std::error_code ec2;
        e.is_directory = de.is_directory(ec2);
        e.size = e.is_directory ? 0 : static_cast<uint64_t>(de.file_size(ec2));
        out.push_back(std::move(e));
    }
    return true;
}

} // namespace x360
