#include "xenon_vfs.hpp"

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

} // namespace

void XenonVfs::reset() {
    handles_.clear();
}

bool XenonVfs::register_device(const std::string& device_prefix, const std::filesystem::path& host_dir) {
    return resolver_.register_device(device_prefix, host_dir);
}

VfsOpenResult XenonVfs::open_or_create(const std::string& virtual_path,
                                       uint32_t desired_access,
                                       uint32_t create_disposition,
                                       uint32_t create_options,
                                       bool is_create_call) {
    const char* api_name = is_create_call ? "NtCreateFile" : "NtOpenFile";

    auto resolved = resolver_.resolve(virtual_path);
    if (!resolved) {
        std::fprintf(stderr, "[VFS] %s invalid/blocked path='%s' status=0x%08X\n",
                     api_name, virtual_path.c_str(), kStatusObjectPathNotFound);
        return {kStatusObjectPathNotFound, 0, 0};
    }

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] Path resolved: '%s' -> '%s'\n",
                     virtual_path.c_str(), resolved->host_path.string().c_str());
    }

    // Write/create operations are not allowed unless proven necessary
    if (is_create_call && create_disposition != kFileOpenDisp && create_disposition != kFileOpenIfDisp) {
        std::fprintf(stderr, "[VFS] %s denied write/create disposition=%u path='%s' status=0x%08X\n",
                     api_name, create_disposition, virtual_path.c_str(), kStatusAccessDenied);
        return {kStatusAccessDenied, 0, 0};
    }

    std::error_code ec;
    if (!std::filesystem::exists(resolved->host_path, ec)) {
        if (log_level_ >= VfsLogLevel::Calls) {
            std::fprintf(stderr, "[VFS] %s path='%s' host='%s' status=0x%08X (NOT_FOUND)\n",
                         api_name, virtual_path.c_str(), resolved->host_path.string().c_str(), kStatusObjectNameNotFound);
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

    const uint32_t handle = handles_.open_file(
        virtual_path, resolved->host_path, desired_access, is_dir, fsize, std::move(stream));

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] %s path='%s' host='%s' handle=0x%X size=%llu status=0x%08X\n",
                     api_name, virtual_path.c_str(), resolved->host_path.string().c_str(),
                     handle, static_cast<unsigned long long>(fsize), kStatusSuccess);
    }

    return {kStatusSuccess, handle, kFileOpen};
}

VfsReadResult XenonVfs::read_file(uint32_t handle,
                                  uint64_t* opt_offset,
                                  uint32_t length,
                                  std::vector<uint8_t>& out_data) {
    out_data.clear();
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] NtReadFile invalid handle=0x%X status=0x%08X\n", handle, kStatusInvalidHandle);
        return {kStatusInvalidHandle, 0};
    }
    if (fh->is_directory) {
        return {kStatusInvalidParameter, 0};
    }

    const uint64_t read_offset = opt_offset ? *opt_offset : fh->position;
    if (read_offset >= fh->file_size) {
        if (log_level_ >= VfsLogLevel::Verbose) {
            std::fprintf(stderr, "[VFS] NtReadFile handle=0x%X off=%llu req=%u read=0 status=0x%08X (EOF)\n",
                         handle, static_cast<unsigned long long>(read_offset), length, kStatusEndOfFile);
        }
        return {kStatusEndOfFile, 0};
    }

    const uint64_t available = fh->file_size - read_offset;
    const uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(length, available));
    if (to_read == 0) {
        return {kStatusSuccess, 0};
    }

    out_data.resize(to_read);
    fh->stream.clear();
    fh->stream.seekg(static_cast<std::streamoff>(read_offset), std::ios::beg);
    fh->stream.read(reinterpret_cast<char*>(out_data.data()), static_cast<std::streamsize>(to_read));
    const auto actual = static_cast<uint32_t>(fh->stream.gcount());
    out_data.resize(actual);

    fh->position = read_offset + actual;

    if (log_level_ >= VfsLogLevel::Verbose) {
        std::fprintf(stderr, "[VFS] NtReadFile handle=0x%X off=%llu req=%u read=%u status=0x%08X\n",
                     handle, static_cast<unsigned long long>(read_offset), length, actual, kStatusSuccess);
    }

    return {kStatusSuccess, actual};
}

uint32_t XenonVfs::query_information(uint32_t handle, VfsFileInfo& out_info) {
    XenonFileHandle* fh = handles_.get(handle);
    if (!fh) {
        std::fprintf(stderr, "[VFS] NtQueryInformationFile invalid handle=0x%X status=0x%08X\n",
                     handle, kStatusInvalidHandle);
        return kStatusInvalidHandle;
    }

    out_info.file_size = fh->file_size;
    out_info.allocation_size = (fh->file_size + 0xFFFULL) & ~0xFFFULL;
    out_info.current_position = fh->position;
    out_info.is_directory = fh->is_directory;
    out_info.attributes = fh->is_directory ? 0x10U : 0x80U; // DIRECTORY vs NORMAL

    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] NtQueryInformationFile handle=0x%X size=%llu dir=%d status=0x%08X\n",
                     handle, static_cast<unsigned long long>(out_info.file_size),
                     fh->is_directory ? 1 : 0, kStatusSuccess);
    }
    return kStatusSuccess;
}

uint32_t XenonVfs::close_handle(uint32_t handle) {
    if (!handles_.close(handle)) {
        std::fprintf(stderr, "[VFS] NtClose invalid handle=0x%X status=0x%08X\n", handle, kStatusInvalidHandle);
        return kStatusInvalidHandle;
    }
    if (log_level_ >= VfsLogLevel::Calls) {
        std::fprintf(stderr, "[VFS] NtClose handle=0x%X status=0x%08X\n", handle, kStatusSuccess);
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

} // namespace x360
