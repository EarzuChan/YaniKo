#include "common.h"

static int weave(const YkPluginApi* api, YkPluginContext c, void* data) {
    (void)data;
    for (size_t i = 0; i < api->count(c, 0); ++i) {
        YkHandle f = api->child(c, 0, i);
        if (!marked(api, c, f, "Trace"))
            continue;
        YkHandle provider = find_function(api, c, "context");
        YkHandle enter = find_function(api, c, "enter");
        YkHandle leave = find_function(api, c, "leave");
        if (!provider || !enter || !leave)
            return api->error(c, f, "missing context or trace hooks");
        if (!api->prepend_parameter(c, f, provider, 1))
            return 0;
        YkNodeInfo info;
        if (!api->inspect(c, f, &info))
            return 0;
        if (!info.has_body)
            continue;
        YkHandle value = api->make(c, f, YK_BUILD_HIDDEN, 0, 0, NULL, 0);
        YkHandle start = api->make(c, f, YK_BUILD_CALL, 0, enter, &value, 1);
        YkHandle end = api->make(c, f, YK_BUILD_CALL, 0, leave, &value, 1);
        if (!api->install(c, f, YK_BODY_EXIT, end, 0) || !api->install(c, f, YK_BODY_ENTER, start, 0))
            return 0;
    }
    return 1;
}

__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass pass = {YK_PLUGIN_ABI_VERSION, "context", "trace", weave, NULL};
    return &pass;
}
