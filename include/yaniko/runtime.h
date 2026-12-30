#ifndef YANIKO_RUNTIME_H
#define YANIKO_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YK_RUNTIME_ABI_VERSION 33u
#define YK_BYTECODE_MAJOR_VERSION 16u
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
typedef struct YkTask YkTask;
typedef struct YkAsyncToken YkAsyncToken;
typedef struct YkSuspendCall YkSuspendCall;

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
 * 空间线程门禁：因显式固定、未结束任务或关闭操作而归属其他线程时，修改配置、绑定、提供项、外部能力与搜索目录、GC 根、复合值根、触发 GC、
 * 分配对象、借用或夺取对象、装载、替换、调用或销毁空间的入口一律返回 YK_ERR_DENIED，且不改写 last_error 与任何空间状态；
 * 返回指针的分配或借用入口返回 NULL，yk_gc_step 返回 -1。门禁先于参数检查，传入非法参数被拒绝时同样不改写 last_error；
 * 无上述绑定时，并发进入正在执行的空间可能终止进程。同线程重入、解除全部绑定后的空闲迁移与 NativeCallback 注册线程约束不变；
 * 对象级入口（显式根、NativeHandle、复合值根）只接受属于该空间的对象，其他空间的对象返回 YK_ERR_INVALID_ARG；
 * Finalizer 与宿主 cleanup 回调（宿主上下文、带载荷原生绑定与宿主闭包的清理）期间拒绝重入，修改类入口返回 YK_ERR_DENIED；
 * 宿主 cleanup 中只允许 yk_root_remove、yk_value_root_destroy、yk_task_release 与 yk_func_handle_release 释放先前持有的资源，Finalizer 中这些释放入口同样被拒绝
 */
YkSpace* yk_space_create(void);
/* 所属线程在空闲入口关闭，取消并清理全部任务。清理 panic 不妨碍其他任务退出，但会返回错误
 * 此时空间仍归调用方，未被等待接管的登记仍有效。处理错误后重试关闭，不重放已退出的清理 */
YkStatus yk_space_destroy(YkSpace* space);
/* 当前线程无权进入时返回固定文案，不借用所属线程的错误缓冲 */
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
/* 可区分已登记的 NULL、未登记的键（YK_ERR_NOT_FOUND）与门禁拒绝。仅成功时写入 out_context */
YkStatus yk_space_try_get_host_context(const YkSpace* space, const void* key, void** out_context);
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
/* 挂起入口由默认循环驱动，取消时成功写入退出码 1。同步入口直接调用 */
YkStatus yk_space_call_main(YkSpace* space, const char* module_name, int32_t* out_exit_code);
YkStatus yk_space_call_test_entry(YkSpace* space, const char* module_name, const char* entry_symbol);
YkStatus yk_space_resolve_func(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle);
YkStatus yk_func_handle_release(YkSpace* space, YkFuncHandle* handle);
YkStatus yk_func_handle_call(YkSpace* space, YkFuncHandle* handle, void* args, void* ret);
YkStatus yk_space_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, void* ret);
YkStatus yk_space_unbind_call(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig);
/* 直接调用闭包时，若有接收者则作为首个实参。传递闭包值时仍须区分有无接收者 */
YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, void* ret);

/* 无栈任务在启动线程串行驱动，未结束的任务独立于显式固定持有线程亲和性 */
typedef enum YkTaskState {
    YK_TASK_RUNNING = 1,
    YK_TASK_READY,
    YK_TASK_WAITING,
    YK_TASK_CANCEL_PENDING,
    YK_TASK_DONE,
    YK_TASK_CANCELLED,
    YK_TASK_PANICKED
} YkTaskState;

typedef struct YkTaskStats {
    uint64_t frames_allocated;
    uint64_t frame_bytes;
    uint64_t resumes;
    uint32_t active;
    uint32_t tickets;
} YkTaskStats;

/* 显式解析的函数句柄用 yk_func_handle_release 释放。yk_space_start_task 和 yk_space_call 按名解析成功即在空间内去重登记隐式绑定
 * 后续实参校验失败、脚本 panic 或任务句柄释放都不解除绑定。已提交的绑定保护调用契约直至 yk_space_unbind_call 或空间销毁成功
 * 启动执行到首次让出或终态，参数仅在本次调用内借用。args_size 为自然对齐参数帧的字节数，允许省略末尾填充
 * 启动后即使脚本 panic 也须释放返回的非空句柄。闭包签名中的接收者作为第一个参数 */
YkStatus yk_space_resolve_suspend(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, YkFuncHandle** out_handle);
YkStatus yk_space_start_task(YkSpace* space, const char* module_name, const char* func_name, const YkHostFuncSig* sig, void* args, size_t args_size, YkTask** out_task);
YkStatus yk_func_handle_start(YkSpace* space, YkFuncHandle* handle, void* args, size_t args_size, YkTask** out_task);
YkStatus yk_closure_start(YkSpace* space, YkClosure* closure, const YkHostFuncSig* sig, void* args, size_t args_size, YkTask** out_task);
/* step 只驱动指定任务，未就绪返回 YK_ERR_NOT_FOUND。pump 按就绪顺序驱动至多 budget 步，零步仅接收完成与到期通知 */
YkStatus yk_task_step(YkSpace* space, YkTask* task);
/* 在创建线程按空间就绪顺序驱动到指定任务终结。只报告目标树的失败，取消可查询 state
 * 等待使用空间的完成事件和系统时钟。自定义时钟需推进时返回 YK_ERR_DENIED，宿主可接手 pump */
YkStatus yk_task_run(YkSpace* space, YkTask* task);
YkStatus yk_space_pump(YkSpace* space, uint32_t budget, uint32_t* out_steps);
YkStatus yk_task_cancel(YkSpace* space, YkTask* task);
YkStatus yk_task_state(YkSpace* space, const YkTask* task, YkTaskState* out_state);
/* 仅完成时复制结果，缓冲区须符合启动签名，按精确大小检查，Unit 传 NULL、0。结果内引用由任务保活到释放，之后继续使用须另持根 */
YkStatus yk_task_result(YkSpace* space, const YkTask* task, void* out, size_t size);
/* 释放句柄不取消任务，释放后不得再使用句柄。未结束的任务由空间继续管理，结束后自动回收。成功销毁空间后所有任务句柄失效 */
YkStatus yk_task_release(YkSpace* space, YkTask* task);
YkStatus yk_space_task_stats(YkSpace* space, YkTaskStats* out_stats);

/* 时钟返回单调毫秒数，默认 GetTickCount64。无活动任务时可更换，传 NULL 恢复默认。宿主保活 user_data，回调不得重入空间 */
typedef uint64_t (*YkClockFn)(void* user_data);
YkStatus yk_space_set_clock(YkSpace* space, YkClockFn clock, void* user_data);
/* 事件循环可把借用的 Win32 完成事件加入等待集合，禁止关闭或重置它。工作线程投递会唤醒，原线程随后调用 pump
 * 下次等待毫秒数在有就绪工作时为 0，无定时器时为 UINT32_MAX。使用自定义时钟时由宿主负责推进 */
YkStatus yk_space_completion_event(YkSpace* space, void** out_event);
YkStatus yk_space_next_timeout(YkSpace* space, uint32_t* out_ms);

/* @Native suspend fun 的原生回调必须同步退出，call、args 和 ret 仅在回调内有效。直接写入 ret 并返回 YK_OK 表示同步完成
 * 也可返回下列一种挂起操作的结果。让出与定时只适用于 Unit，零毫秒让出一次。回调失败在离开原生帧后触发 panic
 * 绑定的 user_data 沿用 yk_space_bind_native_ex 的所有权规则。已接管的等待也持有原绑定，重绑不会替换其转换契约
 * 转换回调在原线程把独立数据写入声明的返回槽
 * 同步与异步回调返回 Unit 时 ret 均为 NULL。其他返回槽在回调期间保活已写入的有效引用，触发 GC 前须完成相应字段及存在标志的写入 */
typedef YkStatus (*YkSuspendFn)(YkSpace* space, void* user_data, YkSuspendCall* call, void* args, void* ret);
typedef YkStatus (*YkAsyncConvertFn)(YkSpace* space, void* resource, void* payload, void* ret);
YkStatus yk_space_bind_suspend(YkSpace* space, const char* name, YkSuspendFn fn, void* user_data, YkHostCleanupFn cleanup, const YkHostFuncSig* sig);
YkStatus yk_suspend_yield(YkSuspendCall* call);
YkStatus yk_suspend_delay(YkSuspendCall* call, uint64_t milliseconds);
/* 编号只标识登记，不携带类型。宿主须核对脚本传入的编号属于本次操作，并确保 convert 与登记资源和投递载荷的类型匹配
 * 仅返回 Unit 时可省略 convert。成功后即使原生回调失败，资源也由空间归还 */
YkStatus yk_suspend_await(YkSuspendCall* call, uint64_t token_id, YkAsyncConvertFn convert);

/* 创建成功才转移登记资源，返回生产端的一份凭据引用。等待接管前可由空间线程撤销，接管后由空间在消费或退出时归还
 * 只有凭据的 id、retain、release、post 可跨线程及晚于空间销毁，调用方须持有引用。编号不会复用，不能代替引用
 * post 只入队，只有 YK_OK 转移 payload，重复或迟到时由生产者自行处理。所有已接管的清理均在空间线程执行，仅允许前述宿主清理释放操作
 * 工作线程不得持有或访问空间、任务、GC 对象或任何脚本入口 */
YkStatus yk_async_create(YkSpace* space, void* resource, YkHostCleanupFn release, YkAsyncToken** out_token);
uint64_t yk_async_id(const YkAsyncToken* token);
void yk_async_retain(YkAsyncToken* token);
void yk_async_release(YkAsyncToken* token);
YkStatus yk_async_abandon(YkSpace* space, uint64_t token_id);
YkStatus yk_async_post(YkAsyncToken* token, void* payload, YkHostCleanupFn release);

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
/* 调用前按实参 ABI 大小核验并保活借用引用，纯值成功时返回空根；非空根用 yk_value_root_destroy 释放 */
YkStatus yk_call_arg_root_create(YkSpace* space, const char* type_sig, const void* value, size_t size, YkValueRoot** out_root);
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
