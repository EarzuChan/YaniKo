#include "common.h"

static int invalid(const YkPluginApi* api, YkPluginContext c, void* data) {
    (void)data;
    YkHandle f = find_function(api, c, "main");
    if (!f)
        return 1;
    YkHandle value = api->make(c, f, YK_BUILD_INTEGER, 1, 0, NULL, 0);
    return api->install(c, f, YK_BODY_ENTER, value, 0);
}

__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass pass = {YK_PLUGIN_ABI_VERSION, "invalid", "bad-type", invalid, NULL};
    return &pass;
}
