#ifndef YANIKO_DEV_H
#define YANIKO_DEV_H

#include "yaniko/compiler.h"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define YK_DEV_ABI_VERSION 1u

typedef struct YkDevSession YkDevSession;

typedef enum YkDevStatus {
    YK_DEV_STATUS_IDLE = 0,
    YK_DEV_STATUS_APPLIED = 1,
    YK_DEV_STATUS_COMPILE_ERROR = 2,
    YK_DEV_STATUS_RESTART_REQUIRED = 3,
    YK_DEV_STATUS_RUNTIME_ERROR = 4
} YkDevStatus;

typedef struct YkDevSessionOptions {
    int enable_file_watcher;
    uint32_t debounce_ms;
    const YkPluginPass* passes;
    size_t pass_count;
} YkDevSessionOptions;

typedef struct YkDevDepSpec {
    const char* module_name;
    int is_api;
} YkDevDepSpec;

typedef struct YkDevModuleSpec {
    const char* module_name;
    const char* root_dir;
    const char* const* disk_files;
    size_t disk_file_count;
    const YkSourceFile* memory_files;
    size_t memory_file_count;
    const YkDevDepSpec* deps;
    size_t dep_count;
} YkDevModuleSpec;

typedef struct YkDevAotModuleSpec {
    const char* module_name;
    const YkCompileResult* compile_result;
    const YkDevDepSpec* deps;
    size_t dep_count;
} YkDevAotModuleSpec;

typedef struct YkDevYklibModuleSpec {
    const char* module_name;
    const uint8_t* yklib_data;
    size_t yklib_size;
    int load_into_space;
    const YkDevDepSpec* deps;
    size_t dep_count;
} YkDevYklibModuleSpec;

typedef struct YkDevEvent {
    YkDevStatus status;
    uint64_t generation;
    const char* message;
    const char* failed_module;
    const char* const* updated_modules;
    size_t updated_module_count;
    const YkDiagnostic* diagnostics;
    size_t diagnostic_count;
} YkDevEvent;

typedef void (*YkDevEventFn)(const YkDevEvent* event, void* user_data);

YkDevSession* yk_dev_session_create(YkSpace* space, const YkDevSessionOptions* options);
void yk_dev_session_destroy(YkDevSession* session);

const char* yk_dev_last_error(const YkDevSession* session);
const YkDevEvent* yk_dev_last_event(const YkDevSession* session);
uint64_t yk_dev_generation(const YkDevSession* session);

YkStatus yk_dev_add_bytecode_module(YkDevSession* session, const YkDevModuleSpec* spec);
YkStatus yk_dev_register_aot_module(YkDevSession* session, const YkDevAotModuleSpec* spec);
YkStatus yk_dev_add_yklib_module(YkDevSession* session, const YkDevYklibModuleSpec* spec);
YkStatus yk_dev_load_modules(YkDevSession* session);

YkStatus yk_dev_set_module_sources(YkDevSession* session, const char* module_name, const YkSourceFile* files, size_t file_count);
YkStatus yk_dev_notify_file_changed(YkDevSession* session, const char* file_path);

void yk_dev_set_event_callback(YkDevSession* session, YkDevEventFn callback, void* user_data);

YkDevStatus yk_dev_poll(YkDevSession* session, const YkDevEvent** out_event);
YkDevStatus yk_dev_wait_and_poll(YkDevSession* session, uint32_t timeout_ms, const YkDevEvent** out_event);

#ifdef __cplusplus
}
#endif

#endif
