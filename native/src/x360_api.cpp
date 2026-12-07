#include "x360_api.h"
#include "guest_memory.hpp"
#include "xenon_cpu.hpp"
#include "xenon_kernel.hpp"
#include "xex2_loader.hpp"

#include <algorithm>
#include <cstring>
#include <string>

struct X360Runtime {
    x360::Xex2Parsed xex;
    x360::GuestMemory memory;
    x360::XenonKernel kernel;
    std::vector<std::vector<uint16_t>> import_ordinals;
    bool loaded = false;
};

namespace {

void write_err(char* buf, int32_t len, const std::string& msg) {
    if (!buf || len <= 0) {
        return;
    }
    const size_t copy_len = std::min<size_t>(msg.size(), static_cast<size_t>(len - 1));
    std::memcpy(buf, msg.data(), copy_len);
    buf[copy_len] = '\0';
}

} // namespace

extern "C" {

X360_API const char* x360_core_version(void) {
    return "0.2.0-alpha";
}

X360_API X360Status x360_inspect_xex(const char* path_utf8, X360XexInfo* out_info) {
    if (!path_utf8 || !out_info) {
        return X360_ERR_INVALID_ARG;
    }
    x360::Xex2Parsed parsed;
    std::string err;
    const X360Status status = x360::parse_xex2_file(path_utf8, parsed, err);
    if (status == X360_OK) {
        *out_info = parsed.info;
    }
    return status;
}

X360_API X360Runtime* x360_runtime_create(void) {
    return new (std::nothrow) X360Runtime();
}

X360_API void x360_runtime_destroy(X360Runtime* rt) {
    delete rt;
}

X360_API void x360_runtime_set_frame_callback(X360Runtime* rt, X360FrameCallback cb) {
    if (rt) {
        rt->kernel.set_frame_callback(cb);
    }
}

X360_API X360Status x360_runtime_load_xex(X360Runtime* rt, const char* path_utf8, char* err_buf, int32_t err_buf_len) {
    if (!rt || !path_utf8) {
        write_err(err_buf, err_buf_len, "Invalid runtime or path pointer.");
        return X360_ERR_INVALID_ARG;
    }

    rt->memory.clear();
    rt->loaded = false;

    std::string err;
    X360Status status = x360::parse_xex2_file(path_utf8, rt->xex, err);
    if (status != X360_OK) {
        write_err(err_buf, err_buf_len, err);
        return status;
    }

    status = x360::load_xex2_into_memory(path_utf8, rt->xex, rt->memory, err);
    if (status != X360_OK) {
        write_err(err_buf, err_buf_len, err);
        return status;
    }

    rt->import_ordinals.assign(rt->xex.import_libraries.size(), {});
    for (const auto& table : rt->xex.import_tables) {
        const auto lib = std::find(rt->xex.import_libraries.begin(), rt->xex.import_libraries.end(), table.name);
        if (lib == rt->xex.import_libraries.end()) continue;
        auto& ordinals = rt->import_ordinals[static_cast<size_t>(lib - rt->xex.import_libraries.begin())];
        for (uint32_t record_va : table.records) {
            uint32_t raw = 0;
            if (rt->memory.read_be32(record_va, raw))
                ordinals.push_back(static_cast<uint16_t>(raw & 0xFFFFU));
        }
    }

    rt->kernel.resolve_imports(rt->xex, rt->memory);
    rt->kernel.init_main_thread(rt->memory, rt->xex.info.entry_point, rt->xex.info.default_stack_size);
    rt->loaded = true;
    write_err(err_buf, err_buf_len, "XEX2 decrypted, decompressed, mapped to guest memory, and main thread initialized.");
    return X360_OK;
}

X360_API X360Status x360_runtime_get_info(const X360Runtime* rt, X360XexInfo* out_info) {
    if (!rt || !out_info || !rt->loaded) {
        return X360_ERR_INVALID_ARG;
    }
    *out_info = rt->xex.info;
    return X360_OK;
}

X360_API X360Status x360_runtime_get_import_name(const X360Runtime* rt, uint32_t index, char* name_buf, int32_t name_buf_len) {
    if (!rt || !rt->loaded || !name_buf || name_buf_len <= 0) {
        return X360_ERR_INVALID_ARG;
    }
    if (index >= rt->xex.import_libraries.size()) {
        return X360_ERR_INVALID_ARG;
    }
    const std::string& name = rt->xex.import_libraries[index];
    const size_t copy_len = std::min<size_t>(name.size(), static_cast<size_t>(name_buf_len - 1));
    std::memcpy(name_buf, name.data(), copy_len);
    name_buf[copy_len] = '\0';
    return X360_OK;
}

X360_API uint32_t x360_runtime_get_import_ordinal_count(const X360Runtime* rt, uint32_t library_index) {
    if (!rt || !rt->loaded || library_index >= rt->import_ordinals.size()) return 0;
    return static_cast<uint32_t>(rt->import_ordinals[library_index].size());
}

X360_API X360Status x360_runtime_get_import_ordinal(const X360Runtime* rt, uint32_t library_index,
                                                     uint32_t ordinal_index, uint16_t* out_ordinal) {
    if (!rt || !rt->loaded || !out_ordinal || library_index >= rt->import_ordinals.size() ||
        ordinal_index >= rt->import_ordinals[library_index].size()) return X360_ERR_INVALID_ARG;
    *out_ordinal = rt->import_ordinals[library_index][ordinal_index];
    return X360_OK;
}

X360_API X360Status x360_runtime_mount_device(X360Runtime* rt, const char* device_prefix_utf8, const char* host_dir_utf8) {
    if (!rt || !device_prefix_utf8 || !host_dir_utf8) {
        return X360_ERR_INVALID_ARG;
    }
    std::filesystem::path host_path(std::u8string(host_dir_utf8, host_dir_utf8 + std::strlen(host_dir_utf8)));
    return rt->kernel.vfs().register_device(device_prefix_utf8, host_path)
               ? X360_OK
               : X360_ERR_FILE_NOT_FOUND;
}

X360_API void x360_runtime_set_vfs_log_level(X360Runtime* rt, uint32_t level) {
    if (rt) {
        rt->kernel.vfs().set_log_level(static_cast<x360::VfsLogLevel>(level));
    }
}

X360_API X360Status x360_runtime_export_re_report(const X360Runtime* rt, const char* json_path_utf8) {
    if (!rt || !json_path_utf8 || !*json_path_utf8) {
        return X360_ERR_INVALID_ARG;
    }
    std::vector<std::string> graphics_imports;
    for (const auto& name : rt->xex.import_libraries) {
        if (name.find("d3d") != std::string::npos || name.find("D3D") != std::string::npos ||
            name.find("xgraphics") != std::string::npos || name.find("XGRAPHICS") != std::string::npos ||
            name.find("xboxkrnl") != std::string::npos || name.find("XBOXKRNL") != std::string::npos)
            graphics_imports.push_back(name);
    }
    return rt->kernel.knowledge_db().save_json(json_path_utf8, rt->kernel.trace_ring(),
        rt->kernel.gpu_diagnostics(), graphics_imports, rt->kernel.threads()) ? X360_OK : X360_ERR_FILE_NOT_FOUND;
}

X360_API X360Status x360_runtime_get_framebuffer(const X360Runtime* rt, uint8_t* out_bgra, uint32_t width, uint32_t height, uint32_t* out_seq) {
    if (!rt || !out_bgra) {
        return X360_ERR_INVALID_ARG;
    }
    uint32_t seq = 0;
    if (!rt->kernel.xenos_gpu().copy_framebuffer(out_bgra, width, height, seq)) {
        return X360_ERR_INVALID_ARG;
    }
    if (out_seq) {
        *out_seq = seq;
    }
    return X360_OK;
}

X360_API void x360_runtime_get_gpu_stats(const X360Runtime* rt, uint64_t* out_draws, uint64_t* out_resolves) {
    if (!rt) return;
    if (out_draws) *out_draws = rt->kernel.xenos_gpu().draw_count();
    if (out_resolves) *out_resolves = rt->kernel.xenos_gpu().resolve_count();
}

X360_API X360Status x360_runtime_run(X360Runtime* rt, uint64_t max_steps, X360RunResult* out_result, char* detail_buf, int32_t detail_buf_len) {
    if (!rt || !rt->loaded || !out_result) {
        write_err(detail_buf, detail_buf_len, "Runtime not loaded.");
        return X360_ERR_INVALID_ARG;
    }
    const x360::CpuRunResult run = x360::run_xenon_scheduler(rt->kernel, rt->memory, max_steps);
    out_result->stop_reason = static_cast<uint32_t>(run.stop_reason);
    out_result->steps_executed = run.steps_executed;
    out_result->last_pc = run.last_pc;
    out_result->fault_pc = run.fault_pc;
    out_result->fault_insn = run.fault_insn;
    out_result->fault_addr = run.fault_addr;
    write_err(detail_buf, detail_buf_len, run.detail);
    return X360_OK;
}

} // extern "C"
