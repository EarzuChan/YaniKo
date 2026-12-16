#include <yaniko/plugin.h>
#include <string.h>

static int run(const YkPluginApi* api, YkPluginContext c, void* data) {
    (void)data;
    for (size_t i = 0; i < api->count(c, 0); ++i) {
        YkNodeInfo n;
        YkHandle f = api->child(c, 0, i);
        if (!api->inspect(c, f, &n))
            return 0;
        if (n.is_dependency || n.kind != YK_NODE_FUNCTION || strcmp(n.name, "probe"))
            continue;
        if (!n.child_count || !api->inspect(c, api->child(c, f, n.child_count - 1), &n) || n.kind != YK_NODE_INTEGER || n.bits > 100)
            return api->error(c, f, "expected a small integer body");
        return api->replace_integer(c, f, (int32_t)n.bits + 1);
    }
    return 1;
}

__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass pass = {YK_PLUGIN_ABI_VERSION + VERSION_OFFSET, "probe", "increment", run, NULL};
    return &pass;
}
