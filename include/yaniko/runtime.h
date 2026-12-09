#ifndef YANIKO_RUNTIME_H
#define YANIKO_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YK_RUNTIME_ABI_VERSION 1u
#define YK_BYTECODE_MAJOR_VERSION 0u

typedef enum YkStatus {
    YK_OK = 0,
    YK_ERR_INVALID_ARG = 1,
    YK_ERR_NOT_FOUND = 2,
    YK_ERR_PANIC = 3,
    YK_ERR_BAD_MODULE = 4,
    YK_ERR_BAD_BYTECODE = 5,
    YK_ERR_OOM = 6
} YkStatus;

typedef enum YkValueKind {
    YK_VAL_UNIT = 0,
    YK_VAL_INT = 1,
    YK_VAL_BOOL = 2
} YkValueKind;

typedef struct YkSpace YkSpace;

/* 源码函数静态描述，供调用栈打印使用 */
typedef struct YkFuncInfo {
    const char* name;
    const char* file;
} YkFuncInfo;

/* 统一调用栈帧（AOT 与解释器共用同一条线程局部链） */
typedef struct YkFrame {
    struct YkFrame* prev;
    const YkFuncInfo* fn;
    int32_t line;
    uint32_t nroots;
    void** roots;
} YkFrame;

typedef void (*YkModuleInitFn)(YkSpace* space, void* globals);
typedef void (*YkAotFuncFn)(YkSpace* space, void* args, void* ret);

typedef struct YkExportFuncDesc {
    const char* name;
    YkAotFuncFn entry;
    YkValueKind ret_kind;
    uint32_t param_count;
} YkExportFuncDesc;

typedef struct YkModuleDesc {
    uint32_t abi_version;
    const char* name;
    uint32_t* slot_id_out;
    size_t globals_size;
    size_t globals_align;
    YkModuleInitFn init_fn;
    uint32_t func_count;
    const YkExportFuncDesc* funcs;
} YkModuleDesc;

/* 空间生命周期与进入/离开 */
YkSpace* yk_space_create(void);
void yk_space_destroy(YkSpace* space);
YkSpace* yk_current_space(void);
void yk_space_enter(YkSpace* space);
void yk_space_leave(YkSpace* space);
const char* yk_space_last_error(const YkSpace* space);

/* 模块注册、加载与调用 */
YkStatus yk_register_module(const YkModuleDesc* desc);
YkStatus yk_space_load_module(YkSpace* space, const char* module_name);
YkStatus yk_space_load_bytecode(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code);

/* AOT 运行时辅助接口 */
void* yk_space_module_globals(YkSpace* space, uint32_t slot_id);
void yk_frame_push(YkSpace* space, YkFrame* frame);
void yk_frame_pop(YkSpace* space, YkFrame* frame);
#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic(YkSpace* space, const char* message);

/* 一二期临时内建 println(Int) 辅助，三期将替换为 std/prelude + @Native("yk.println") */
void yk_println_int(int32_t value);

/* 可选 VM 模块挂载入口（由 ykrt_vm 实现，纯 AOT 宿主不调用也不链接） */
void yk_vm_install(void);

#ifdef __cplusplus
}
#endif

#endif
