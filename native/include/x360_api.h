#pragma once

#include <stdint.h>

#ifdef _WIN32
  #ifdef X360CORE_EXPORTS
    #define X360_API __declspec(dllexport)
  #else
    #define X360_API __declspec(dllimport)
  #endif
#else
  #define X360_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum X360Status {
    X360_OK = 0,
    X360_ERR_INVALID_ARG = 1,
    X360_ERR_FILE_NOT_FOUND = 2,
    X360_ERR_INVALID_XEX2 = 3,
    X360_ERR_UNSUPPORTED_FORMAT = 4,
    X360_ERR_MEMORY = 5
} X360Status;

typedef struct X360XexInfo {
    uint32_t module_flags;
    uint32_t pe_data_offset;
    uint32_t security_info_offset;
    uint32_t optional_header_count;

    uint32_t base_address;
    uint32_t entry_point;
    uint32_t default_stack_size;
    uint32_t default_heap_size;
    uint32_t title_id;
    uint32_t media_id;
    uint32_t version;
    uint32_t base_version;

    uint16_t encryption_type;   // 0 = None, 1 = Normal
    uint16_t compression_type;  // 0 = None, 1 = Basic, 2 = Normal, 3 = Delta
    uint32_t image_size;
    uint32_t import_library_count;
    uint64_t file_size;
} X360XexInfo;

typedef struct X360RunResult {
    uint32_t stop_reason;
    uint64_t steps_executed;
    uint32_t last_pc;
    uint32_t fault_pc;
    uint32_t fault_insn;
    uint32_t fault_addr;
} X360RunResult;

typedef void (*X360FrameCallback)(uint32_t arg0, uint32_t arg1);

typedef struct X360Runtime X360Runtime;

X360_API const char* x360_core_version(void);
X360_API X360Status x360_inspect_xex(const char* path_utf8, X360XexInfo* out_info);

X360_API X360Runtime* x360_runtime_create(void);
X360_API void x360_runtime_destroy(X360Runtime* rt);
X360_API void x360_runtime_set_frame_callback(X360Runtime* rt, X360FrameCallback cb);
X360_API X360Status x360_runtime_load_xex(X360Runtime* rt, const char* path_utf8, char* err_buf, int32_t err_buf_len);
X360_API X360Status x360_runtime_get_info(const X360Runtime* rt, X360XexInfo* out_info);
X360_API X360Status x360_runtime_get_import_name(const X360Runtime* rt, uint32_t index, char* name_buf, int32_t name_buf_len);
X360_API uint32_t x360_runtime_get_import_ordinal_count(const X360Runtime* rt, uint32_t library_index);
X360_API X360Status x360_runtime_get_import_ordinal(const X360Runtime* rt, uint32_t library_index, uint32_t ordinal_index, uint16_t* out_ordinal);
X360_API X360Status x360_runtime_mount_device(X360Runtime* rt, const char* device_prefix_utf8, const char* host_dir_utf8);
X360_API void x360_runtime_set_vfs_log_level(X360Runtime* rt, uint32_t level);
X360_API X360Status x360_runtime_export_re_report(const X360Runtime* rt, const char* json_path_utf8);
X360_API X360Status x360_runtime_get_framebuffer(const X360Runtime* rt, uint8_t* out_bgra, uint32_t width, uint32_t height, uint32_t* out_seq);
X360_API void x360_runtime_get_gpu_stats(const X360Runtime* rt, uint64_t* out_draws, uint64_t* out_resolves);
X360_API X360Status x360_runtime_run(X360Runtime* rt, uint64_t max_steps, X360RunResult* out_result, char* detail_buf, int32_t detail_buf_len);

#ifdef __cplusplus
}
#endif
