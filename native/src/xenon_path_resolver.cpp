#include "xenon_path_resolver.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace x360 {
namespace {

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string normalize_slashes(std::string s) {
    std::replace(s.begin(), s.end(), '/', '\\');
    return s;
}

} // namespace

std::string XenonPathResolver::normalize_prefix(const std::string& prefix) {
    std::string p = to_lower_ascii(normalize_slashes(prefix));
    if (!p.empty() && p.back() != '\\') {
        p.push_back('\\');
    }
    return p;
}

bool XenonPathResolver::is_within_root(const std::filesystem::path& candidate, const std::filesystem::path& root) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return false;
    }
    const auto canon_cand = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) {
        return false;
    }

    auto root_it = canon_root.begin();
    auto cand_it = canon_cand.begin();
    for (; root_it != canon_root.end(); ++root_it, ++cand_it) {
        if (cand_it == canon_cand.end()) {
            return false;
        }
        if (to_lower_ascii(root_it->string()) != to_lower_ascii(cand_it->string())) {
            return false;
        }
    }
    return true;
}

bool XenonPathResolver::register_device(const std::string& device_prefix, const std::filesystem::path& host_dir) {
    if (device_prefix.empty() || host_dir.empty()) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(host_dir, ec) || !std::filesystem::is_directory(host_dir, ec)) {
        return false;
    }
    const auto canon_root = std::filesystem::weakly_canonical(host_dir, ec);
    if (ec) {
        return false;
    }

    const std::string norm = normalize_prefix(device_prefix);
    for (auto& m : mounts_) {
        if (m.prefix_lower == norm) {
            m.host_root = canon_root;
            std::fprintf(stderr, "[VFS] Device registered (updated): %s -> %s\n",
                         norm.c_str(), canon_root.string().c_str());
            return true;
        }
    }

    mounts_.push_back({norm, canon_root});
    // Sort longest prefix first so more specific mounts match before shorter ones
    std::sort(mounts_.begin(), mounts_.end(), [](const VfsMount& a, const VfsMount& b) {
        return a.prefix_lower.size() > b.prefix_lower.size();
    });
    std::fprintf(stderr, "[VFS] Device registered: %s -> %s\n",
                 norm.c_str(), canon_root.string().c_str());
    return true;
}

void XenonPathResolver::clear_devices() {
    mounts_.clear();
}

std::optional<ResolvedVfsPath> XenonPathResolver::resolve(const std::string& virtual_path) const {
    if (virtual_path.empty()) {
        return std::nullopt;
    }
    // Reject embedded NULs or control characters
    for (unsigned char ch : virtual_path) {
        if (ch < 0x20) {
            return std::nullopt;
        }
    }

    const std::string norm = normalize_slashes(virtual_path);
    const std::string norm_lower = to_lower_ascii(norm);

    for (const auto& m : mounts_) {
        // Match either "prefix..." or exact "prefix" without trailing backslash
        std::string prefix_no_slash = m.prefix_lower;
        if (prefix_no_slash.size() > 1 && prefix_no_slash.back() == '\\') {
            prefix_no_slash.pop_back();
        }

        std::string rel;
        if (norm_lower.rfind(m.prefix_lower, 0) == 0) {
            rel = norm.substr(m.prefix_lower.size());
        } else if (norm_lower == prefix_no_slash) {
            rel.clear();
        } else {
            continue;
        }

        // Strip any leading backslashes from relative portion
        while (!rel.empty() && rel.front() == '\\') {
            rel.erase(rel.begin());
        }

        // Reject Windows drive-letter injection inside relative path
        if (rel.find(':') != std::string::npos) {
            return std::nullopt;
        }

        std::filesystem::path candidate = rel.empty() ? m.host_root : (m.host_root / std::filesystem::path(rel));
        if (!is_within_root(candidate, m.host_root)) {
            return std::nullopt;
        }

        return ResolvedVfsPath{m.prefix_lower, candidate};
    }

    return std::nullopt;
}

} // namespace x360
