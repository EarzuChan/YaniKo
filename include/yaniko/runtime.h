#ifndef YANIKO_RUNTIME_H
#define YANIKO_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YK_RUNTIME_ABI_VERSION 10u
#define YK_BYTECODE_MAJOR_VERSION 0u

typedef enum YkStatus {
    YK_OK = 0,
    YK_ERR_INVALID_ARG = 1,
    YK_ERR_NOT_FOUND = 2,
    YK_ERR_PANIC = 3,
    YK_ERR_BAD_MODULE = 4,
    YK_ERR_BAD_BYTECODE = 5,
    YK_ERR_OOM = 6,
    YK_ERR_DENIED = 7
} YkStatus;

typedef enum YkValueKind {
    YK_VAL_UNIT = 0,
    YK_VAL_INT = 1,
    YK_VAL_BOOL = 2,
    YK_VAL_SCALAR = 3,
    YK_VAL_REF = 4,
    YK_VAL_AGG = 5
} YkValueKind;

typedef struct YkSpace YkSpace;
typedef struct YkString YkString;
typedef struct YkClosure YkClosure;

/* panic 钩子收到的源码级栈帧条目 */
typedef struct YkStackFrameInfo {
    const char* func_name;
    const char* file;
    int32_t line;
} YkStackFrameInfo;

typedef void (*YkPanicHookFn)(YkSpace* space, const char* message, const YkStackFrameInfo* frames, uint32_t frame_count, void* user_data);
typedef void (*YkNativeFn)(YkSpace* space, void* args, void* ret);

/* 空间生命周期与配置 */
YkSpace* yk_space_create(void);
void yk_space_destroy(YkSpace* space);
const char* yk_space_last_error(const YkSpace* space);
void yk_space_set_panic_hook(YkSpace* space, YkPanicHookFn hook, void* user_data);

/* 设置与查询空间内 VM 最大调用帧深度（传 0 恢复默认值 16384） */
void yk_space_set_vm_max_frames(YkSpace* space, uint32_t max_frames);
uint32_t yk_space_get_vm_max_frames(const YkSpace* space);

/* 空间级 @External 能力开关（新建空间默认禁用）与外部 DLL 搜索目录 */
void yk_space_set_external_enabled(YkSpace* space, int enabled);
int yk_space_get_external_enabled(const YkSpace* space);
YkStatus yk_space_add_external_search_dir(YkSpace* space, const char* dir_utf8);

/* 原生函数注册与解析 */
YkStatus yk_space_register_native(YkSpace* space, const char* name, YkNativeFn fn);
YkStatus yk_space_register_std_natives(YkSpace* space);
YkNativeFn yk_space_resolve_native(YkSpace* space, const char* name);

/* 模块装载（.ykn / .ykb 自动识别，out_module_name 可为 NULL）与宿主调用 */
YkStatus yk_space_load_module(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_load_module_file(YkSpace* space, const char* path_utf8, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code);
YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, void* args, void* ret);
YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, void* args, void* ret);

/* 显式 GC 根与控制接口 */
typedef struct YkGcStats {
    size_t live_objects;
    size_t live_bytes;
    size_t total_alloc_bytes;
    size_t total_freed_bytes;
    size_t gc_count;
    size_t threshold_bytes;
    size_t heap_blocks_bytes;
} YkGcStats;

void yk_root_add(YkSpace* space, void* obj);
void yk_root_remove(YkSpace* space, void* obj);
void yk_gc_collect(YkSpace* space);
int yk_gc_step(YkSpace* space, size_t work_budget);
void yk_gc_stats(const YkSpace* space, YkGcStats* out_stats);
void yk_space_set_gc_stress(YkSpace* space, int enabled);
int yk_space_get_gc_stress(const YkSpace* space);

/* 字符串对象只读视图与创建接口 */
YkString* yk_string_new(YkSpace* space, const char* utf8, uint32_t byte_len);
YkString* yk_string_from_cstr(YkSpace* space, const char* cstr);
const char* yk_string_data(const YkString* str);
uint32_t yk_string_len(const YkString* str);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic(YkSpace* space, const char* message);

/* 可选 VM 模块挂载入口（由 ykrt_vm 实现，纯 AOT 宿主不调用也不链接） */
void yk_vm_install(void);

#ifdef __cplusplus
}
#endif

#endif
