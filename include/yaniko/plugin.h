#ifndef YANIKO_PLUGIN_H
#define YANIKO_PLUGIN_H
#include "compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

#define YK_PLUGIN_ABI_VERSION 7u
typedef uint64_t YkPluginContext;
typedef uint64_t YkHandle;

typedef enum YkNodeKind {
    YK_NODE_FUNCTION = 1,
    YK_NODE_PARAMETER,
    YK_NODE_TYPE_PARAMETER,
    YK_NODE_ANNOTATION,
    YK_NODE_ARGUMENT,
    YK_NODE_EXPRESSION,
    YK_NODE_CALL,
    YK_NODE_INTEGER,
    YK_NODE_TYPE_TEST,
    YK_NODE_TYPE,
    YK_NODE_TYPE_ARGUMENT,
    YK_NODE_CONSTRAINT,
    YK_NODE_HIDDEN_PARAMETER,
    YK_NODE_BLOCK,
    YK_NODE_EQUAL,
    YK_NODE_GUARD,
    YK_NODE_DEFER
} YkNodeKind;
typedef enum YkResolution {
    YK_TYPE_KNOWN,
    YK_TYPE_PARAMETER,
    YK_TYPE_DEPENDENT,
    YK_TYPE_PENDING_DIAGNOSTIC
} YkResolution;
// YK_NODE_FUNCTION 的 bits 标记挂起声明，普通函数该位为零。嵌套函数类型按 type_name 区分
#define YK_CORO_FUNCTION_SUSPEND 1u

// 目标绑定和结果类型独立：确定的声明仍可返回依赖类型。
typedef enum YkBinding {
    YK_BINDING_NONE,
    YK_BINDING_RESOLVED,
    YK_BINDING_DEPENDENT,
    YK_BINDING_PENDING_DIAGNOSTIC
} YkBinding;
typedef struct YkNodeInfo {
    YkNodeKind kind;
    YkResolution resolution;
    const char* name;
    const char* type_name;
    const char* file;
    uint32_t line;
    uint32_t column;
    uint64_t identity;
    int is_dependency;
    int is_inline;
    int has_receiver;
    int has_body;
    uint64_t bits;
    double floating;
    const char* text;
    size_t text_size;
    size_t child_count;
    size_t candidate_count;
    YkHandle target;
    // 注解节点指向已解析声明的模块和命名空间，其他节点为 NULL。
    const char* annotation_module;
    const char* annotation_namespace;
    YkBinding binding;
    // 声明的直接所有者，顶层为 0。字符串和句柄仅在当前 Pass 有效。
    YkHandle owner;
    const char* module_name;
    const char* namespace_name;
} YkNodeInfo;

// 上下文和借用数据仅在当前线程的当前 Pass 内有效。替换后原子树的句柄失效。
// 根句柄为 0。操作返回 1 表示成功，失败会中止本次编译。插件不得释放借用数据。
typedef enum YkBuildOp {
    YK_BUILD_INTEGER,
    YK_BUILD_PARAMETER,
    YK_BUILD_CALL,
    YK_BUILD_EQUAL,
    YK_BUILD_HIDDEN
} YkBuildOp;
typedef enum YkBodyOp {
    YK_BODY_REPLACE,
    YK_BODY_ENTER,
    YK_BODY_EXIT,
    YK_BODY_RETURN_IF
} YkBodyOp;

typedef struct YkPluginApi {
    uint32_t abi_version;
    size_t (*count)(YkPluginContext, YkHandle);
    YkHandle (*child)(YkPluginContext, YkHandle, size_t);
    int (*inspect)(YkPluginContext, YkHandle, YkNodeInfo*);
    YkHandle (*candidate)(YkPluginContext, YkHandle, size_t);
    int (*replace_integer)(YkPluginContext, YkHandle function, int32_t value);
    int (*replace_type_test)(YkPluginContext, YkHandle function, uint32_t parameter, uint32_t type_parameter);
    int (*redirect_argument)(YkPluginContext, YkHandle function, uint32_t argument, uint32_t parameter);
    int (*error)(YkPluginContext, YkHandle, const char*);
    // 构建结果限当前函数。index 为有符号整数值或源码参数下标，target 仅用于调用。
    YkHandle (*make)(YkPluginContext, YkHandle function, YkBuildOp op, int32_t index, YkHandle target, const YkHandle* operands, size_t count);
    // RETURN_IF 要求 Boolean 条件，其余操作 condition 必须为 0。ENTER 和 EXIT 接受 Unit 表达式。
    int (*install)(YkPluginContext, YkHandle function, YkBodyOp op, YkHandle value, YkHandle condition);
    YkHandle (*declare_unit)(YkPluginContext, const char* name);
    int (*prepend_parameter)(YkPluginContext, YkHandle function, YkHandle provider, int propagate);
} YkPluginApi;

typedef int (*YkRunPass)(const YkPluginApi*, YkPluginContext, void*);
typedef struct YkPluginPass {
    uint32_t abi_version;
    const char* plugin_name;
    const char* pass_name;
    YkRunPass run;
    void* user_data;
} YkPluginPass;

// DLL 导出 yk_plugin_pass，描述符和插件资源由插件持有。宿主在编译返回后方可卸载。
typedef const YkPluginPass* (*YkGetPluginPass)(void);
// dependencies 与 options->deps 一一对应。元素可为 NULL，表示该依赖按原始源码编译。
// 仅借用至本次调用结束。定义模块的插件无需重新加载。
YkCompileResult* yk_compile_linked(const YkCompileModuleOptions* options, const YkPluginPass* passes, size_t count, const YkCompileResult* const* dependencies);
YkCompileResult* yk_compile_with_plugins(const YkCompileModuleOptions* options, const YkPluginPass* passes, size_t count);
YkCompileResult* yk_compile_linked_with_yklibs(const YkCompileModuleExOptions* options, const YkPluginPass* passes, size_t count, const YkCompileResult* const* dependencies);

#ifdef __cplusplus
}
#endif
#endif
