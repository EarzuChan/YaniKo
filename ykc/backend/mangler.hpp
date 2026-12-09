#pragma once

#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace yk {

// 按 B1-1 与 AGENTS.md 编码生成 C 符号：yk_<len><seg>...，超 200 字符截断并附 64 位哈希
std::string mangleFuncSymbol(const std::string& moduleName, const std::string& nsName, const std::string& funcName, const std::vector<TypeId>& paramTypes, const TypeTable& types, bool isInit);
std::string mangleModuleDescriptor(const std::string& moduleName);
std::string truncateAndHashSymbol(const std::string& fullSymbol);
uint64_t fnv1a64(const std::string& text);

} // namespace yk
