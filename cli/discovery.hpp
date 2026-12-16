#pragma once
#include "yaniko/plugin.h"
#include <string>
#include <vector>

namespace yk::cli {
struct TestEntry {
    std::string name;
    std::string symbol;
};
using Registry = std::vector<TestEntry>;
YkPluginPass discovery(Registry& registry);
} // namespace yk::cli
