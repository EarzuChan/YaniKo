#pragma once
#include <yaniko/plugin.h>
#include <string.h>

static inline int marked(const YkPluginApi* api, YkPluginContext c, YkHandle h, const char* name) {
    YkNodeInfo node;
    if (!api->inspect(c, h, &node) || node.kind != YK_NODE_FUNCTION || node.is_dependency)
        return 0;
    for (size_t j = 0; j < api->count(c, h); ++j) {
        if (!api->inspect(c, api->child(c, h, j), &node))
            return 0;
        if (node.kind == YK_NODE_ANNOTATION && !strcmp(node.name, name))
            return 1;
    }
    return 0;
}

static inline YkHandle find_function(const YkPluginApi* api, YkPluginContext c, const char* name) {
    for (size_t i = 0; i < api->count(c, 0); ++i) {
        YkNodeInfo n;
        YkHandle h = api->child(c, 0, i);
        if (api->inspect(c, h, &n) && n.kind == YK_NODE_FUNCTION && !strcmp(n.name, name))
            return h;
    }
    return 0;
}
