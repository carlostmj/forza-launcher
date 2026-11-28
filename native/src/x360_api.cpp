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
