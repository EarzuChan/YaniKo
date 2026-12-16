#include "common.h"

static int guard(const YkPluginApi* api, YkPluginContext c, void* data) {
    (void)data;
    for (size_t i = 0; i < api->count(c, 0); ++i) {
        YkHandle f = api->child(c, 0, i);
        if (!marked(api, c, f, "Shortcut"))
            continue;
        size_t count = 0;
        for (size_t j = 0; j < api->count(c, f) && count < 2; ++j) {
            YkNodeInfo info;
            if (!api->inspect(c, api->child(c, f, j), &info))
                return 0;
            if (info.kind != YK_NODE_PARAMETER)
                continue;
            if (strcmp(info.type_name, "Int"))
                return api->error(c, f, "expected two Int parameters");
            ++count;
        }
        if (count != 2)
            return api->error(c, f, "expected two Int parameters");
        YkHandle args[2];
        for (int j = 0; j < 2; ++j)
            args[j] = api->make(c, f, YK_BUILD_PARAMETER, j, 0, NULL, 0);
        YkHandle cond = api->make(c, f, YK_BUILD_EQUAL, 0, 0, args, 2);
        YkHandle value = api->make(c, f, YK_BUILD_INTEGER, 42, 0, NULL, 0);
        if (!api->install(c, f, YK_BODY_RETURN_IF, value, cond))
            return 0;
    }
    return 1;
}

__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass pass = {YK_PLUGIN_ABI_VERSION, "guard", "shortcut", guard, NULL};
    return &pass;
}
