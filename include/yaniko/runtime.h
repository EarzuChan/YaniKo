#ifndef YANIKO_RUNTIME_H
#define YANIKO_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef YK_M6EX2
/* 私有实验标记，禁止与正式工具链混装 */
#define YK_RUNTIME_ABI_VERSION 0x4D360002u
#define YK_BYTECODE_MAJOR_VERSION 0x4D59u
#else
#define YK_RUNTIME_ABI_VERSION 29u
#define YK_BYTECODE_MAJOR_VERSION 12u
#endif
#define YK_YKLIB_FORMAT_VERSION 1u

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
typedef struct YkNativeHandle YkNativeHandle;
typedef struct YkArray YkArray;
typedef struct YkValueRoot YkValueRoot;
typedef struct YkFuncHandle YkFuncHandle;

/* panic 钩子收到的源码级栈帧条目 */
typedef struct YkStackFrameInfo {
    const char* func_name;
    const char* file;
    int32_t line;
} YkStackFrameInfo;

typedef void (*YkPanicHookFn)(YkSpace* space, const char* message, const YkStackFrameInfo* frames, uint32_t frame_count, void* user_data);
typedef void (*YkNativeFn)(YkSpace* space, void* args, void* ret);
typedef void (*YkFinalizerFn)(void* native_ptr);
typedef void (*YkHostClosureFn)(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret);
typedef void (*YkHostCleanupFn)(void* user_data);
typedef void (*YkNativeExFn)(YkSpace* space, void* user_data, void* args, void* ret);

/* 空间生命周期与配置 */
/*
 * 空间线程门禁：空间被固定到其他线程时，修改配置、绑定、提供项、外部能力与搜索目录、GC 根、复合值根、触发 GC、
 * 分配对象、借用或夺取对象、装载、替换、调用或销毁空间的入口一律返回 YK_ERR_DENIED，且不改写 last_error 与任何空间状态；
 * 返回指针的分配或借用入口返回 NULL，yk_gc_step 返回 -1。门禁先于参数检查，传入非法参数被拒绝时同样不改写 last_error；
 * 其他线程正在该空间内执行时进入会终止进程。同线程重入、解除固定后的空闲迁移与 NativeCallback 注册线程约束不变；
 * 对象级入口（显式根、NativeHandle、复合值根）只接受属于该空间的对象，其他空间的对象返回 YK_ERR_INVALID_ARG；
 * Finalizer 与宿主 cleanup 回调（宿主上下文、带载荷原生绑定与宿主闭包的清理）期间拒绝重入，修改类入口返回 YK_ERR_DENIED；
 * 宿主 cleanup 中只允许 yk_root_remove、yk_value_root_destroy 与 yk_func_handle_release 释放先前持有的资源，Finalizer 中这些释放入口同样被拒绝
 */
YkSpace* yk_space_create(void);
YkStatus yk_space_destroy(YkSpace* space);
const char* yk_space_last_error(const YkSpace* space);
YkStatus yk_space_set_panic_hook(YkSpace* space, YkPanicHookFn hook, void* user_data);

/* 设置与查询空间内 VM 最大调用帧深度（传 0 恢复默认值 16384） */
YkStatus yk_space_set_vm_max_frames(YkSpace* space, uint32_t max_frames);
uint32_t yk_space_get_vm_max_frames(const YkSpace* space);

/* 空间级 @External 能力开关（新建空间默认禁用）与外部 DLL 搜索目录 */
YkStatus yk_space_set_external_enabled(YkSpace* space, int enabled);
int yk_space_get_external_enabled(const YkSpace* space);
YkStatus yk_space_add_external_search_dir(YkSpace* space, const char* dir_utf8);

/* 可选空间 OS 线程固定（固定后拒绝其他线程进入或解绑空间） */
YkStatus yk_space_pin_current_thread(YkSpace* space);
YkStatus yk_space_unpin_thread(YkSpace* space);
uint32_t yk_space_get_pinned_thread_id(const YkSpace* space);

/* 宿主类型契约种类与注册选项位标志 */
typedef enum YkHostTypeKind {
    YK_HOST_TYPE_STRUCT = 1,
    YK_HOST_TYPE_ENUM = 2,
    YK_HOST_TYPE_CLASS = 3,
    YK_HOST_TYPE_INTERFACE = 4
} YkHostTypeKind;

#define YK_HOST_BIND_RAW_LAYOUT 0u
#define YK_HOST_BIND_CONTRACT_ONLY (1u << 0)

/* 宿主侧 @Native 函数（含预留 @Native val）强类型签名描述 */
typedef struct YkHostFuncSig {
    uint8_t is_val;
    uint32_t param_count;
    const char* const* param_types;
    const char* return_type;
} YkHostFuncSig;

/* 宿主侧 struct / enum 变体载荷字段物理布局描述 */
typedef struct YkHostFieldSpec {
    const char* name;
    const char* type_sig;
    uint32_t offset;
    uint32_t size;
    uint32_t align;
} YkHostFieldSpec;

/* 宿主侧 enum 变体与载荷布局描述 */
typedef struct YkHostEnumVariantSpec {
    const char* name;
    uint32_t ordinal;
    uint32_t payload_field_count;
    const YkHostFieldSpec* payload_fields;
} YkHostEnumVariantSpec;

/* 宿主侧 public 构造器契约描述 */
typedef struct YkHostCtorSpec {
    uint32_t param_count;
    const char* const* param_types;
} YkHostCtorSpec;

/* 宿主侧 public 属性契约描述 */
typedef struct YkHostPropSpec {
    const char* name;
    const char* type_sig;
    uint8_t is_writable;
} YkHostPropSpec;

/* 宿主侧 public 方法契约描述 */
typedef struct YkHostMethodSpec {
    const char* name;
    uint32_t param_count;
    const char* const* param_types;
    const char* return_type;
} YkHostMethodSpec;

/* 宿主侧类型契约注册描述 */
typedef struct YkHostTypeSpec {
    const char* qualified_name;
    YkHostTypeKind kind;
    uint32_t flags;
    uint32_t size;
    uint32_t align;
    uint32_t field_count;
    const YkHostFieldSpec* fields;
    uint32_t variant_count;
    const YkHostEnumVariantSpec* variants;
    uint32_t ctor_count;
    const YkHostCtorSpec* ctors;
    uint32_t prop_count;
    const YkHostPropSpec* props;
    uint32_t method_count;
    const YkHostMethodSpec* methods;
} YkHostTypeSpec;

/* 宿主侧 @Native val 延迟构造实参种类 */
typedef enum YkHostArgKind {
    YK_ARG_VALUE = 1,
    YK_ARG_UTF8_STR = 2,
    YK_ARG_REF = 3
} YkHostArgKind;

/* 宿主侧 @Native val 延迟构造实参描述 */
typedef struct YkHostArg {
    YkHostArgKind kind;
    const char* type_sig;
    const void* data;
    size_t size;
} YkHostArg;

static inline YkHostArg yk_host_arg_value(const char* type_sig, const void* value_ptr, size_t value_size) {
    YkHostArg arg = {YK_ARG_VALUE, type_sig, value_ptr, value_size};
    return arg;
}

static inline YkHostArg yk_host_arg_utf8(const char* utf8_bytes, size_t byte_len) {
    YkHostArg arg = {YK_ARG_UTF8_STR, "String", utf8_bytes, byte_len};
    return arg;
}

static inline YkHostArg yk_host_arg_cstr(const char* cstr) {
    size_t len = 0u;
    if (cstr != NULL) {
        while (cstr[len] != '\0') {
            ++len;
        }
    }
    YkHostArg arg = {YK_ARG_UTF8_STR, "String", cstr, len};
    return arg;
}

static inline YkHostArg yk_host_arg_ref(const char* type_sig, void* obj) {
    YkHostArg arg = {YK_ARG_REF, type_sig, obj, sizeof(void*)};
    return arg;
}

/* 宿主类型契约、强签名原生函数与 @Native val 提供项注册（内部深拷贝字符串与描述表） */
YkStatus yk_space_register_std_natives(YkSpace* space);
/* 类型所属模块已装载时立即与其契约核对，不匹配返回 YK_ERR_BAD_MODULE 且保留原有绑定；模块尚未装载时在装载阶段核对 */
YkStatus yk_space_bind_type(YkSpace* space, const YkHostTypeSpec* spec);
YkStatus yk_space_bind_native(YkSpace* space, const char* name, YkNativeFn fn, const YkHostFuncSig* sig);
/* 带宿主载荷的原生函数：载荷按引用计数归属空间注册表与已绑定模块，注册失败立即调用 cleanup，重绑后旧载荷在最后一个已装载模块释放时清理 */
YkStatus yk_space_bind_native_ex(YkSpace* space, const char* name, YkNativeExFn fn, void* user_data, YkHostCleanupFn cleanup, const YkHostFuncSig* sig);
/* 空间级宿主上下文槽：按宿主自选键挂接上下文，替换或空间销毁时调用 cleanup；键通常取宿主内某静态对象地址 */
YkStatus yk_space_set_host_context(YkSpace* space, const void* key, void* context, YkHostCleanupFn cleanup);
void* yk_space_get_host_context(const YkSpace* space, const void* key);
YkStatus yk_space_provide_val(YkSpace* space, const char* name, const char* type_sig, const void* value_ptr, size_t value_size);
YkStatus yk_space_provide_ref(YkSpace* space, const char* name, const char* type_sig, void* obj);
YkStatus yk_space_provide_construct(YkSpace* space, const char* name, const char* qualified_type_name, uint32_t arg_count, const YkHostArg* args);

/* 字节码热替换补丁单元描述 */
typedef struct YkBytecodePatch {
    const uint8_t* data;
    size_t size;
} YkBytecodePatch;

/* 运行期原生映像目标架构标记（供 .yklib 切片提取使用） */
typedef enum YkRuntimeArch {
    YK_RT_ARCH_X64 = 0,
    YK_RT_ARCH_ARM64 = 1,
    YK_RT_ARCH_HOST = 2
} YkRuntimeArch;

/* .yklib 预编译契约包校验、零拷贝产物切片提取与空间直接装载 */
YkStatus yk_yklib_validate(const uint8_t* yklib_data, size_t yklib_size, char* out_module_name, size_t out_name_cap, char* err_buf, size_t err_cap);
YkStatus yk_yklib_extract_bytecode(const uint8_t* yklib_data, size_t yklib_size, const uint8_t** out_ykb_data, size_t* out_ykb_size, char* err_buf, size_t err_cap);
YkStatus yk_yklib_extract_aot(const uint8_t* yklib_data, size_t yklib_size, YkRuntimeArch arch, const uint8_t** out_ykn_data, size_t* out_ykn_size, char* err_buf, size_t err_cap);
YkStatus yk_space_load_yklib(YkSpace* space, const uint8_t* yklib_data, size_t yklib_size, int prefer_aot, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_load_yklib_file(YkSpace* space, const char* path_utf8, int prefer_aot, char* out_module_name, size_t out_name_cap);

/* 模块装载（.ykn / .ykb / .yklib 自动识别，out_module_name 可为 NULL）、安全点字节码热替换与宿主调用 */
YkStatus yk_space_load_module(YkSpace* space, const uint8_t* data, size_t size, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_load_module_file(YkSpace* space, const char* path_utf8, char* out_module_name, size_t out_name_cap);
YkStatus yk_space_hot_replace_modules(YkSpace* space, const YkBytecodePatch* patches, size_t patch_count);
YkStatus yk_space_hot_replace_module(YkSpace* space, const uint8_t* data, size_t size);
YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code);
YkStatus yk_space_call_test_entry(YkSpace* space, const char* module_name, const char* entry_symbol);
YkStatus yk_space_resolve_func(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle);
YkStatus yk_func_handle_release(YkSpace* space, YkFuncHandle* handle);
YkStatus yk_func_handle_call(YkSpace* space, YkFuncHandle* handle, void* args, void* ret);
YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, void* ret);
YkStatus yk_space_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig);
YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, void* ret);

/* 合法宿主实例构造、公开属性读写与公开方法调用 */
YkStatus yk_space_construct(YkSpace* space, const char* qualified_type_name, uint32_t param_count, const char* const* param_types, void* args, void* out_result);
YkStatus yk_space_get_prop(YkSpace* space, const char* qualified_type_name, const void* instance_or_value, const char* prop_name, const char* expected_type_sig, void* out_val);
YkStatus yk_space_set_prop(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* prop_name, const char* expected_type_sig, const void* in_val);
YkStatus yk_space_call_method(YkSpace* space, const char* qualified_type_name, void* instance_or_value, const char* method_name, uint32_t param_count, const char* const* param_types, const char* expected_ret_type, void* args,
                              void* out_ret);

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

YkStatus yk_root_add(YkSpace* space, void* obj);
YkStatus yk_root_remove(YkSpace* space, void* obj);
YkStatus yk_gc_collect(YkSpace* space);
/* 返回 1 表示执行了一轮收集，0 表示未达阈值，-1 表示当前线程无权访问该空间 */
int yk_gc_step(YkSpace* space, size_t work_budget);
void yk_gc_stats(const YkSpace* space, YkGcStats* out_stats);
YkStatus yk_space_set_gc_stress(YkSpace* space, int enabled);
int yk_space_get_gc_stress(const YkSpace* space);

/* 字符串对象只读视图与创建接口 */
YkString* yk_string_new(YkSpace* space, const char* utf8, uint32_t byte_len);
YkString* yk_string_from_cstr(YkSpace* space, const char* cstr);
const char* yk_string_data(const YkString* str);
uint32_t yk_string_len(const YkString* str);

/* 带原生类型标识核对与唯一释放权的 NativeHandle 接口（不依赖 external_enabled）
 * 对象级入口须传入句柄所属空间：先过线程门禁，再核对句柄确属该空间；被拒绝或类型标识不符时输出置空 */
YkNativeHandle* yk_native_handle_new(YkSpace* space, uint64_t type_tag, void* native_ptr, YkFinalizerFn finalizer);
YkStatus yk_native_handle_get(YkSpace* space, const YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr);
YkStatus yk_native_handle_take(YkSpace* space, YkNativeHandle* handle, uint64_t expected_type_tag, void** out_native_ptr);
YkStatus yk_native_handle_tag(YkSpace* space, const YkNativeHandle* handle, uint64_t* out_type_tag);

/* 纯值 Array<T> 创建、长度读取与调用期零拷贝元素缓冲访问（拒绝含 GC 引用元素数组） */
YkArray* yk_byte_array_new(YkSpace* space, const uint8_t* initial_data, int32_t length);
YkStatus yk_array_new_values(YkSpace* space, const char* elem_type_sig, int32_t length, const void* initial_data, YkArray** out_array);
int32_t yk_array_len(const YkArray* arr);
const void* yk_array_data_ro(YkSpace* space, const YkArray* arr, const char* expected_elem_type_sig, size_t* out_byte_len);
void* yk_array_data_mut(YkSpace* space, YkArray* arr, const char* expected_elem_type_sig, size_t* out_byte_len);

/* 含嵌套 GC 引用复合值精确托管根保活与空间间值深拷贝 */
YkStatus yk_value_root_create(YkSpace* space, const char* type_sig, const void* initial_value, YkValueRoot** out_root);
const void* yk_value_root_get(const YkValueRoot* root);
YkStatus yk_value_root_set(YkValueRoot* root, const void* new_value);
YkStatus yk_value_root_destroy(YkValueRoot* root);
YkStatus yk_space_copy_value(YkSpace* src_space, YkSpace* dst_space, const char* type_sig, const void* src_val, void* dst_val);

/* 宿主 C 函数包装为标准 YkClosure（零 std.ffi 蹦床占用，清扫后延迟清理捕获上下文） */
YkStatus yk_closure_from_host(YkSpace* space, const YkHostFuncSig* sig, YkHostClosureFn fn, void* user_data, YkHostCleanupFn cleanup, uint32_t captured_ref_count, void* const* captured_refs, YkClosure** out_closure);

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
