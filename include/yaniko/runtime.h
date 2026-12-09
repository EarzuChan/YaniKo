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
    YK_VAL_BOOL = 2,
    YK_VAL_SCALAR = 3,
    YK_VAL_REF = 4,
    YK_VAL_AGG = 5
} YkValueKind;

typedef enum YkTypeKind {
    YK_TYPE_UNIT = 0,
    YK_TYPE_BOOL = 1,
    YK_TYPE_I8 = 2,
    YK_TYPE_I16 = 3,
    YK_TYPE_I32 = 4,
    YK_TYPE_I64 = 5,
    YK_TYPE_U8 = 6,
    YK_TYPE_U16 = 7,
    YK_TYPE_U32 = 8,
    YK_TYPE_U64 = 9,
    YK_TYPE_F32 = 10,
    YK_TYPE_F64 = 11,
    YK_TYPE_CHAR = 12,
    YK_TYPE_STRING = 13,
    YK_TYPE_STRUCT = 14,
    YK_TYPE_ARRAY = 15,
    YK_TYPE_RANGE = 16
} YkTypeKind;

typedef struct YkSpace YkSpace;

/* 运行时类型描述（GC 骨架与反射元数据共用） */
typedef struct YkTypeDesc {
    uint64_t type_id;
    const char* name;
    YkTypeKind kind;
    uint32_t size;
    uint32_t align;
    uint32_t ref_offset_count;
    const uint32_t* ref_offsets;
} YkTypeDesc;

/* GC 堆对象头 */
typedef struct YkObjHeader {
    uint64_t type_id;
    const YkTypeDesc* type_desc;
    struct YkObjHeader* gc_next;
    uint8_t gc_mark;
} YkObjHeader;

/* 不可变字符串对象（UTF-8 合法序列 + 末尾额外 '\0'） */
typedef struct YkString {
    YkObjHeader header;
    uint32_t byte_len;
    char data[1];
} YkString;

/* 源码函数静态描述，供调用栈打印使用 */
typedef struct YkFuncInfo {
    const char* name;
    const char* file;
} YkFuncInfo;

/* 统一调用栈帧（AOT 与解释器共用同一条线程局部链，兼作 Shadow Stack） */
typedef struct YkFrame {
    struct YkFrame* prev;
    const YkFuncInfo* fn;
    int32_t line;
    uint32_t nroots;
    void** roots;
} YkFrame;

/* panic 钩子收到的源码级栈帧条目 */
typedef struct YkStackFrameInfo {
    const char* func_name;
    const char* file;
    int32_t line;
} YkStackFrameInfo;

typedef void (*YkPanicHookFn)(YkSpace* space, const char* message, const YkStackFrameInfo* frames, uint32_t frame_count, void* user_data);

typedef void (*YkModuleInitFn)(YkSpace* space, void* globals);
typedef void (*YkAotFuncFn)(YkSpace* space, void* args, void* ret);
typedef void (*YkNativeFn)(YkSpace* space, void* args, void* ret);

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
    uint32_t global_ref_count;
    const uint32_t* global_ref_offsets;
    uint32_t native_count;
    const char* const* native_names;
} YkModuleDesc;

/* 空间生命周期与进入/离开 */
YkSpace* yk_space_create(void);
void yk_space_destroy(YkSpace* space);
YkSpace* yk_current_space(void);
void yk_space_enter(YkSpace* space);
void yk_space_leave(YkSpace* space);
const char* yk_space_last_error(const YkSpace* space);
void yk_space_set_panic_hook(YkSpace* space, YkPanicHookFn hook, void* user_data);

/* 原生函数注册与调用 */
YkStatus yk_space_register_native(YkSpace* space, const char* name, YkNativeFn fn);
YkStatus yk_space_register_std_natives(YkSpace* space);
YkNativeFn yk_space_resolve_native(YkSpace* space, const char* name);

/* 模块注册、加载与宿主调用 */
YkStatus yk_register_module(const YkModuleDesc* desc);
YkStatus yk_space_load_module(YkSpace* space, const char* module_name);
YkStatus yk_space_load_bytecode(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code);
YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, void* args, void* ret);

/* GC 骨架与显式根接口 */
void* yk_alloc(YkSpace* space, const YkTypeDesc* type_desc, size_t size);
void yk_root_add(YkSpace* space, void* obj);
void yk_root_remove(YkSpace* space, void* obj);

/* 字符串对象只读视图与创建接口 */
YkString* yk_string_new(YkSpace* space, const char* utf8, uint32_t byte_len);
YkString* yk_string_from_cstr(YkSpace* space, const char* cstr);
const char* yk_string_data(const YkString* str);
uint32_t yk_string_len(const YkString* str);
YkString* yk_string_concat(YkSpace* space, const YkString* a, const YkString* b);
int32_t yk_string_equals(const YkString* a, const YkString* b);
int32_t yk_string_hash(const YkString* str);
int32_t yk_string_decode_next(const YkString* str, uint32_t* cursor, uint32_t* out_codepoint);
YkString* yk_string_trim_indent(YkSpace* space, const YkString* str);

/* 数值与基础类型转字符串（VM 与 AOT 共用同一份实现以保证逐字节一致） */
YkString* yk_fmt_i32(YkSpace* space, int32_t v);
YkString* yk_fmt_i64(YkSpace* space, int64_t v);
YkString* yk_fmt_u32(YkSpace* space, uint32_t v);
YkString* yk_fmt_u64(YkSpace* space, uint64_t v);
YkString* yk_fmt_f32(YkSpace* space, float v);
YkString* yk_fmt_f64(YkSpace* space, double v);
YkString* yk_fmt_bool(YkSpace* space, uint8_t v);
YkString* yk_fmt_char(YkSpace* space, uint32_t codepoint);
YkString* yk_fmt_unit(YkSpace* space);

/* 浮点转整数饱和转换（向零取整并饱和到目标范围，NaN 得 0） */
int8_t yk_f64_to_i8(double v);
int16_t yk_f64_to_i16(double v);
int32_t yk_f64_to_i32(double v);
int64_t yk_f64_to_i64(double v);
uint8_t yk_f64_to_u8(double v);
uint16_t yk_f64_to_u16(double v);
uint32_t yk_f64_to_u32(double v);
uint64_t yk_f64_to_u64(double v);

/* 浮点哈希辅助（规范化 -0.0 与 NaN） */
int32_t yk_hash_f32(float v);
int32_t yk_hash_f64(double v);

/* Char 校验与运行时辅助接口 */
uint32_t yk_char_from_i32(YkSpace* space, int32_t code);
uint32_t yk_char_add_i32(YkSpace* space, uint32_t ch, int32_t delta);
uint32_t yk_char_sub_i32(YkSpace* space, uint32_t ch, int32_t delta);
void yk_bounds_check(YkSpace* space, int32_t index, uint32_t size);

/* AOT 与 VM 共同使用的运行时辅助接口 */
void* yk_space_module_globals(YkSpace* space, uint32_t slot_id);
void yk_space_call_native(YkSpace* space, uint32_t slot_id, uint32_t native_idx, void* args, void* ret);
void yk_call_native(YkSpace* space, YkNativeFn fn, void* args, void* ret);
void yk_frame_push(YkSpace* space, YkFrame* frame);
void yk_frame_pop(YkSpace* space, YkFrame* frame);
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
