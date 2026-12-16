#include <yaniko/plugin.h>
// 按名称把 edit 改写为调用 hook、读取以 hook 提供的隐藏参数，或在入口调用 touch
// DEPENDENCY 允许被调函数来自依赖模块，覆盖插件构造调用与隐式提供调用的跨模块依赖
#ifndef DEPENDENCY
#define DEPENDENCY 0
#endif
#ifndef PROPAGATE
#define PROPAGATE 0
#endif
static int same(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static int run(const YkPluginApi* api, YkPluginContext c, void* user) {
    (void)user;
    YkHandle hook = 0, edit = 0, touch = 0;
    for (size_t i = 0, n = api->count(c, 0); i < n; ++i) {
        YkNodeInfo info;
        YkHandle h = api->child(c, 0, i);
        if (!api->inspect(c, h, &info))
            return 0;
        if (info.kind != YK_NODE_FUNCTION || (info.is_dependency && !DEPENDENCY))
            continue;
        if (same(info.name, "hook"))
            hook = h;
        if (same(info.name, "touch"))
            touch = h;
        if (same(info.name, "edit") && !info.is_dependency)
            edit = h;
    }
#if defined(SLOTS)
    // 对接口和实现同时添加隐藏参数，保留源码函数体和默认值
    if (!hook || !edit)
        return 1;
    for (size_t i = 0, n = api->count(c, 0); i < n; ++i) {
        YkNodeInfo info;
        YkHandle h = api->child(c, 0, i);
        if (!api->inspect(c, h, &info))
            return 0;
        if (info.kind == YK_NODE_FUNCTION && !info.is_dependency && same(info.name, "edit") && !api->prepend_parameter(c, h, hook, 1))
            return 0;
    }
    return 1;
#elif defined(ENTER)
    if (!edit || !touch)
        return 1;
    YkHandle call = api->make(c, edit, YK_BUILD_CALL, 0, touch, 0, 0);
    return call && api->install(c, edit, YK_BODY_ENTER, call, 0);
#else
    if (!edit || !hook)
        return 1;
#if defined(CONTEXT)
    if (!api->prepend_parameter(c, edit, hook, PROPAGATE))
        return 0;
    YkHandle value = api->make(c, edit, YK_BUILD_HIDDEN, 0, 0, 0, 0);
#else
    YkHandle value = api->make(c, edit, YK_BUILD_CALL, 0, hook, 0, 0);
#endif
    return value && api->install(c, edit, YK_BODY_REPLACE, value, 0);
#endif
}
__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass p = {YK_PLUGIN_ABI_VERSION, "hook", "rewrite", run, 0};
    return &p;
}
