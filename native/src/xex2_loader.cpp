#include "xex2_loader.hpp"
#include "aes128.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace x360 {
namespace {

constexpr uint32_t kXex2Magic = 0x58455832; // 'XEX2'

// Standard XEX2 retail AES key
constexpr uint8_t kXex2RetailKey[16] = {
    0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3,
    0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91
};

// Known XEX2 optional header keys
constexpr uint32_t kOptResourceInfo       = 0x000002FF;
constexpr uint32_t kOptFileFormatInfo     = 0x000003FF;
constexpr uint32_t kOptEntryPoint         = 0x00010100;
constexpr uint32_t kOptOriginalBaseAddr   = 0x00010200;
constexpr uint32_t kOptImportLibraries    = 0x000103FF;
constexpr uint32_t kOptTlsInfo            = 0x00020104;
constexpr uint32_t kOptDefaultStackSize   = 0x00020200;
constexpr uint32_t kOptDefaultHeapSize    = 0x00020400;
constexpr uint32_t kOptExecutionInfo      = 0x00040006;

uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

} // namespace

X360Status parse_xex2_file(const std::string& path_utf8, Xex2Parsed& out_parsed, std::string& out_error) {
    out_parsed = {};
    out_error.clear();

    std::filesystem::path fs_path(std::u8string(path_utf8.begin(), path_utf8.end()));
    std::ifstream file(fs_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        out_error = "Could not open XEX file: " + path_utf8;
        return X360_ERR_FILE_NOT_FOUND;
    }

    const auto file_size = static_cast<uint64_t>(file.tellg());
    if (file_size < 24) {
        out_error = "File is smaller than 24-byte XEX2 header.";
        return X360_ERR_INVALID_XEX2;
    }
    out_parsed.info.file_size = file_size;

    const size_t header_read_size = static_cast<size_t>(std::min<uint64_t>(file_size, 1024 * 1024));
    std::vector<uint8_t> buf(header_read_size);
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(header_read_size))) {
        out_error = "Failed to read XEX2 header bytes.";
        return X360_ERR_INVALID_XEX2;
    }

    const uint32_t magic = read_be32(buf.data() + 0x00);
    if (magic != kXex2Magic) {
        out_error = "Invalid magic (expected XEX2).";
        return X360_ERR_INVALID_XEX2;
    }

    out_parsed.info.module_flags          = read_be32(buf.data() + 0x04);
    out_parsed.info.pe_data_offset        = read_be32(buf.data() + 0x08);
    out_parsed.info.security_info_offset  = read_be32(buf.data() + 0x10);
    out_parsed.info.optional_header_count = read_be32(buf.data() + 0x14);

    if (out_parsed.info.pe_data_offset > file_size || out_parsed.info.security_info_offset > file_size) {
        out_error = "XEX2 header offsets exceed file size.";
        return X360_ERR_INVALID_XEX2;
    }

    const uint64_t opt_table_end = 24ULL + static_cast<uint64_t>(out_parsed.info.optional_header_count) * 8ULL;
    if (opt_table_end > header_read_size) {
        out_error = "XEX2 optional header table exceeds read buffer.";
        return X360_ERR_INVALID_XEX2;
    }

    for (uint32_t i = 0; i < out_parsed.info.optional_header_count; ++i) {
        const size_t entry_off = 24 + static_cast<size_t>(i) * 8;
        const uint32_t key = read_be32(buf.data() + entry_off);
        const uint32_t val = read_be32(buf.data() + entry_off + 4);

        switch (key) {
        case kOptEntryPoint:
            out_parsed.info.entry_point = val;
            break;
        case kOptOriginalBaseAddr:
            out_parsed.info.base_address = val;
            break;
        case 0x0000E104U: // XEX_HEADER_EXPORTS_BY_NAME (xex2_opt_data_directory: offset, size)
            if (static_cast<uint64_t>(val) + 8 <= header_read_size) {
                out_parsed.pe_exports_offset = read_be32(buf.data() + val);
            }
            break;
        case kOptDefaultStackSize:
            out_parsed.info.default_stack_size = val;
            break;
        case kOptTlsInfo:
            if (static_cast<uint64_t>(val) + 16 <= header_read_size) {
                const uint8_t* p = buf.data() + val;
                out_parsed.tls_info.slot_count       = read_be32(p + 0x00);
                out_parsed.tls_info.raw_data_address = read_be32(p + 0x04);
                out_parsed.tls_info.data_size        = read_be32(p + 0x08);
                out_parsed.tls_info.raw_data_size    = read_be32(p + 0x0C);
            }
            break;
        case kOptDefaultHeapSize:
            out_parsed.info.default_heap_size = val;
            break;
        case kOptExecutionInfo:
            if (static_cast<uint64_t>(val) + 24 <= header_read_size) {
                const uint8_t* p = buf.data() + val;
                out_parsed.info.media_id     = read_be32(p + 0x00);
                out_parsed.info.version      = read_be32(p + 0x04);
                out_parsed.info.base_version = read_be32(p + 0x08);
                out_parsed.info.title_id     = read_be32(p + 0x0C);
            }
            break;
        case kOptResourceInfo:
            if (static_cast<uint64_t>(val) + 4 <= header_read_size) {
                const uint8_t* p = buf.data() + val;
                const uint32_t info_size = read_be32(p + 0x00);
                if (info_size >= 4 && static_cast<uint64_t>(val) + info_size <= header_read_size) {
                    const uint32_t count = (info_size - 4) / 16;
                    out_parsed.resources.reserve(count);
                    for (uint32_t r = 0; r < count; ++r) {
                        const uint8_t* rp = p + 4 + r * 16;
                        Xex2ResourceEntry entry{};
                        std::memcpy(entry.name, rp, 8);
                        entry.name[8] = '\0';
                        entry.address = read_be32(rp + 8);
                        entry.size = read_be32(rp + 12);
                        out_parsed.resources.push_back(entry);
                    }
                }
            }
            break;
        case kOptFileFormatInfo:
            if (static_cast<uint64_t>(val) + 8 <= header_read_size) {
                const uint8_t* p = buf.data() + val;
                const uint32_t info_size = read_be32(p + 0x00);
                if (info_size >= 8 && static_cast<uint64_t>(val) + info_size <= header_read_size) {
                    out_parsed.info.encryption_type  = read_be16(p + 0x04);
                    out_parsed.info.compression_type = read_be16(p + 0x06);
                    if (out_parsed.info.compression_type == 1 && info_size > 8) {
                        const uint32_t block_count = (info_size - 8) / 8;
                        out_parsed.basic_blocks.reserve(block_count);
                        for (uint32_t b = 0; b < block_count; ++b) {
                            const uint8_t* bp = p + 8 + b * 8;
                            out_parsed.basic_blocks.push_back({read_be32(bp), read_be32(bp + 4)});
                        }
                    }
                }
            }
            break;
        case kOptImportLibraries:
            if (static_cast<uint64_t>(val) + 12 <= header_read_size) {
                const uint8_t* p = buf.data() + val;
                const uint32_t total_size = read_be32(p + 0x00);
                const uint32_t str_table_size = read_be32(p + 0x04);
                const uint32_t lib_count = read_be32(p + 0x08);
                if (static_cast<uint64_t>(val) + total_size <= header_read_size &&
                    12ULL + str_table_size <= total_size) {
                    size_t pos = 0;
                    const uint8_t* str_base = p + 12;
                    while (pos < str_table_size && out_parsed.import_libraries.size() < lib_count) {
                        const char* cstr = reinterpret_cast<const char*>(str_base + pos);
                        size_t len = 0;
                        while (pos + len < str_table_size && cstr[len] != '\0') {
                            ++len;
                        }
                        if (len > 0) {
                            out_parsed.import_libraries.emplace_back(cstr, len);
                        }
                        pos += len + 1;
                        pos = (pos + 3) & ~size_t(3);
                    }
                    out_parsed.info.import_library_count = static_cast<uint32_t>(out_parsed.import_libraries.size());

                    // Parse import library descriptors immediately following the string table
                    size_t desc_off = 12 + str_table_size;
                    for (uint32_t lib = 0; lib < lib_count && desc_off + 40 <= total_size; ++lib) {
                        const uint8_t* dp = p + desc_off;
                        const uint32_t desc_size = read_be32(dp + 0x00);
                        const uint16_t name_idx  = read_be16(dp + 0x24);
                        const uint16_t rec_count = read_be16(dp + 0x26);
                        if (desc_size < 40 || desc_off + desc_size > total_size) {
                            break;
                        }
                        Xex2ImportLibrary tbl;
                        tbl.name = (name_idx < out_parsed.import_libraries.size())
                                       ? out_parsed.import_libraries[name_idx]
                                       : "unknown";
                        const uint32_t max_recs = std::min<uint32_t>(rec_count, (desc_size - 40) / 4);
                        tbl.records.reserve(max_recs);
                        for (uint32_t r = 0; r < max_recs; ++r) {
                            tbl.records.push_back(read_be32(dp + 40 + r * 4));
                        }
                        out_parsed.import_tables.push_back(std::move(tbl));
                        desc_off += desc_size;
                    }
                }
            }
            break;
        default:
            break;
        }
    }

    // Security info: image_size at +0x04, load_address at +0x110, aes_key at +0x150, export_table at +0x160
    const uint32_t sec_off = out_parsed.info.security_info_offset;
    if (static_cast<uint64_t>(sec_off) + 0x164 <= header_read_size) {
        out_parsed.info.image_size = read_be32(buf.data() + sec_off + 0x04);
        const uint32_t sec_load_addr = read_be32(buf.data() + sec_off + 0x110);
        if (out_parsed.info.base_address == 0 && sec_load_addr != 0) {
            out_parsed.info.base_address = sec_load_addr;
        }
        std::memcpy(out_parsed.session_key, buf.data() + sec_off + 0x150, 16);
        if (out_parsed.info.encryption_type == 1) {
            const uint8_t zero_iv[16]{};
            aes128_cbc_decrypt_inplace(kXex2RetailKey, zero_iv, out_parsed.session_key, 16);
        }
        out_parsed.export_table_addr = read_be32(buf.data() + sec_off + 0x160);
    }

    return X360_OK;
}

X360Status load_xex2_into_memory(const std::string& path_utf8, const Xex2Parsed& parsed, GuestMemory& memory, std::string& out_error) {
    out_error.clear();

    if (parsed.info.encryption_type > 1) {
        out_error = "Unsupported XEX2 encryption type.";
        return X360_ERR_UNSUPPORTED_FORMAT;
    }
    if (parsed.info.compression_type > 1) {
        out_error = "Unsupported XEX2 compression type (only None and Basic supported so far).";
        return X360_ERR_UNSUPPORTED_FORMAT;
    }

    const uint32_t base_addr = parsed.info.base_address != 0 ? parsed.info.base_address : 0x82000000U;
    const uint32_t img_size = parsed.info.image_size != 0 ? parsed.info.image_size : 0x01000000U;
    if (!memory.allocate_range(base_addr, img_size)) {
        out_error = "Failed to allocate guest image memory range.";
        return X360_ERR_MEMORY;
    }

    std::filesystem::path fs_path(std::u8string(path_utf8.begin(), path_utf8.end()));
    std::ifstream file(fs_path, std::ios::binary);
    if (!file.is_open()) {
        out_error = "Failed to reopen XEX2 file for payload load.";
        return X360_ERR_FILE_NOT_FOUND;
    }

    const uint64_t payload_size = parsed.info.file_size - parsed.info.pe_data_offset;
    if (payload_size == 0 || payload_size > 256ULL * 1024 * 1024) {
        out_error = "Invalid XEX2 PE payload size.";
        return X360_ERR_INVALID_XEX2;
    }

    const size_t padded_size = static_cast<size_t>((payload_size + 15) & ~uint64_t(15));
    std::vector<uint8_t> payload(padded_size, 0);
    file.seekg(static_cast<std::streamoff>(parsed.info.pe_data_offset), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload_size))) {
        out_error = "Failed to read XEX2 PE payload.";
        return X360_ERR_INVALID_XEX2;
    }

    if (parsed.info.encryption_type == 1) {
        const uint8_t zero_iv[16]{};
        aes128_cbc_decrypt_inplace(parsed.session_key, zero_iv, payload.data(), padded_size);
    }

    if (parsed.info.compression_type == 0) {
        const uint32_t copy_len = static_cast<uint32_t>(std::min<uint64_t>(payload_size, img_size));
        if (!memory.write_bytes(base_addr, payload.data(), copy_len)) {
            out_error = "Failed to write uncompressed PE image into guest memory.";
            return X360_ERR_MEMORY;
        }
    } else {
        // Basic zero-block compression
        size_t src_off = 0;
        uint32_t dst_addr = base_addr;
        for (const auto& blk : parsed.basic_blocks) {
            if (blk.data_size > 0) {
                if (src_off + blk.data_size > payload.size()) {
                    out_error = "XEX2 Basic compression block exceeds PE payload.";
                    return X360_ERR_INVALID_XEX2;
                }
                if (!memory.write_bytes(dst_addr, payload.data() + src_off, blk.data_size)) {
                    out_error = "Failed to map XEX2 Basic block into guest memory.";
                    return X360_ERR_MEMORY;
                }
                src_off += blk.data_size;
                dst_addr += blk.data_size;
            }
            dst_addr += blk.zero_size; // GuestMemory pages are already zero-initialized
        }
    }

    return X360_OK;
}

namespace {

uint16_t read_le16_mem(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32_mem(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace

void parse_pe_sections_from_memory(const GuestMemory& memory, uint32_t base_address, std::vector<Xex2SectionInfo>& out_sections) {
    out_sections.clear();
    if (base_address == 0) {
        return;
    }

    uint8_t dos_hdr[64]{};
    if (!memory.read_bytes(base_address, dos_hdr, sizeof(dos_hdr))) {
        return;
    }
    if (dos_hdr[0] != 'M' || dos_hdr[1] != 'Z') {
        return;
    }

    const uint32_t e_lfanew = read_le32_mem(dos_hdr + 0x3C);
    if (e_lfanew > 0x10000U) {
        return;
    }

    uint8_t nt_hdr[24]{};
    if (!memory.read_bytes(base_address + e_lfanew, nt_hdr, sizeof(nt_hdr))) {
        return;
    }
    if (nt_hdr[0] != 'P' || nt_hdr[1] != 'E' || nt_hdr[2] != 0 || nt_hdr[3] != 0) {
        return;
    }

    const uint16_t num_sections = read_le16_mem(nt_hdr + 6);
    const uint16_t opt_hdr_size = read_le16_mem(nt_hdr + 20);
    if (num_sections == 0 || num_sections > 64U) {
        return;
    }

    const uint32_t sec_table_addr = base_address + e_lfanew + 24U + opt_hdr_size;
    out_sections.reserve(num_sections);
    for (uint16_t i = 0; i < num_sections; ++i) {
        uint8_t sec[40]{};
        if (!memory.read_bytes(sec_table_addr + static_cast<uint32_t>(i) * 40U, sec, sizeof(sec))) {
            break;
        }
        Xex2SectionInfo info{};
        std::memcpy(info.name, sec, 8);
        info.name[8] = '\0';
        const uint32_t vsize = read_le32_mem(sec + 8);
        const uint32_t rva   = read_le32_mem(sec + 12);
        const uint32_t rsize = read_le32_mem(sec + 16);
        info.virtual_address = base_address + rva;
        info.virtual_size    = (vsize != 0) ? vsize : rsize;
        info.characteristics = read_le32_mem(sec + 36);
        info.executable      = (info.characteristics & 0x20000020U) != 0; // IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE
        info.readable        = (info.characteristics & 0x40000000U) != 0; // IMAGE_SCN_MEM_READ
        info.writable        = (info.characteristics & 0x80000000U) != 0; // IMAGE_SCN_MEM_WRITE
        out_sections.push_back(info);
    }
}

} // namespace x360
