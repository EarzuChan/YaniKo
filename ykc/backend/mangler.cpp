#include "backend/mangler.hpp"

#include <cstdio>
#include <iomanip>
#include <sstream>

namespace yk {

namespace {

std::string encodeSegment(const std::string& s) {
    if (s.empty()) {
        return "0";
    }
    std::string clean;
    clean.reserve(s.size() + 8);
    for (unsigned char ch : s) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            clean.push_back(static_cast<char>(ch));
        } else {
            char hex[6];
            std::snprintf(hex, sizeof(hex), "_x%02x", static_cast<unsigned>(ch));
            clean += hex;
        }
    }
    return std::to_string(clean.size()) + clean;
}

std::string encodeType(TypeId id, const TypeTable& types) {
    const TypeInfo& ti = types.get(id);
    switch (ti.kind) {
    case TypeKind::Unit:
        return "u";
    case TypeKind::Nothing:
        return "x";
    case TypeKind::Boolean:
        return "z";
    case TypeKind::I8:
        return "b";
    case TypeKind::I16:
        return "s";
    case TypeKind::I32:
        return "i";
    case TypeKind::I64:
        return "l";
    case TypeKind::U8:
        return "B";
    case TypeKind::U16:
        return "S";
    case TypeKind::U32:
        return "I";
    case TypeKind::U64:
        return "L";
    case TypeKind::NInt:
        return "n";
    case TypeKind::NUInt:
        return "N";
    case TypeKind::F32:
        return "f";
    case TypeKind::F64:
        return "d";
    case TypeKind::Char:
        return "c";
    case TypeKind::String:
        return "T";
    case TypeKind::AnyRef:
        return "Y";
    case TypeKind::NativeHandle:
        return "H";
    case TypeKind::Interface:
        return "J" + encodeSegment(ti.mangleName) + "_";
    case TypeKind::Class:
        return "C" + encodeSegment(ti.mangleName) + "_";
    case TypeKind::Struct:
        return "V" + encodeSegment(ti.mangleName) + "_";
    case TypeKind::InlineArray:
        return "A" + std::to_string(ti.arrayLen) + "_" + encodeType(ti.elemType, types);
    case TypeKind::Range:
        return "R" + encodeType(ti.elemType, types);
    case TypeKind::Enum:
        return "E" + encodeSegment(ti.mangleName) + "_";
    case TypeKind::Nullable:
        return "Q" + encodeType(ti.elemType, types);
    case TypeKind::NullableNothing:
        return "q";
    case TypeKind::Function: {
        std::string s = std::string(ti.isSuspend ? "FS" : "F") + std::to_string(ti.funcParamTypes.size()) + "_";
        for (TypeId pt : ti.funcParamTypes) {
            s += encodeType(pt, types);
        }
        s += encodeType(ti.funcReturnType, types);
        return s;
    }
    case TypeKind::RawArray:
        return "W" + encodeType(ti.elemType, types);
    case TypeKind::TypeWitness:
        return "w";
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
