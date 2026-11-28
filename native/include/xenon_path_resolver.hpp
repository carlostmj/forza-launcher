#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace x360 {

struct VfsMount {
    std::string prefix_lower;        // Normalized lowercase prefix, e.g. "game:\\" or "\\device\\cdrom0\\"
    std::filesystem::path host_root; // Canonicalized host root directory
};

struct ResolvedVfsPath {
    std::string device_prefix;
    std::filesystem::path host_path;
};

class XenonPathResolver {
public:
    bool register_device(const std::string& device_prefix, const std::filesystem::path& host_dir);
    void clear_devices();

    /// Resolves a virtual Xbox 360 path (e.g. "game:\\media\\foo.bin" or "\\Device\\Cdrom0\\default.xex").
    /// Rejects path traversal ("..") escaping the authorized device root.
    std::optional<ResolvedVfsPath> resolve(const std::string& virtual_path) const;

    const std::vector<VfsMount>& mounts() const noexcept { return mounts_; }

private:
    static std::string normalize_prefix(const std::string& prefix);
    static bool is_within_root(const std::filesystem::path& candidate, const std::filesystem::path& root);

    std::vector<VfsMount> mounts_;
};

} // namespace x360
