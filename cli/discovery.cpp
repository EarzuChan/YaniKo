#include "discovery.hpp"
#include <string_view>

namespace yk::cli {
namespace {
int discover(const YkPluginApi* api, YkPluginContext c, void* data) noexcept {
    try {
        auto& registry = *static_cast<Registry*>(data);
        size_t total = api->count(c, 0);
        for (size_t i = 0; i < total; ++i) {
            auto f = api->child(c, 0, i);
            YkNodeInfo info{};
            if (!api->inspect(c, f, &info))
                return 0;
            if (info.is_dependency || info.kind != YK_NODE_FUNCTION)
                continue;
            bool test = false;
            bool valid = !info.has_receiver && std::string_view(info.type_name) == "Unit";
            for (size_t j = 0; j < info.child_count; ++j) {
                YkNodeInfo item{};
                if (!api->inspect(c, api->child(c, f, j), &item))
                    return 0;
                if (item.kind == YK_NODE_PARAMETER || item.kind == YK_NODE_TYPE_PARAMETER)
                    valid = false;
                if (item.kind == YK_NODE_ANNOTATION && std::string_view(item.name) == "Test" && std::string_view(item.annotation_module) == "test" && std::string_view(item.annotation_namespace) == "test")
                    test = true;
            }
            if (!test)
                continue;
            if (info.bits & YK_CORO_FUNCTION_SUSPEND)
                return api->error(c, f, "a test function cannot suspend");
            if (!valid)
                return api->error(c, f, "expected a top-level, non-generic test with no arguments returning Unit");
            auto symbol = "ykTestEntry" + std::to_string(registry.size());
            auto entry = api->declare_unit(c, symbol.c_str());
            auto call = api->make(c, entry, YK_BUILD_CALL, 0, f, nullptr, 0);
            if (!api->install(c, entry, YK_BODY_REPLACE, call, 0))
                return 0;
            registry.push_back({info.name, symbol});
        }
        return 1;
    } catch (...) {
        return api->error(c, 0, "failed to construct test registry");
    }
}
} // namespace
YkPluginPass discovery(Registry& registry) {
    return {YK_PLUGIN_ABI_VERSION, "test", "discover", discover, &registry};
}
} // namespace yk::cli
