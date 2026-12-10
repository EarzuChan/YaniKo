#ifndef YANIKO_AOT_H
#define YANIKO_AOT_H

#include "yaniko/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _MSC_VER
#define YKRT_NOINLINE __declspec(noinline)
#else
#define YKRT_NOINLINE
#endif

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
    YK_TYPE_RANGE = 16,
    YK_TYPE_NATIVE_WRAPPER = 17,
    YK_TYPE_ANYREF = 18,
    YK_TYPE_INTERFACE = 19,
    YK_TYPE_CLASS = 20,
    YK_TYPE_ENUM = 21,
    YK_TYPE_ENUM_TAG = 22,
    YK_TYPE_NULLABLE_VALUE = 23,
    YK_TYPE_CLOSURE = 24
} YkTypeKind;

/* 公共动态类型与 AnyRef 虚表槽位常量（与编译器哈希一致） */
#define YK_STRING_TYPE_ID 0x58B4B3ECD4EB6238ULL
#define YK_ANYREF_TYPE_ID 0x47C32D9C7E3804FAULL
#define YK_CLOSURE_TYPE_ID 0x594B5F434C4F5352ULL
#define YK_VSLOT_TO_STRING 0x594B5F56545F5453ULL
#define YK_VSLOT_HASH_CODE 0x594B5F56545F4843ULL
#define YK_VSLOT_EQUALS 0x594B5F56545F4551ULL

typedef void (*YkModuleInitFn)(YkSpace* space, void* globals);
typedef void (*YkAotFuncFn)(YkSpace* space, void* args, void* ret);
typedef void (*YkClosureEntryFn)(YkSpace* space, void* env, void* vm_ctx, const void* args, void* ret);

typedef struct YkVTableEntry {
    uint64_t slot_hash;
    YkAotFuncFn aot_fn;
    uint32_t vm_func_idx;
    uint32_t reserved;
} YkVTableEntry;

typedef struct YkTypeDesc YkTypeDesc;

typedef struct YkGcSubField {
    uint32_t offset;
    uint32_t count;
    uint32_t stride;
    const YkTypeDesc* desc;
} YkGcSubField;

typedef struct YkEnumVariantGcDesc {
    uint32_t ref_offset_count;
    const uint32_t* ref_offsets;
    uint32_t sub_field_count;
    const YkGcSubField* sub_fields;
} YkEnumVariantGcDesc;

/* 运行时类型描述（GC、动态分派与类型元数据共用） */
struct YkTypeDesc {
    uint64_t type_id;
    const char* name;
    YkTypeKind kind;
    uint32_t size;
    uint32_t align;
    uint32_t ref_offset_count;
    const uint32_t* ref_offsets;
    uint32_t heap_size;
    uint32_t heap_align;
    uint32_t interface_count;
    const uint64_t* interface_ids;
    uint32_t vtable_count;
    const YkVTableEntry* vtable;
    void* vm_module;
    uint32_t sub_field_count;
    const YkGcSubField* sub_fields;
    uint32_t nullable_has_offset;
    uint32_t elem_stride;
    uint32_t array_len;
    const YkTypeDesc* elem_desc;
    uint32_t enum_variant_count;
    const YkEnumVariantGcDesc* enum_variants;
};

/* GC 堆对象头（16 字节：desc_and_mark 低 2 位存放 GC 标记，高位存放对齐的 YkTypeDesc*） */
typedef struct YkObjHeader {
    uintptr_t desc_and_mark;
    struct YkObjHeader* gc_next;
} YkObjHeader;

/* 不可变字符串对象（UTF-8 合法序列 + 末尾额外 '\0'） */
struct YkString {
    YkObjHeader header;
    uint32_t byte_len;
    char data[1];
};

/* 源码函数静态描述，供调用栈打印使用 */
typedef struct YkFuncInfo {
    const char* name;
    const char* file;
} YkFuncInfo;

typedef struct YkTypedRoot {
    void* ptr;
    const YkTypeDesc* desc;
} YkTypedRoot;

/* 统一调用栈帧（AOT 与解释器共用同一条空间调用链 `YkSpace::top_frame`，兼作 Shadow Stack） */
typedef struct YkFrame {
    struct YkFrame* prev;
    const YkFuncInfo* fn;
    int32_t line;
    uint32_t nroots;
    void** roots;
    uint32_t ntyped_roots;
    const YkTypedRoot* typed_roots;
} YkFrame;

typedef struct YkExportFuncDesc {
    const char* name;
    YkAotFuncFn entry;
    YkValueKind ret_kind;
    uint32_t param_count;
} YkExportFuncDesc;

typedef enum YkSingletonState {
    YK_SINGLETON_UNINIT = 0,
    YK_SINGLETON_INITIALIZING = 1,
    YK_SINGLETON_READY = 2,
    YK_SINGLETON_FAILED = 3
} YkSingletonState;

typedef struct YkSingletonSlot {
    void* instance;
    const char* name;
    uint8_t state;
} YkSingletonSlot;

typedef struct YkSingletonDesc {
    const char* name;
    YkAotFuncFn init_fn;
} YkSingletonDesc;

struct YkModuleDesc {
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
    uint32_t singleton_count;
    const YkSingletonDesc* singletons;
    uint32_t global_sub_field_count;
    const YkGcSubField* global_sub_fields;
};

/* 仅用于宿主原生资源兜底释放的不透明包装对象（不进入 runtime.h，AnyRef 不可挂 Finalizer） */
typedef void (*YkFinalizerFn)(void* native_ptr);

typedef struct YkNativeWrapper {
    YkObjHeader header;
    void* native_ptr;
    YkFinalizerFn finalizer;
} YkNativeWrapper;

/* 堆分配、原生包装对象与字符串运行时支持接口 */
void* yk_alloc(YkSpace* space, const YkTypeDesc* type_desc, size_t size);
YkNativeWrapper* yk_native_wrapper_new(YkSpace* space, void* native_ptr, YkFinalizerFn finalizer);
void* yk_native_wrapper_ptr(const YkNativeWrapper* wrapper);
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

/* 引用类型身份哈希、默认 toString 与动态分派、三期类型检查及四期闭包接口 */
struct YkClosure {
    YkObjHeader header;
    uint32_t id_hash;
    uint32_t param_count;
    YkClosureEntryFn entry;
    void* env;
    void* vm_ctx;
};

YkClosure* yk_closure_new(YkSpace* space, YkClosureEntryFn entry, void* env, uint32_t param_count);
void yk_closure_invoke(YkSpace* space, YkClosure* closure, const void* args, void* ret);
int32_t yk_object_identity_hash(YkSpace* space, void* obj);
YkString* yk_default_to_string(YkSpace* space, void* obj);
int32_t yk_is_instance(const void* obj, uint64_t target_type_id);
void* yk_check_cast(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
void* yk_check_cast_nullable(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
const YkVTableEntry* yk_vtable_lookup(const YkObjHeader* obj, uint64_t slot_hash);
void yk_vcall(YkSpace* space, void* obj, uint64_t slot_hash, void* args, void* ret);
YkString* yk_any_to_string(YkSpace* space, void* obj);
int32_t yk_any_hash_code(YkSpace* space, void* obj);
uint8_t yk_any_equals(YkSpace* space, void* a, void* b);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_null_assertion(YkSpace* space);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_cast(YkSpace* space, const char* actual_type_name, const char* target_type_name);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_lateinit(YkSpace* space, const char* prop_name);

/* AOT 与 VM 共同使用的底层运行时支持接口 */
void* yk_space_module_globals(YkSpace* space, uint32_t slot_id);
void* yk_space_singleton_get(YkSpace* space, uint32_t slot_id, uint32_t singleton_idx);
void yk_space_call_native(YkSpace* space, uint32_t slot_id, uint32_t native_idx, void* args, void* ret);
void yk_call_native(YkSpace* space, YkNativeFn fn, void* args, void* ret);
void yk_frame_push(YkSpace* space, YkFrame* frame);
void yk_frame_pop(YkSpace* space, YkFrame* frame);
void yk_check_stack_margin(YkSpace* space, size_t needed_bytes);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_str(YkSpace* space, const YkString* message);

#ifdef __cplusplus
}
#endif

#endif
