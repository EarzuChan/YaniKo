#include <yaniko/plugin.h>
static int eq(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static int run(const YkPluginApi* api, YkPluginContext c, void* user) {
    YkHandle provider = 0;
    for (size_t i = 0; i < api->count(c, 0); ++i) {
        YkNodeInfo n;
        YkHandle h = api->child(c, 0, i);
        if (!api->inspect(c, h, &n))
            return 0;
        if (n.kind == YK_NODE_FUNCTION && eq(n.name, "ownerProbe")) {
            YkNodeInfo owner, outer;
            if (!n.owner || !api->inspect(c, n.owner, &owner) || !owner.owner || !api->inspect(c, owner.owner, &outer) || !eq(owner.name, "Inner") || !eq(outer.name, "Outer") || (!eq(n.module_name, "liba") && !eq(n.module_name, "app")) ||
                !eq(n.namespace_name, eq(n.module_name, "liba") ? "liba.defs" : "app") || (n.is_dependency && !eq(n.module_name, "liba")) || !eq(owner.module_name, outer.module_name) || outer.owner)
                return api->error(c, h, "invalid nested owner");
        }
        if (n.kind != YK_NODE_FUNCTION || n.is_dependency)
            continue;
        if (eq(n.name, "dormant") && !api->replace_integer(c, h, 42))
            return 0;
        if (eq(n.name, "delayedLayer")) {
            YkHandle value = api->make(c, h, YK_BUILD_INTEGER, 42, 0, 0, 0);
            if (!api->install(c, h, YK_BODY_REPLACE, value, 0))
                return 0;
        }
        if (eq(n.name, "context"))
            provider = h;
        if (eq(n.name, "work"))
            return api->prepend_parameter(c, h, provider, PROPAGATE);
        if (eq(n.name, "dependentProbe")) {
            YkNodeInfo body, arg;
            if (!api->inspect(c, api->child(c, h, n.child_count - 1), &body) || body.binding != YK_BINDING_RESOLVED || body.resolution != YK_TYPE_PARAMETER || !body.target ||
                !api->inspect(c, api->child(c, api->child(c, h, n.child_count - 1), 0), &arg) || arg.kind != YK_NODE_TYPE_ARGUMENT || arg.resolution != YK_TYPE_PARAMETER || !eq(arg.type_name, "T"))
                return api->error(c, h, "missing dependent parameter or resolved generic target");
        }
        if (eq(n.name, "routeChecked")) {
            YkNodeInfo b;
            if (!api->inspect(c, api->child(c, h, n.child_count - 1), &b))
                return 0;
            if (b.kind != YK_NODE_CALL)
                return api->error(c, h, "not a call");
            if (!b.candidate_count)
                return api->error(c, h, "no candidates");
            if (n.has_receiver) {
                YkNodeInfo owner;
                if (!api->inspect(c, n.owner, &owner) || !eq(owner.name, "G") || !eq(owner.module_name, n.module_name) || !eq(owner.namespace_name, n.namespace_name))
                    return api->error(c, h, "invalid generic owner");
            }
            if (b.binding != YK_BINDING_RESOLVED || !b.target)
                return api->error(c, h, "no target for fixed(1)");
        }
    }
    return 1;
}
__declspec(dllexport) const YkPluginPass* yk_plugin_pass(void) {
    static const YkPluginPass p = {YK_PLUGIN_ABI_VERSION, "propagation", "check", run, 0};
    return &p;
}
