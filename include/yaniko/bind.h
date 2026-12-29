#ifndef YANIKO_BIND_H
#define YANIKO_BIND_H

#include "yaniko/runtime.h"

#include <stddef.h>
#include <stdint.h>

/* 规范宿主类型签名字符串常量（使用 YK_SIG_ 前缀，避免与 aot.h 的 YkTypeKind 冲突） */
#define YK_SIG_UNIT "Unit"
#define YK_SIG_NOTHING "Nothing"
#define YK_SIG_BOOL "Boolean"
#define YK_SIG_BOOLEAN "Boolean"
#define YK_SIG_I8 "Byte"
#define YK_SIG_BYTE "Byte"
#define YK_SIG_I16 "Short"
#define YK_SIG_SHORT "Short"
#define YK_SIG_I32 "Int"
#define YK_SIG_INT "Int"
#define YK_SIG_I64 "Long"
#define YK_SIG_LONG "Long"
#define YK_SIG_U8 "UByte"
#define YK_SIG_UBYTE "UByte"
#define YK_SIG_U16 "UShort"
#define YK_SIG_USHORT "UShort"
#define YK_SIG_U32 "UInt"
#define YK_SIG_UINT "UInt"
#define YK_SIG_U64 "ULong"
#define YK_SIG_ULONG "ULong"
#define YK_SIG_NINT "NInt"
#define YK_SIG_NUINT "NUInt"
#define YK_SIG_F32 "Float"
#define YK_SIG_FLOAT "Float"
#define YK_SIG_F64 "Double"
#define YK_SIG_DOUBLE "Double"
#define YK_SIG_CHAR "Char"
#define YK_SIG_STRING "String"
#define YK_SIG_ANYREF "AnyRef"
#define YK_SIG_NATIVE_HANDLE "NativeHandle"

#define YK_BIND_PP_STR_IMPL_(x) #x
#define YK_BIND_PP_STR_(x) YK_BIND_PP_STR_IMPL_(x)

/* 组合类型签名字符串字面量拼接宏 */
#define YK_SIG_NULLABLE(sig_lit) sig_lit "?"
#define YK_SIG_ARRAY(elem_sig_lit) "Array<" elem_sig_lit ">"
#define YK_SIG_INLINE_ARRAY(elem_sig_lit, count_lit) "InlineArray<" elem_sig_lit "," YK_BIND_PP_STR_(count_lit) ">"
#define YK_SIG_FN0(ret_sig_lit) "Fn()->" ret_sig_lit
#define YK_SIG_FN(ret_sig_lit, params_csv_lit) "Fn(" params_csv_lit ")->" ret_sig_lit
#define YK_SIG_NULLABLE_FN0(ret_sig_lit) "(Fn()->" ret_sig_lit ")?"
#define YK_SIG_NULLABLE_FN(ret_sig_lit, params_csv_lit) "(Fn(" params_csv_lit ")->" ret_sig_lit ")?"

/* 定义与 YaniKo 值类型可空 T? 物理布局一致的 C 结构体 { InnerCType value; uint8_t has; } */
#define YK_DEFINE_VALUE_NULLABLE_TYPE(AliasName, InnerCType)                                                                                                                                                                                   \
    typedef struct AliasName {                                                                                                                                                                                                                 \
        InnerCType value;                                                                                                                                                                                                                      \
        uint8_t has;                                                                                                                                                                                                                           \
    } AliasName

#ifdef __cplusplus
extern "C" {
#endif

typedef struct YkBindCtorList {
    uint32_t count;
    const YkHostCtorSpec* items;
} YkBindCtorList;

typedef struct YkBindPropList {
    uint32_t count;
    const YkHostPropSpec* items;
} YkBindPropList;

typedef struct YkBindMethodList {
    uint32_t count;
    const YkHostMethodSpec* items;
} YkBindMethodList;

static inline YkHostTypeSpec yk_bind_make_class_spec(const char* qualified_name, YkBindCtorList ctors, YkBindPropList props, YkBindMethodList methods) {
    YkHostTypeSpec spec = {qualified_name, YK_HOST_TYPE_CLASS, YK_HOST_BIND_CONTRACT_ONLY, (uint32_t)sizeof(void*), (uint32_t)(sizeof(void*)), 0u, NULL, 0u, NULL, ctors.count, ctors.items, props.count, props.items,
                           methods.count,  methods.items};
    return spec;
}

static inline YkHostTypeSpec yk_bind_make_interface_spec(const char* qualified_name, YkBindPropList props, YkBindMethodList methods) {
    YkHostTypeSpec spec = {qualified_name, YK_HOST_TYPE_INTERFACE, YK_HOST_BIND_CONTRACT_ONLY, (uint32_t)sizeof(void*), (uint32_t)(sizeof(void*)), 0u, NULL, 0u, NULL, 0u, NULL, props.count, props.items, methods.count, methods.items};
    return spec;
}

/* 确定性 64 位 FNV-1a 原生资源类型标签生成（恒非零，便于 C11 宿主按资源类型名派生 NativeHandle type_tag） */
static inline uint64_t yk_bind_native_tag(const char* resource_type_name) {
    uint64_t h = 14695981039346656037ULL;
    if (resource_type_name != NULL) {
        while (*resource_type_name != '\0') {
            h ^= (uint64_t)(unsigned char)(*resource_type_name++);
            h *= 1099511628211ULL;
        }
    }
    return (h == 0ULL) ? 1ULL : h;
}

/* 强签名 @Native 函数注册内联辅助 */
static inline YkStatus yk_bind_native_fn0(YkSpace* space, const char* name, YkNativeFn fn, const char* return_type) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_space_bind_native(space, name, fn, &sig);
}

static inline YkStatus yk_bind_native_fn(YkSpace* space, const char* name, YkNativeFn fn, const char* return_type, uint32_t param_count, const char* const* param_types) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_space_bind_native(space, name, fn, &sig);
}

/* @Native val 注入与同模块延迟构造计划内联辅助 */
static inline YkStatus yk_bind_provide_val(YkSpace* space, const char* name, const char* type_sig, const void* value_ptr, size_t value_size) {
    return yk_space_provide_val(space, name, type_sig, value_ptr, value_size);
}

static inline YkStatus yk_bind_provide_bool(YkSpace* space, const char* name, int value) {
    uint8_t b = (value != 0) ? 1u : 0u;
    return yk_space_provide_val(space, name, YK_SIG_BOOL, &b, sizeof(b));
}

static inline YkStatus yk_bind_provide_i32(YkSpace* space, const char* name, int32_t value) {
    return yk_space_provide_val(space, name, YK_SIG_INT, &value, sizeof(value));
}

static inline YkStatus yk_bind_provide_i64(YkSpace* space, const char* name, int64_t value) {
    return yk_space_provide_val(space, name, YK_SIG_LONG, &value, sizeof(value));
}

static inline YkStatus yk_bind_provide_f32(YkSpace* space, const char* name, float value) {
    return yk_space_provide_val(space, name, YK_SIG_FLOAT, &value, sizeof(value));
}

static inline YkStatus yk_bind_provide_f64(YkSpace* space, const char* name, double value) {
    return yk_space_provide_val(space, name, YK_SIG_DOUBLE, &value, sizeof(value));
}

static inline YkStatus yk_bind_provide_cstr(YkSpace* space, const char* name, const char* utf8_cstr) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YkString* s = yk_string_from_cstr(space, (utf8_cstr != NULL) ? utf8_cstr : "");
    if (s == NULL) {
        return YK_ERR_OOM;
    }
    return yk_space_provide_ref(space, name, YK_SIG_STRING, s);
}

static inline YkStatus yk_bind_provide_ref(YkSpace* space, const char* name, const char* type_sig, void* obj) {
    return yk_space_provide_ref(space, name, type_sig, obj);
}

static inline YkStatus yk_bind_provide_construct0(YkSpace* space, const char* name, const char* qualified_type_name) {
    return yk_space_provide_construct(space, name, qualified_type_name, 0u, NULL);
}

static inline YkStatus yk_bind_provide_construct(YkSpace* space, const char* name, const char* qualified_type_name, uint32_t arg_count, const YkHostArg* args) {
    return yk_space_provide_construct(space, name, qualified_type_name, arg_count, args);
}

/* 合法实例构造、公开属性读写与公开方法调用内联辅助 */
static inline YkStatus yk_bind_construct0(YkSpace* space, const char* qualified_type_name, void* out_result) {
    return yk_space_construct(space, qualified_type_name, 0u, NULL, NULL, out_result);
}

static inline YkStatus yk_bind_construct(YkSpace* space, const char* qualified_type_name, uint32_t param_count, const char* const* param_types, void* args, void* out_result) {
    return yk_space_construct(space, qualified_type_name, param_count, param_types, args, out_result);
}

static inline YkStatus yk_bind_get_prop(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, const char* expected_type_sig, void* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, expected_type_sig, out_val);
}

static inline YkStatus yk_bind_get_prop_i32(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, int32_t* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_INT, out_val);
}

static inline YkStatus yk_bind_get_prop_i64(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, int64_t* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_LONG, out_val);
}

static inline YkStatus yk_bind_get_prop_f32(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, float* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_FLOAT, out_val);
}

static inline YkStatus yk_bind_get_prop_f64(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, double* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_DOUBLE, out_val);
}

static inline YkStatus yk_bind_get_prop_bool(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, uint8_t* out_val) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_BOOL, out_val);
}

static inline YkStatus yk_bind_get_prop_str(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, YkString** out_str) {
    return yk_space_get_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_STRING, out_str);
}

static inline YkStatus yk_bind_set_prop(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, const char* expected_type_sig, const void* in_val) {
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, expected_type_sig, in_val);
}

static inline YkStatus yk_bind_set_prop_i32(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, int32_t in_val) {
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_INT, &in_val);
}

static inline YkStatus yk_bind_set_prop_i64(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, int64_t in_val) {
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_LONG, &in_val);
}

static inline YkStatus yk_bind_set_prop_f32(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, float in_val) {
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_FLOAT, &in_val);
}

static inline YkStatus yk_bind_set_prop_f64(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, double in_val) {
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_DOUBLE, &in_val);
}

static inline YkStatus yk_bind_set_prop_bool(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, int in_val) {
    uint8_t b = (in_val != 0) ? 1u : 0u;
    return yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_BOOL, &b);
}

static inline YkStatus yk_bind_set_prop_cstr(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, const char* utf8_cstr) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    /* 字符串分配只会因线程门禁或清理期重入而返回 NULL */
    YkString* s = yk_string_from_cstr(space, (utf8_cstr != NULL) ? utf8_cstr : "");
    if (s == NULL) {
        return YK_ERR_DENIED;
    }
    YkStatus st = yk_root_add(space, s);
    if (st != YK_OK) {
        return st;
    }
    st = yk_space_set_prop(space, qualified_type_name, instance_or_value, prop_name, YK_SIG_STRING, &s);
    YkStatus rst = yk_root_remove(space, s);
    return (st != YK_OK) ? st : rst;
}

static inline YkStatus yk_bind_call_method0(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* method_name, const char* expected_ret_type, void* out_ret) {
    return yk_space_call_method(space, qualified_type_name, instance_or_value, method_name, 0u, NULL, expected_ret_type, NULL, out_ret);
}

static inline YkStatus yk_bind_call_method(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* method_name, uint32_t param_count, const char* const* param_types, const char* expected_ret_type, void* args,
                                           void* out_ret) {
    return yk_space_call_method(space, qualified_type_name, instance_or_value, method_name, param_count, param_types, expected_ret_type, args, out_ret);
}

/* NativeHandle、纯值数组与宿主闭包 C11 内联辅助 */
static inline YkNativeHandle* yk_bind_native_handle_new(YkSpace* space, uint64_t type_tag, void* native_ptr, YkFinalizerFn finalizer) {
    return yk_native_handle_new(space, type_tag, native_ptr, finalizer);
}

/* 借用或夺取原生指针：被门禁拒绝、句柄不属于该空间或类型标识不符时返回对应状态且输出为 NULL */
static inline YkStatus yk_bind_native_handle_get(YkSpace* space, const YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr) {
    return yk_native_handle_get(space, handle, expected_type_tag, out_native_ptr);
}

static inline YkStatus yk_bind_native_handle_take(YkSpace* space, YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr) {
    return yk_native_handle_take(space, handle, expected_type_tag, out_native_ptr);
}

static inline const void* yk_bind_array_elements_ro(YkSpace* space, const YkArray* arr, const char* elem_type_sig, size_t elem_size, size_t* out_count) {
    size_t byte_len = 0u;
    const void* data = yk_array_data_ro(space, arr, elem_type_sig, &byte_len);
    if (out_count != NULL) {
        *out_count = (data != NULL && elem_size > 0u) ? (byte_len / elem_size) : 0u;
    }
    return data;
}

static inline void* yk_bind_array_elements_mut(YkSpace* space, YkArray* arr, const char* elem_type_sig, size_t elem_size, size_t* out_count) {
    size_t byte_len = 0u;
    void* data = yk_array_data_mut(space, arr, elem_type_sig, &byte_len);
    if (out_count != NULL) {
        *out_count = (data != NULL && elem_size > 0u) ? (byte_len / elem_size) : 0u;
    }
    return data;
}

static inline YkStatus yk_bind_host_closure0(YkSpace* space, const char* return_type, YkHostClosureFn fn, void* user_data, YkHostCleanupFn cleanup, uint32_t captured_ref_count, void* const* captured_refs, YkClosure** out_closure) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_closure_from_host(space, &sig, fn, user_data, cleanup, captured_ref_count, captured_refs, out_closure);
}

static inline YkStatus yk_bind_host_closure(YkSpace* space, const char* return_type, uint32_t param_count, const char* const* param_types, YkHostClosureFn fn, void* user_data, YkHostCleanupFn cleanup, uint32_t captured_ref_count,
                                            void* const* captured_refs, YkClosure** out_closure) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_closure_from_host(space, &sig, fn, user_data, cleanup, captured_ref_count, captured_refs, out_closure);
}

/* 顶层公开函数显式句柄解析、一次性强签名调用、隐式契约解绑与强签名闭包调用内联辅助（B8-7） */
static inline YkStatus yk_bind_resolve_func0(YkSpace* space, const char* module_name, const char* func_name, const char* return_type, YkFuncHandle** out_handle) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_space_resolve_func(space, module_name, func_name, &sig, out_handle);
}

static inline YkStatus yk_bind_resolve_func(YkSpace* space, const char* module_name, const char* func_name, const char* return_type, uint32_t param_count, const char* const* param_types, YkFuncHandle** out_handle) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_space_resolve_func(space, module_name, func_name, &sig, out_handle);
}

static inline YkStatus yk_bind_call_func0(YkSpace* space, const char* module_name, const char* func_name, const char* return_type, void* out_ret) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_space_call(space, module_name, func_name, &sig, NULL, out_ret);
}

static inline YkStatus yk_bind_call_func(YkSpace* space, const char* module_name, const char* func_name, const char* return_type, uint32_t param_count, const char* const* param_types, void* args, void* out_ret) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_space_call(space, module_name, func_name, &sig, args, out_ret);
}

static inline YkStatus yk_bind_unbind_call0(YkSpace* space, const char* module_name, const char* func_name, const char* return_type) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_space_unbind_call(space, module_name, func_name, &sig);
}

static inline YkStatus yk_bind_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const char* return_type, uint32_t param_count, const char* const* param_types) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_space_unbind_call(space, module_name, func_name, &sig);
}

static inline YkStatus yk_bind_closure_call0(YkSpace* space, YkClosure* closure, const char* return_type, void* out_ret) {
    YkHostFuncSig sig = {0u, 0u, NULL, return_type};
    return yk_closure_call(space, closure, &sig, NULL, out_ret);
}

static inline YkStatus yk_bind_closure_call(YkSpace* space, YkClosure* closure, const char* return_type, uint32_t param_count, const char* const* param_types, void* args, void* out_ret) {
    YkHostFuncSig sig = {0u, param_count, param_types, return_type};
    return yk_closure_call(space, closure, &sig, args, out_ret);
}

#ifdef __cplusplus
}
#endif

/* 通用强类型转换辅助宏（C11 与 C++ 均可使用） */
#define YK_ARG_VAL(type_sig_str, lvalue_var) yk_host_arg_value((type_sig_str), &(lvalue_var), sizeof(lvalue_var))
#define YK_ARG_CSTR(cstr) yk_host_arg_cstr(cstr)
#define YK_ARG_UTF8(utf8_ptr, byte_len) yk_host_arg_utf8((utf8_ptr), (byte_len))
#define YK_ARG_REF(type_sig_str, obj_ptr) yk_host_arg_ref((type_sig_str), (obj_ptr))

#define YK_PROVIDE_VAL(space, name_str, type_sig_str, lvalue_var) yk_space_provide_val((space), (name_str), (type_sig_str), &(lvalue_var), sizeof(lvalue_var))

#define YK_NATIVE_HANDLE_GET(space, handle, expected_tag, out_native_ptr) yk_native_handle_get((space), (handle), (expected_tag), (out_native_ptr))
#define YK_NATIVE_HANDLE_TAKE(space, handle, expected_tag, out_native_ptr) yk_native_handle_take((space), (handle), (expected_tag), (out_native_ptr))

#define YK_ARRAY_NEW_VALUES(space, elem_sig_str, length_val, init_ptr, out_arr_ptr) yk_array_new_values((space), (elem_sig_str), (int32_t)(length_val), (init_ptr), (out_arr_ptr))
#define YK_ARRAY_DATA_RO(ElemCType, space, arr, elem_sig_str, out_count_ptr) ((const ElemCType*)yk_bind_array_elements_ro((space), (arr), (elem_sig_str), sizeof(ElemCType), (out_count_ptr)))
#define YK_ARRAY_DATA_MUT(ElemCType, space, arr, elem_sig_str, out_count_ptr) ((ElemCType*)yk_bind_array_elements_mut((space), (arr), (elem_sig_str), sizeof(ElemCType), (out_count_ptr)))

#if !defined(__cplusplus)

/* 纯标准 C11 _Generic 基础标量/指针字段对齐推导（不依赖 GNU _Alignof(expr) 扩展） */
#define YK_BIND_ALIGNOF_EXPR_(expr)                                                                                                                                                                                                            \
    _Generic((expr),                                                                                                                                                                                                                           \
        _Bool: _Alignof(_Bool),                                                                                                                                                                                                                \
        char: _Alignof(char),                                                                                                                                                                                                                  \
        signed char: _Alignof(signed char),                                                                                                                                                                                                    \
        unsigned char: _Alignof(unsigned char),                                                                                                                                                                                                \
        short: _Alignof(short),                                                                                                                                                                                                                \
        unsigned short: _Alignof(unsigned short),                                                                                                                                                                                              \
        int: _Alignof(int),                                                                                                                                                                                                                    \
        unsigned int: _Alignof(unsigned int),                                                                                                                                                                                                  \
        long: _Alignof(long),                                                                                                                                                                                                                  \
        unsigned long: _Alignof(unsigned long),                                                                                                                                                                                                \
        long long: _Alignof(long long),                                                                                                                                                                                                        \
        unsigned long long: _Alignof(unsigned long long),                                                                                                                                                                                      \
        float: _Alignof(float),                                                                                                                                                                                                                \
        double: _Alignof(double),                                                                                                                                                                                                              \
        void*: _Alignof(void*),                                                                                                                                                                                                                \
        const void*: _Alignof(const void*),                                                                                                                                                                                                    \
        char*: _Alignof(char*),                                                                                                                                                                                                                \
        const char*: _Alignof(const char*),                                                                                                                                                                                                    \
        YkString*: _Alignof(YkString*),                                                                                                                                                                                                        \
        const YkString*: _Alignof(const YkString*),                                                                                                                                                                                            \
        YkClosure*: _Alignof(YkClosure*),                                                                                                                                                                                                      \
        YkNativeHandle*: _Alignof(YkNativeHandle*),                                                                                                                                                                                            \
        const YkNativeHandle*: _Alignof(const YkNativeHandle*),                                                                                                                                                                                \
        YkArray*: _Alignof(YkArray*),                                                                                                                                                                                                          \
        const YkArray*: _Alignof(const YkArray*),                                                                                                                                                                                              \
        YkFuncHandle*: _Alignof(YkFuncHandle*),                                                                                                                                                                                                \
        const YkFuncHandle*: _Alignof(const YkFuncHandle*))

/* C11 struct / enum 字段声明式描述宏（嵌套自定义 struct / enum / 数组字段请使用 YK_FIELD_T 或 YK_FIELD_STRUCT） */
#define YK_FIELD(CStruct, member, type_sig_str) {#member, (type_sig_str), (uint32_t)offsetof(CStruct, member), (uint32_t)sizeof(((CStruct*)0)->member), (uint32_t)YK_BIND_ALIGNOF_EXPR_(((CStruct*)0)->member)}

#define YK_FIELD_T(CStruct, FieldCType, member, type_sig_str) {#member, (type_sig_str), (uint32_t)offsetof(CStruct, member), (uint32_t)sizeof(((CStruct*)0)->member), (uint32_t)_Alignof(FieldCType)}

#define YK_FIELD_STRUCT(CStruct, MemberStruct, member, type_sig_str) YK_FIELD_T(CStruct, MemberStruct, member, type_sig_str)

#define YK_FIELD_NAMED(CStruct, FieldCType, member_path, yk_field_name_str, type_sig_str)                                                                                                                                                      \
    {(yk_field_name_str), (type_sig_str), (uint32_t)offsetof(CStruct, member_path), (uint32_t)sizeof(((CStruct*)0)->member_path), (uint32_t)_Alignof(FieldCType)}

/* 定义宿主既有 C struct 布局契约（同时生成 spec_ident##_fields 数组与 YkHostTypeSpec spec_ident） */
#define YK_DEFINE_STRUCT(spec_ident, CStruct, qualified_name_str, ...)                                                                                                                                                                         \
    const YkHostFieldSpec spec_ident##_fields[] = {__VA_ARGS__};                                                                                                                                                                               \
    const YkHostTypeSpec spec_ident = {(qualified_name_str),                                                                                                                                                                                   \
                                       YK_HOST_TYPE_STRUCT,                                                                                                                                                                                    \
                                       YK_HOST_BIND_RAW_LAYOUT,                                                                                                                                                                                \
                                       (uint32_t)sizeof(CStruct),                                                                                                                                                                              \
                                       (uint32_t)_Alignof(CStruct),                                                                                                                                                                            \
                                       (uint32_t)(sizeof(spec_ident##_fields) / sizeof(spec_ident##_fields[0])),                                                                                                                               \
                                       spec_ident##_fields,                                                                                                                                                                                    \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL}

/* C11 无载荷与带载荷 enum 变体与类型契约宏 */
#define YK_ENUM_VARIANT0(name_str, ordinal_val) {(name_str), (uint32_t)(ordinal_val), 0u, NULL}

#define YK_ENUM_VARIANT(name_str, ordinal_val, fields_array_ident) {(name_str), (uint32_t)(ordinal_val), (uint32_t)(sizeof(fields_array_ident) / sizeof((fields_array_ident)[0])), (fields_array_ident)}

#define YK_ENUM_VARIANT_INL(name_str, ordinal_val, ...)                                                                                                                                                                                        \
    {                                                                                                                                                                                                                                          \
        (name_str), (uint32_t)(ordinal_val), (uint32_t)(sizeof((const YkHostFieldSpec[]){__VA_ARGS__}) / sizeof(YkHostFieldSpec)), (const YkHostFieldSpec[]) {                                                                                 \
            __VA_ARGS__                                                                                                                                                                                                                        \
        }                                                                                                                                                                                                                                      \
    }

#define YK_ENUM_PAYLOAD_FIELD(CEnumStruct, member_path, yk_field_name_str, type_sig_str)                                                                                                                                                       \
    {(yk_field_name_str), (type_sig_str), (uint32_t)offsetof(CEnumStruct, member_path), (uint32_t)sizeof(((CEnumStruct*)0)->member_path), (uint32_t)YK_BIND_ALIGNOF_EXPR_(((CEnumStruct*)0)->member_path)}

#define YK_ENUM_PAYLOAD_FIELD_T(CEnumStruct, FieldCType, member_path, yk_field_name_str, type_sig_str) YK_FIELD_NAMED(CEnumStruct, FieldCType, member_path, yk_field_name_str, type_sig_str)

#define YK_DEFINE_PAYLOADLESS_ENUM(spec_ident, CEnum, qualified_name_str, ...)                                                                                                                                                                 \
    const YkHostEnumVariantSpec spec_ident##_variants[] = {__VA_ARGS__};                                                                                                                                                                       \
    const YkHostTypeSpec spec_ident = {(qualified_name_str),                                                                                                                                                                                   \
                                       YK_HOST_TYPE_ENUM,                                                                                                                                                                                      \
                                       YK_HOST_BIND_RAW_LAYOUT,                                                                                                                                                                                \
                                       (uint32_t)sizeof(CEnum),                                                                                                                                                                                \
                                       (uint32_t)_Alignof(CEnum),                                                                                                                                                                              \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       (uint32_t)(sizeof(spec_ident##_variants) / sizeof(spec_ident##_variants[0])),                                                                                                                           \
                                       spec_ident##_variants,                                                                                                                                                                                  \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL}

#define YK_DEFINE_ENUM(spec_ident, CEnumStruct, qualified_name_str, ...) YK_DEFINE_PAYLOADLESS_ENUM(spec_ident, CEnumStruct, qualified_name_str, __VA_ARGS__)

/* C11 public class / interface 构造器、属性与方法声明式契约宏（严格区分 0 参数宏，零空可变参 UB） */
#define YK_CTOR0() {0u, NULL}
#define YK_CTOR(...)                                                                                                                                                                                                                           \
    {                                                                                                                                                                                                                                          \
        (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]) {                                                                                                                                  \
            __VA_ARGS__                                                                                                                                                                                                                        \
        }                                                                                                                                                                                                                                      \
    }

#define YK_PROP_RO(name_str, type_sig_str) {(name_str), (type_sig_str), 0u}
#define YK_PROP_RW(name_str, type_sig_str) {(name_str), (type_sig_str), 1u}

#define YK_METHOD0(name_str, ret_sig_str) {(name_str), 0u, NULL, (ret_sig_str)}
#define YK_METHOD(name_str, ret_sig_str, ...) {(name_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (ret_sig_str)}

#define YK_NO_CTORS ((YkBindCtorList){0u, NULL})
#define YK_CTORS(...) ((YkBindCtorList){(uint32_t)(sizeof((const YkHostCtorSpec[]){__VA_ARGS__}) / sizeof(YkHostCtorSpec)), (const YkHostCtorSpec[]){__VA_ARGS__}})

#define YK_NO_PROPS ((YkBindPropList){0u, NULL})
#define YK_PROPS(...) ((YkBindPropList){(uint32_t)(sizeof((const YkHostPropSpec[]){__VA_ARGS__}) / sizeof(YkHostPropSpec)), (const YkHostPropSpec[]){__VA_ARGS__}})

#define YK_NO_METHODS ((YkBindMethodList){0u, NULL})
#define YK_METHODS(...) ((YkBindMethodList){(uint32_t)(sizeof((const YkHostMethodSpec[]){__VA_ARGS__}) / sizeof(YkHostMethodSpec)), (const YkHostMethodSpec[]){__VA_ARGS__}})

#define YK_DEFINE_CLASS_EX(spec_ident, qualified_name_str, ctor_count_val, ctors_ptr, prop_count_val, props_ptr, method_count_val, methods_ptr)                                                                                                \
    const YkHostTypeSpec spec_ident = {(qualified_name_str),                                                                                                                                                                                   \
                                       YK_HOST_TYPE_CLASS,                                                                                                                                                                                     \
                                       YK_HOST_BIND_CONTRACT_ONLY,                                                                                                                                                                             \
                                       (uint32_t)sizeof(void*),                                                                                                                                                                                \
                                       (uint32_t)_Alignof(void*),                                                                                                                                                                              \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       0u,                                                                                                                                                                                                     \
                                       NULL,                                                                                                                                                                                                   \
                                       (uint32_t)(ctor_count_val),                                                                                                                                                                             \
                                       (ctors_ptr),                                                                                                                                                                                            \
                                       (uint32_t)(prop_count_val),                                                                                                                                                                             \
                                       (props_ptr),                                                                                                                                                                                            \
                                       (uint32_t)(method_count_val),                                                                                                                                                                           \
                                       (methods_ptr)}

#define YK_DEFINE_CLASS(spec_ident, qualified_name_str, ctors_list, props_list, methods_list) const YkHostTypeSpec spec_ident = yk_bind_make_class_spec((qualified_name_str), (ctors_list), (props_list), (methods_list))

#define YK_DEFINE_INTERFACE(spec_ident, qualified_name_str, props_list, methods_list) const YkHostTypeSpec spec_ident = yk_bind_make_interface_spec((qualified_name_str), (props_list), (methods_list))

/* 挂起任务、闭包与绑定复用同一强签名。复合字面量的地址仅借给本次调用 */
#define YK_FUNC_SIG0(ret) (&(const YkHostFuncSig){0u, 0u, NULL, (ret)})
#define YK_FUNC_SIG(ret, ...) (&(const YkHostFuncSig){0u, (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (ret)})
#define YK_START_TASK0(space, module, name, ret, out_task) yk_space_start_task((space), (module), (name), YK_FUNC_SIG0(ret), NULL, 0u, (out_task))
#define YK_START_TASK(space, module, name, ret, args_lvalue, out_task, ...) yk_space_start_task((space), (module), (name), YK_FUNC_SIG(ret, __VA_ARGS__), &(args_lvalue), sizeof(args_lvalue), (out_task))
#define YK_START_CLOSURE0(space, closure, ret, out_task) yk_closure_start((space), (closure), YK_FUNC_SIG0(ret), NULL, 0u, (out_task))
#define YK_START_CLOSURE(space, closure, ret, args_lvalue, out_task, ...) yk_closure_start((space), (closure), YK_FUNC_SIG(ret, __VA_ARGS__), &(args_lvalue), sizeof(args_lvalue), (out_task))

/* C11 强签名 @Native 函数绑定、延迟构造提供、实例构造、方法调用与宿主闭包复合字面量便利宏 */
#define YK_BIND_NATIVE_FN0(space, name_str, fn_ptr, ret_sig_str) yk_bind_native_fn0((space), (name_str), (fn_ptr), (ret_sig_str))

#define YK_BIND_NATIVE_FN(space, name_str, fn_ptr, ret_sig_str, ...)                                                                                                                                                                           \
    yk_bind_native_fn((space), (name_str), (fn_ptr), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__})

#define YK_PROVIDE_CONSTRUCT0(space, name_str, qualified_type_name_str) yk_bind_provide_construct0((space), (name_str), (qualified_type_name_str))

#define YK_PROVIDE_CONSTRUCT(space, name_str, qualified_type_name_str, ...)                                                                                                                                                                    \
    yk_bind_provide_construct((space), (name_str), (qualified_type_name_str), (uint32_t)(sizeof((const YkHostArg[]){__VA_ARGS__}) / sizeof(YkHostArg)), (const YkHostArg[]){__VA_ARGS__})

#define YK_CONSTRUCT0(space, qualified_type_name_str, out_result_ptr) yk_bind_construct0((space), (qualified_type_name_str), (out_result_ptr))

#define YK_CONSTRUCT(space, qualified_type_name_str, args_ptr, out_result_ptr, ...)                                                                                                                                                            \
    yk_bind_construct((space), (qualified_type_name_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (args_ptr), (out_result_ptr))

#define YK_CALL_METHOD0(space, qualified_type_name_str, instance_or_value_ptr, method_name_str, expected_ret_sig_str, out_ret_ptr)                                                                                                             \
    yk_bind_call_method0((space), (qualified_type_name_str), (instance_or_value_ptr), (method_name_str), (expected_ret_sig_str), (out_ret_ptr))

#define YK_CALL_METHOD(space, qualified_type_name_str, instance_or_value_ptr, method_name_str, expected_ret_sig_str, args_ptr, out_ret_ptr, ...)                                                                                               \
    yk_bind_call_method((space), (qualified_type_name_str), (instance_or_value_ptr), (method_name_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__},                      \
                        (expected_ret_sig_str), (args_ptr), (out_ret_ptr))

#define YK_HOST_CLOSURE0(space, fn_ptr, user_data_ptr, cleanup_fn, captured_ref_count, captured_refs_ptr, out_closure_ptr, ret_sig_str)                                                                                                        \
    yk_bind_host_closure0((space), (ret_sig_str), (fn_ptr), (user_data_ptr), (cleanup_fn), (captured_ref_count), (captured_refs_ptr), (out_closure_ptr))

#define YK_HOST_CLOSURE(space, fn_ptr, user_data_ptr, cleanup_fn, captured_ref_count, captured_refs_ptr, out_closure_ptr, ret_sig_str, ...)                                                                                                    \
    yk_bind_host_closure((space), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (fn_ptr), (user_data_ptr), (cleanup_fn), (captured_ref_count),              \
                         (captured_refs_ptr), (out_closure_ptr))

#define YK_RESOLVE_FUNC0(space, module_name_str, func_name_str, ret_sig_str, out_handle_ptr) yk_bind_resolve_func0((space), (module_name_str), (func_name_str), (ret_sig_str), (out_handle_ptr))

#define YK_RESOLVE_FUNC(space, module_name_str, func_name_str, ret_sig_str, out_handle_ptr, ...)                                                                                                                                               \
    yk_bind_resolve_func((space), (module_name_str), (func_name_str), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (out_handle_ptr))

#define YK_CALL_FUNC0(space, module_name_str, func_name_str, ret_sig_str, out_ret_ptr) yk_bind_call_func0((space), (module_name_str), (func_name_str), (ret_sig_str), (out_ret_ptr))

#define YK_CALL_FUNC(space, module_name_str, func_name_str, ret_sig_str, args_ptr, out_ret_ptr, ...)                                                                                                                                           \
    yk_bind_call_func((space), (module_name_str), (func_name_str), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (args_ptr), (out_ret_ptr))

#define YK_UNBIND_CALL0(space, module_name_str, func_name_str, ret_sig_str) yk_bind_unbind_call0((space), (module_name_str), (func_name_str), (ret_sig_str))

#define YK_UNBIND_CALL(space, module_name_str, func_name_str, ret_sig_str, ...)                                                                                                                                                                \
    yk_bind_unbind_call((space), (module_name_str), (func_name_str), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__})

#define YK_CLOSURE_CALL0(space, closure_ptr, ret_sig_str, out_ret_ptr) yk_bind_closure_call0((space), (closure_ptr), (ret_sig_str), (out_ret_ptr))

#define YK_CLOSURE_CALL(space, closure_ptr, ret_sig_str, args_ptr, out_ret_ptr, ...)                                                                                                                                                           \
    yk_bind_closure_call((space), (closure_ptr), (ret_sig_str), (uint32_t)(sizeof((const char* const[]){__VA_ARGS__}) / sizeof(const char*)), (const char* const[]){__VA_ARGS__}, (args_ptr), (out_ret_ptr))

#endif /* !defined(__cplusplus) */

#endif /* YANIKO_BIND_H */
