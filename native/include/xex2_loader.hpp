#pragma once

#include "guest_memory.hpp"
#include "x360_api.h"
#include <string>
#include <vector>

namespace x360 {

struct BasicCompressionBlock {
    uint32_t data_size = 0;
    uint32_t zero_size = 0;
};

struct Xex2ImportLibrary {
    std::string name;
    std::vector<uint32_t> records; // guest virtual addresses
};

struct Xex2ResourceEntry {
    char name[9]{};
    uint32_t address = 0;
    uint32_t size = 0;
};

struct Xex2TlsInfo {
    uint32_t slot_count = 0;
    uint32_t raw_data_address = 0;
    uint32_t data_size = 0;
    uint32_t raw_data_size = 0;
};

struct Xex2Parsed {
    X360XexInfo info{};
    Xex2TlsInfo tls_info{};
    std::vector<std::string> import_libraries;
    std::vector<Xex2ImportLibrary> import_tables;
    std::vector<Xex2ResourceEntry> resources;
    std::vector<BasicCompressionBlock> basic_blocks;
    uint8_t session_key[16]{};
};

X360Status parse_xex2_file(const std::string& path_utf8, Xex2Parsed& out_parsed, std::string& out_error);
X360Status load_xex2_into_memory(const std::string& path_utf8, const Xex2Parsed& parsed, GuestMemory& memory, std::string& out_error);

} // namespace x360
