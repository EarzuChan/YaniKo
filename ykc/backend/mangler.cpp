#include "backend/mangler.hpp"

#include <iomanip>
#include <sstream>

namespace yk {

namespace {

std::string encodeSegment(const std::string& s) {
    if (s.empty()) {
        return "0";
    }
    std::string clean;
    clean.reserve(s.size());
    for (unsigned char ch : s) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            clean.push_back(static_cast<char>(ch));
        } else {
            clean.push_back('_');
        }
    }
    return std::to_string(clean.size()) + clean;
}

std::string encodeType(TypeId id, const TypeTable& types) {
    switch (types.get(id).kind) {
    case TypeKind::Unit:
        return "u";
    case TypeKind::Nothing:
        return "x";
    case TypeKind::Boolean:
        return "z";
    case TypeKind::Int:
        return "i";
    case TypeKind::Invalid:
        return "e";
    }
    return "e";
}

} // namespace

uint64_t fnv1a64(const std::string& text) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char ch : text) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string truncateAndHashSymbol(const std::string& fullSymbol) {
    constexpr size_t maxLen = 200;
    if (fullSymbol.size() <= maxLen) {
        return fullSymbol;
    }
    uint64_t hash = fnv1a64(fullSymbol);
    std::ostringstream oss;
    oss << fullSymbol.substr(0, 183) << "_" << std::hex << std::nouppercase << std::setw(16) << std::setfill('0') << hash;
    return oss.str();
}

std::string mangleFuncSymbol(const std::string& moduleName, const std::string& nsName, const std::string& funcName, const std::vector<TypeId>& paramTypes, const TypeTable& types, bool isInit) {
    std::string full = "yk_";
    full += encodeSegment(moduleName);
    full += "_";
    full += encodeSegment(nsName);
    full += "_";
    full += encodeSegment(isInit ? "__init" : funcName);
    full += "_P";
    full += std::to_string(paramTypes.size());
    full += "_";
    for (TypeId t : paramTypes) {
        full += encodeType(t, types);
    }
    return truncateAndHashSymbol(full);
}

std::string mangleModuleDescriptor(const std::string& moduleName) {
    std::string clean;
    clean.reserve(moduleName.size());
    for (unsigned char ch : moduleName) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            clean.push_back(static_cast<char>(ch));
        } else {
            clean.push_back('_');
        }
    }
    if (clean.empty()) {
        clean = "main";
    }
    return "yk_module_" + clean;
}

} // namespace yk
