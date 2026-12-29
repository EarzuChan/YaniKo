#include "backend/c11_emitter.hpp"
#include "backend/mangler.hpp"
#include "yaniko/aot.h"

#include <cstdio>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yk {

namespace {

std::string escapeCString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char ch : s) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (ch < 0x20u || ch >= 0x7Fu) {
            char oct[5];
            std::snprintf(oct, sizeof(oct), "\\%03o", static_cast<unsigned>(ch));
            out += oct;
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

std::string sanitizeIdent(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

std::string cClassTag(const TypeTable& types, TypeId id) {
    id = types.canonicalOf(id);
    const TypeInfo& ti = types.get(id);
    return "YkC_" + sanitizeIdent(ti.mangleName) + "_" + std::to_string(id);
}

std::string cAggregateTag(const TypeTable& types, TypeId id) {
    id = types.canonicalOf(id);
    const TypeInfo& ti = types.get(id);
    if (ti.kind == TypeKind::Struct) {
        return "YkS_" + sanitizeIdent(ti.mangleName) + "_" + std::to_string(id);
    }
    if (ti.kind == TypeKind::InlineArray) {
        return "YkA_" + std::to_string(ti.arrayLen) + "_" + std::to_string(id);
    }
    if (ti.kind == TypeKind::Range) {
        return "YkR_" + std::to_string(id);
    }
    if (ti.kind == TypeKind::Enum && ti.isPayloadEnum) {
        return "YkE_" + sanitizeIdent(ti.mangleName) + "_" + std::to_string(id);
    }
    if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
        return "YkN_" + std::to_string(id);
    }
    return "void";
}

std::string cTypeName(const TypeTable& types, TypeId id) {
    const TypeInfo& ti = types.get(id);
    switch (ti.kind) {
    case TypeKind::Boolean:
        return "uint8_t";
    case TypeKind::I8:
        return "int8_t";
    case TypeKind::I16:
        return "int16_t";
    case TypeKind::I32:
        return "int32_t";
    case TypeKind::I64:
    case TypeKind::NInt:
        return "int64_t";
    case TypeKind::U8:
    case TypeKind::NullableNothing:
        return "uint8_t";
    case TypeKind::U16:
        return "uint16_t";
    case TypeKind::U32:
    case TypeKind::Char:
        return "uint32_t";
    case TypeKind::U64:
    case TypeKind::NUInt:
        return "uint64_t";
    case TypeKind::F32:
        return "float";
    case TypeKind::F64:
        return "double";
    case TypeKind::String:
        return "YkString*";
    case TypeKind::AnyRef:
    case TypeKind::Interface:
        return "void*";
    case TypeKind::NativeHandle:
        return "YkNativeHandle*";
    case TypeKind::Class:
        return types.get(id).isBuiltinArray ? "YkRawArray*" : (cClassTag(types, id) + "*");
    case TypeKind::Function:
        return "YkClosure*";
    case TypeKind::RawArray:
        return "YkRawArray*";
    case TypeKind::TypeWitness:
        return "YkTypeContext";
    case TypeKind::Struct:
    case TypeKind::InlineArray:
    case TypeKind::Range:
        return cAggregateTag(types, id);
    case TypeKind::Enum:
        return ti.isPayloadEnum ? cAggregateTag(types, id) : "int32_t";
    case TypeKind::Nullable:
        return ti.isNullableValue ? cAggregateTag(types, id) : cTypeName(types, ti.elemType);
    case TypeKind::Unit:
        return "uint8_t";
    case TypeKind::Nothing:
    case TypeKind::Invalid:
        return "void";
    }
    return "void";
}

std::string cReturnTypeName(const TypeTable& types, TypeId id) {
    TypeKind k = types.get(id).kind;
    if (k == TypeKind::Unit || k == TypeKind::Nothing || k == TypeKind::Invalid) {
        return "void";
    }
    return cTypeName(types, id);
}

std::string cTypeSuffix(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Boolean:
        return "bool";
    case TypeKind::I8:
        return "i8";
    case TypeKind::I16:
        return "i16";
    case TypeKind::I32:
        return "i32";
    case TypeKind::I64:
    case TypeKind::NInt:
        return "i64";
    case TypeKind::U8:
        return "u8";
    case TypeKind::U16:
        return "u16";
    case TypeKind::U32:
        return "u32";
    case TypeKind::U64:
    case TypeKind::NUInt:
        return "u64";
    case TypeKind::F32:
        return "f32";
    case TypeKind::F64:
        return "f64";
    case TypeKind::Char:
        return "char";
    default:
        return "i32";
    }
}

bool isValueStorageType(const TypeTable& types, TypeId id) {
    TypeKind k = types.get(id).kind;
    return k != TypeKind::Invalid && k != TypeKind::Nothing;
}

std::string escapeLineDirectivePath(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char ch : s) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\r' || ch == '\n') {
            out.push_back(' ');
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

void emitLineDirective(std::ostringstream& out, uint32_t line, const std::string& lineFile) {
    uint32_t useLine = (line > 0) ? line : 1u;
    out << "#line " << useLine << " \"" << lineFile << "\"\n";
}

void collectTopoTypes(const TypeTable& types, TypeId id, std::vector<int>& state, std::vector<TypeId>& order) {
    if (id == INVALID_TYPE_ID || id >= state.size() || state[id] != 0) {
        return;
    }
    state[id] = 1;
    const TypeInfo& ti = types.get(id);
    if (ti.kind == TypeKind::Struct) {
        for (const auto& f : ti.fields) {
            collectTopoTypes(types, f.type, state, order);
        }
        order.push_back(id);
    } else if (ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range) {
        collectTopoTypes(types, ti.elemType, state, order);
        order.push_back(id);
    } else if (ti.kind == TypeKind::Enum && ti.isPayloadEnum) {
        for (const auto& ev : ti.enumVariants) {
            for (const auto& vf : ev.fields) {
                collectTopoTypes(types, vf.type, state, order);
            }
        }
        order.push_back(id);
    } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
        if (types.get(ti.elemType).kind != TypeKind::Unit) {
            collectTopoTypes(types, ti.elemType, state, order);
        }
        order.push_back(id);
    }
    state[id] = 2;
}

std::string emitCIntLiteral(const TypeTable& types, TypeId id, uint64_t raw) {
    switch (types.get(id).kind) {
    case TypeKind::I8:
        return "(int8_t)(uint8_t)" + std::to_string(raw & 0xFFu) + "u";
    case TypeKind::I16:
        return "(int16_t)(uint16_t)" + std::to_string(raw & 0xFFFFu) + "u";
    case TypeKind::I32: {
        int32_t sv = static_cast<int32_t>(static_cast<uint32_t>(raw));
        if (sv == INT32_MIN) {
            return "INT32_MIN";
        }
        return std::to_string(sv);
    }
    case TypeKind::I64:
    case TypeKind::NInt: {
        int64_t sv = static_cast<int64_t>(raw);
        if (sv == INT64_MIN) {
            return "INT64_MIN";
        }
        return std::to_string(sv) + "LL";
    }
    case TypeKind::U8:
        return "(uint8_t)" + std::to_string(raw & 0xFFu) + "u";
    case TypeKind::U16:
        return "(uint16_t)" + std::to_string(raw & 0xFFFFu) + "u";
    case TypeKind::U32:
        return std::to_string(static_cast<uint32_t>(raw)) + "u";
    case TypeKind::U64:
    case TypeKind::NUInt:
        return std::to_string(raw) + "ULL";
    default:
        return std::to_string(raw);
    }
}

bool isCByPtrParam(const TypeTable& types, const LirFunction& fn, size_t pi) {
    if (pi >= fn.paramTypes.size()) {
        return false;
    }
    if (pi == 0 && fn.firstParamIsMutatingRef) {
        return true;
    }
    if (fn.isExternal && pi < fn.externalParamModes.size()) {
        ExternalParamMode m = fn.externalParamModes[pi];
        if (m == ExternalParamMode::Ptr || m == ExternalParamMode::MutPtr) {
            return true;
        }
    }
    if (!fn.isExternal && types.alignOf(fn.paramTypes[pi]) > 16u) {
        return true;
    }
    return false;
}

bool isCConstPtrParam(const TypeTable& types, const LirFunction& fn, size_t pi) {
    if (!isCByPtrParam(types, fn, pi)) {
        return false;
    }
    if (pi == 0 && fn.firstParamIsMutatingRef) {
        return false;
    }
    if (fn.isExternal && pi < fn.externalParamModes.size() && fn.externalParamModes[pi] == ExternalParamMode::MutPtr) {
        return false;
    }
    return true;
}

std::string cParamTypeDecl(const TypeTable& types, const LirFunction& fn, size_t pi) {
    std::string pt = cTypeName(types, fn.paramTypes[pi]);
    if (isCByPtrParam(types, fn, pi)) {
        if (isCConstPtrParam(types, fn, pi)) {
            return "const " + pt + "*";
        }
        return pt + "*";
    }
    return pt;
}

std::string cAbiReturn(const TypeTable& types, const LirFunction& fn) {
    return fn.isSuspend ? "void" : cReturnTypeName(types, fn.returnType);
}

void emitParamList(std::ostream& out, const TypeTable& types, const LirFunction& fn, const char* prefix = "ykc_l") {
    out << "(YkSpace* ykc_sp, uint32_t yk_inst";
    if (fn.isSuspend)
        out << ", void* ykc_out";
    for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi)
        out << ", " << cParamTypeDecl(types, fn, pi) << " " << prefix << pi;
    out << ")";
}

std::string valueTdRef(const TypeTable& types, TypeId tid) {
    return types.isReference(tid) ? "&ykc_td_ref_slot" : "&ykc_td_" + std::to_string(types.canonicalOf(tid));
}

std::string coroValue(const TypeTable& types, TypeId id) {
    if (!types.isValid(id) || id == types.unitType() || id == types.nothingType())
        return "{ 0u, 1u, NULL }";
    return "{ " + std::to_string(types.sizeOf(id)) + "u, " + std::to_string(types.alignOf(id)) + "u, " + (types.hasReferences(id) ? valueTdRef(types, id) : "NULL") + " }";
}

const char* const coroParams = "(YkSpace* ykc_sp, uint32_t yk_inst, uint32_t ykc_state, const void* ykc_data, YkCoroSignal ykc_mode, void* ykc_out)";

void emitCoroReads(std::ostream& out, const LirModule& mod, const std::string& suffix, const std::vector<LirCoroRead>& reads) {
    if (reads.empty())
        return;
    out << "static const YkCoroRead ykc_reads_" << suffix << "[] = {\n";
    for (const auto& read : reads) {
        out << "    { " << read.index << "u, ";
        switch (read.kind) {
        case LirCoroRead::Kind::Global:
            out << "YK_CORO_READ_GLOBAL, 0, { " << valueTdRef(mod.types, mod.globals.at(read.index).type) << " }";
            break;
        case LirCoroRead::Kind::Singleton:
            out << "YK_CORO_READ_SINGLETON, 0, { &ykc_td_ref_slot }";
            break;
        case LirCoroRead::Kind::Import:
            out << "YK_CORO_READ_IMPORT, 0, { NULL }";
            break;
        case LirCoroRead::Kind::Module:
            out << "YK_CORO_READ_MODULE, 0, { NULL }";
            break;
        case LirCoroRead::Kind::Dispatch:
            out << "YK_CORO_READ_DISPATCH, " << read.method << "u, { .iface_id = " << read.ifaceId << "ull }";
            break;
        }
        out << " },\n";
    }
    out << "};\n";
}

void emitCoroFrames(std::ostream& out, const LirModule& mod, const LirFunction& fn, const std::string& sym) {
    const auto& types = mod.types;
    out << "static void ykc_resume_" << fn.id << coroParams << ";\n";
    for (const auto& state : fn.coroStates) {
        const auto& bb = fn.blocks.at(state.block);
        const auto& call = bb.insts.back();
        const std::string suffix = std::to_string(fn.id) + "_" + std::to_string(bb.term.coroState);
        if (!state.slots.empty()) {
            out << "static const YkCoroSlot ykc_slots_" << suffix << "[] = {\n";
            for (const auto& slot : state.slots) {
                TypeId tid = fn.locals[slot.local].type;
                out << "    { " << slot.local << "u, " << slot.offset << "u, " << coroValue(types, tid) << ", " << (tid == types.typeWitnessType() ? "1u" : "0u") << " },\n";
            }
            out << "};\n";
        }
        if (!state.dependencies.empty()) {
            out << "static const char* const ykc_deps_" << suffix << "[] = {\n";
            for (const auto& name : state.dependencies)
                out << "    \"" << escapeCString(name) << "\",\n";
            out << "};\n";
        }
        emitCoroReads(out, mod, suffix, state.reads);
        TypeId result = call.dst == INVALID_LIR_ID ? types.unitType() : fn.locals[call.dst].type;
        uint32_t line = call.loc.line ? call.loc.line : std::max(1u, fn.declLine);
        out << "static const YkCoroFrameDesc ykc_desc_" << suffix << " = {\n"
            << "    " << fn.id << "u, " << bb.term.coroState << "u, " << state.payloadSize << "u, " << state.payloadAlign << "u, " << state.slots.size() << "u, " << static_cast<int32_t>(line) << ", "
            << (state.slots.empty() ? "NULL" : "ykc_slots_" + suffix) << ",\n"
            << "    " << state.resultOffset << "u, " << coroValue(types, result) << ", " << coroValue(types, fn.returnType) << ", " << state.dependencies.size() << "u, " << state.reads.size() << "u, "
            << (state.dependencies.empty() ? "NULL" : "ykc_deps_" + suffix) << ", " << (state.reads.empty() ? "NULL" : "ykc_reads_" + suffix) << ", ykc_resume_" << fn.id << ", &ykc_fi_" << sym << "\n};\n";
    }
}

// 初始入口仅在本次调用中借用参数地址。状态机先复制为独立局部，跨入口只按描述符读写值
void emitCoroEntry(std::ostream& out, const LirModule& mod, const LirFunction& fn, const std::string& sym) {
    const auto& types = mod.types;
    emitCoroFrames(out, mod, fn, sym);
    out << "static inline void " << sym;
    emitParamList(out, types, fn);
    out << " {\n";
    if (!fn.paramTypes.empty()) {
        out << "    const void* ykc_params[] = { ";
        for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi)
            out << (isCByPtrParam(types, fn, pi) ? "ykc_l" : "&ykc_l") << pi << ", ";
        out << "};\n";
    }
    out << "    ykc_resume_" << fn.id << "(ykc_sp, yk_inst, 0u, " << (fn.paramTypes.empty() ? "NULL" : "ykc_params") << ", YK_CORO_RETURNED, ykc_out);\n}\n\n";
}

void restoreCoroLocals(std::ostream& out, const LirFunction& fn) {
    out << "    (void)ykc_data;\n    switch (ykc_state) {\n    case 0u:\n";
    for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi)
        out << "        memcpy(&ykc_l" << pi << ", ((const void* const*)ykc_data)[" << pi << "], sizeof(ykc_l" << pi << "));\n";
    out << "        break;\n";
    for (const auto& state : fn.coroStates) {
        const auto& bb = fn.blocks.at(state.block);
        out << "    case " << bb.term.coroState << "u:\n";
        auto restore = [&](uint32_t local, uint32_t offset) { out << "        memcpy(&ykc_l" << local << ", (const uint8_t*)ykc_data + " << offset << "u, sizeof(ykc_l" << local << "));\n"; };
        for (const auto& slot : state.slots)
            restore(slot.local, slot.offset);
        if (bb.insts.back().dst != INVALID_LIR_ID) {
            out << "        if (ykc_mode != YK_CORO_CANCELLING)\n    ";
            restore(bb.insts.back().dst, state.resultOffset);
        }
        out << "        break;\n";
    }
    out << "    default: yk_panic(ykc_sp, \"invalid coroutine state\");\n    }\n";
}

void emitCoroDispatch(std::ostream& out, const LirFunction& fn) {
    out << "    switch (ykc_state) {\n";
    for (const auto& state : fn.coroStates) {
        const auto& term = fn.blocks.at(state.block).term;
        out << "    case " << term.coroState << "u: if (ykc_mode == YK_CORO_CANCELLING) goto ykc_bb_" << term.targetFalse << "; else goto ykc_bb_" << term.targetTrue << ";\n";
    }
    out << "    default: break;\n    }\n";
}

void emitCoroCheckpoint(std::ostream& out, const LirFunction& fn, const LirTerm& term) {
    const auto& state = fn.coroStates.at(term.coroState - 1u);
    out << "    { void* ykc_payload;\n"
        << "      YkCoroSignal ykc_action = ykc_rt.coro_checkpoint(ykc_sp, yk_inst, &ykc_desc_" << fn.id << "_" << term.coroState << ", &ykc_payload);\n"
        << "      if (ykc_action == YK_CORO_CANCELLING) goto ykc_bb_" << term.targetFalse << ";\n"
        << "      if (ykc_action == YK_CORO_SUSPENDED) {\n";
    for (const auto& slot : state.slots)
        out << "        memcpy((uint8_t*)ykc_payload + " << slot.offset << "u, &ykc_l" << slot.local << ", sizeof(ykc_l" << slot.local << "));\n";
    out << "        yk_frame_pop(ykc_sp, &ykc_frame);\n        return;\n      }\n    }\n    goto ykc_bb_" << term.targetTrue << ";\n";
}

} // namespace

C11EmitOutput emitC11(const LirModule& mod) {
    C11EmitOutput result;
    result.moduleSymbol = mangleModuleDescriptor(mod.moduleName);

    std::vector<std::string> funcSymbols;
    funcSymbols.reserve(mod.functions.size());
    const auto& nativeReqs = mod.nativeRequirements;
    struct ExternalImportEntry {
        std::string dll;
        std::string symbol;
    };
    std::vector<ExternalImportEntry> externalImports;
    std::unordered_map<std::string, uint32_t> externalMap;
    std::vector<uint32_t> funcExternalIndices(mod.functions.size(), INVALID_LIR_ID);
    std::unordered_set<std::string> seenFuncSymbols;
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        std::string ns = fn.isPrelude ? "prelude" : fn.ownerNamespace;
        std::string sym = mangleFuncSymbol(mod.moduleName, ns, fn.name, fn.paramTypes, mod.types, fn.isInit);
        if (!seenFuncSymbols.insert(sym).second) {
            sym += "_" + std::to_string(fi);
            seenFuncSymbols.insert(sym);
        }
        funcSymbols.push_back(std::move(sym));
        if (fn.isExternal && !fn.isImported) {
            std::string key = fn.externalDll + '\0' + fn.externalSymbol;
            auto it = externalMap.find(key);
            if (it != externalMap.end()) {
                funcExternalIndices[fi] = it->second;
            } else {
                uint32_t eidx = static_cast<uint32_t>(externalImports.size());
                externalImports.push_back(ExternalImportEntry{fn.externalDll, fn.externalSymbol});
                externalMap.emplace(std::move(key), eidx);
                funcExternalIndices[fi] = eidx;
            }
        }
    }

    std::ostringstream out;
    out << "#ifdef _MSC_VER\n";
    out << "#pragma warning(disable : 4324 4505 4702)\n";
    out << "#endif\n";
    out << "#ifdef __clang__\n";
    out << "#pragma clang diagnostic ignored \"-Wunused-function\"\n";
    out << "#pragma clang diagnostic ignored \"-Wunused-const-variable\"\n";
    out << "#endif\n\n";
    out << "#include <float.h>\n";
    out << "#include <limits.h>\n";
    out << "#include <stddef.h>\n";
    out << "#include <stdint.h>\n";
    out << "#include \"yaniko/aot.h\"\n\n";
    // 导出键与检查点来自生成 C 时的编译器，替换头文件不能给旧契约重新标版
    out << "#if YK_RUNTIME_ABI_VERSION != " << YK_RUNTIME_ABI_VERSION << "u\n#error Runtime image ABI mismatch. Regenerate C with a matching compiler.\n#endif\n\n";

    // 位模式转浮点辅助（零误差保留 -0.0 / NaN / Inf / DBL_TRUE_MIN 并避开 MSVC 常量警告）
    out << "static inline float ykrt_c_bits_to_f32(uint32_t bits) {\n";
    out << "    float v;\n    memcpy(&v, &bits, sizeof(v));\n    return v;\n}\n\n";
    out << "static inline double ykrt_c_bits_to_f64(uint64_t bits) {\n";
    out << "    double v;\n    memcpy(&v, &bits, sizeof(v));\n    return v;\n}\n\n";

    // 防 UB 有符号算术、移位与除零检查辅助函数
    out << "#define YKRT_DEF_SIGNED_OPS(T, U, UTMP, MINV, BITS) \\\n";
    out << "static inline T ykrt_c_neg_##T(T a) { return (T)(U)(0u - (UTMP)(U)a); } \\\n";
    out << "static inline T ykrt_c_add_##T(T a, T b) { return (T)(U)((UTMP)(U)a + (UTMP)(U)b); } \\\n";
    out << "static inline T ykrt_c_sub_##T(T a, T b) { return (T)(U)((UTMP)(U)a - (UTMP)(U)b); } \\\n";
    out << "static inline T ykrt_c_mul_##T(T a, T b) { return (T)(U)((UTMP)(U)a * (UTMP)(U)b); } \\\n";
    out << "static inline T ykrt_c_div_##T(YkSpace* sp, T a, T b) { if (b == 0) { yk_panic(sp, \"integer division by zero\"); } if (a == (MINV) && b == -1) { return (MINV); } return (T)(a / b); } \\\n";
    out << "static inline T ykrt_c_rem_##T(YkSpace* sp, T a, T b) { if (b == 0) { yk_panic(sp, \"integer division by zero\"); } if (a == (MINV) && b == -1) { return 0; } return (T)(a % b); } \\\n";
    out << "static inline T ykrt_c_shl_##T(T a, int32_t n) { return (T)(U)((UTMP)(U)a << ((uint32_t)n & ((BITS) - 1u))); } \\\n";
    out << "static inline T ykrt_c_shr_##T(T a, int32_t n) { uint32_t k = (uint32_t)n & ((BITS) - 1u); U u = (U)a; U fill = (a < 0 && k > 0u) ? (U)(~(U)0 << ((BITS) - k)) : (U)0; return (T)((u >> k) | fill); } \\\n";
    out << "static inline T ykrt_c_ushr_##T(T a, int32_t n) { return (T)((U)a >> ((uint32_t)n & ((BITS) - 1u))); }\n\n";

    out << "#define YKRT_DEF_UNSIGNED_OPS(U, UTMP, BITS) \\\n";
    out << "static inline U ykrt_c_add_##U(U a, U b) { return (U)((UTMP)a + (UTMP)b); } \\\n";
    out << "static inline U ykrt_c_sub_##U(U a, U b) { return (U)((UTMP)a - (UTMP)b); } \\\n";
    out << "static inline U ykrt_c_mul_##U(U a, U b) { return (U)((UTMP)a * (UTMP)b); } \\\n";
    out << "static inline U ykrt_c_div_##U(YkSpace* sp, U a, U b) { if (b == 0) { yk_panic(sp, \"integer division by zero\"); } return (U)(a / b); } \\\n";
    out << "static inline U ykrt_c_rem_##U(YkSpace* sp, U a, U b) { if (b == 0) { yk_panic(sp, \"integer division by zero\"); } return (U)(a % b); } \\\n";
    out << "static inline U ykrt_c_shl_##U(U a, int32_t n) { return (U)((UTMP)a << ((uint32_t)n & ((BITS) - 1u))); } \\\n";
    out << "static inline U ykrt_c_shr_##U(U a, int32_t n) { return (U)(a >> ((uint32_t)n & ((BITS) - 1u))); } \\\n";
    out << "static inline U ykrt_c_ushr_##U(U a, int32_t n) { return (U)(a >> ((uint32_t)n & ((BITS) - 1u))); }\n\n";

    out << "YKRT_DEF_SIGNED_OPS(int8_t, uint8_t, uint32_t, INT8_MIN, 8u)\n";
    out << "YKRT_DEF_SIGNED_OPS(int16_t, uint16_t, uint32_t, INT16_MIN, 16u)\n";
    out << "YKRT_DEF_SIGNED_OPS(int32_t, uint32_t, uint32_t, INT32_MIN, 32u)\n";
    out << "YKRT_DEF_SIGNED_OPS(int64_t, uint64_t, uint64_t, INT64_MIN, 64u)\n";
    out << "YKRT_DEF_UNSIGNED_OPS(uint8_t, uint32_t, 8u)\n";
    out << "YKRT_DEF_UNSIGNED_OPS(uint16_t, uint32_t, 16u)\n";
    out << "YKRT_DEF_UNSIGNED_OPS(uint32_t, uint32_t, 32u)\n";
    out << "YKRT_DEF_UNSIGNED_OPS(uint64_t, uint64_t, 64u)\n\n";

    // 前置声明所有引用类结构体指针（打破 class 间及 class 与 struct 间的循环引用）
    const auto& allTypes = mod.types.allTypes();
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind == TypeKind::Class && !ti.isBuiltinArray && ti.canonicalTypeId == INVALID_TYPE_ID) {
            std::string ctag = cClassTag(mod.types, tid);
            out << "typedef struct " << ctag << " " << ctag << ";\n";
        }
    }
    out << "\n";

    // 按拓扑顺序输出全部 Struct / InlineArray / Range 的 C 结构体定义
    std::vector<int> topoState(allTypes.size(), 0);
    std::vector<TypeId> topoOrder;
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        collectTopoTypes(mod.types, tid, topoState, topoOrder);
    }

    for (TypeId tid : topoOrder) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.canonicalTypeId != INVALID_TYPE_ID) {
            continue;
        }
        std::string tag = cAggregateTag(mod.types, tid);
        if (ti.kind == TypeKind::Struct) {
            out << "typedef struct " << tag << " {\n";
            if (ti.fields.empty()) {
                if (ti.explicitAlign > 1u) {
                    out << "    _Alignas(" << ti.explicitAlign << ") uint8_t ykc_dummy;\n";
                } else {
                    out << "    uint8_t ykc_dummy;\n";
                }
            } else {
                for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
                    const auto& f = ti.fields[fi];
                    uint32_t fieldAlign = f.explicitAlign;
                    if (fi == 0 && ti.explicitAlign > fieldAlign) {
                        fieldAlign = ti.explicitAlign;
                    }
                    out << "    ";
                    if (fieldAlign > 1u) {
                        out << "_Alignas(" << fieldAlign << ") ";
                    }
                    out << cTypeName(mod.types, f.type) << " f_" << fi << ";\n";
                }
            }
            out << "} " << tag << ";\n\n";
        } else if (ti.kind == TypeKind::InlineArray) {
            out << "typedef struct " << tag << " {\n";
            out << "    " << cTypeName(mod.types, ti.elemType) << " data[" << ti.arrayLen << "];\n";
            out << "} " << tag << ";\n\n";
        } else if (ti.kind == TypeKind::Range) {
            std::string et = cTypeName(mod.types, ti.elemType);
            out << "typedef struct " << tag << " {\n";
            out << "    " << et << " start;\n";
            out << "    " << et << " end;\n";
            out << "    uint64_t step;\n";
            out << "    uint8_t is_down;\n";
            out << "    uint8_t is_empty;\n";
            out << "} " << tag << ";\n\n";

            bool isSigned = mod.types.isSignedInt(ti.elemType);
            out << "static inline " << tag << " ykrt_c_range_make_" << tag << "(" << et << " a, " << et << " b, uint8_t kind) {\n";
            out << "    " << tag << " r;\n";
            out << "    r.start = a;\n";
            out << "    r.end = b;\n";
            out << "    r.step = 1ULL;\n";
            out << "    r.is_down = (uint8_t)(kind == 2u);\n";
            out << "    r.is_empty = 0u;\n";
            out << "    if (kind == 0u) {\n";
            out << "        r.is_empty = (uint8_t)(a > b);\n";
            out << "    } else if (kind == 1u) {\n";
            out << "        if (a >= b) { r.is_empty = 1u; r.end = a; } else { r.end = (" << et << ")(b - 1); }\n";
            out << "    } else {\n";
            out << "        r.is_empty = (uint8_t)(a < b);\n";
            out << "    }\n";
            out << "    return r;\n";
            out << "}\n\n";

            out << "static inline " << tag << " ykrt_c_range_step_" << tag << "(YkSpace* sp, " << tag << " r, int64_t step_sv) {\n";
            out << "    if (step_sv <= 0) { yk_panic(sp, \"range step must be positive\"); }\n";
            out << "    uint64_t step_u = (uint64_t)step_sv;\n";
            out << "    r.step = step_u;\n";
            out << "    if (!r.is_empty) {\n";
            if (isSigned) {
                out << "        uint64_t ss = (uint64_t)(int64_t)r.start;\n";
                out << "        uint64_t ee = (uint64_t)(int64_t)r.end;\n";
                out << "        uint64_t diff = r.is_down ? (ss - ee) : (ee - ss);\n";
                out << "        uint64_t adj = (diff / step_u) * step_u;\n";
                out << "        r.end = (" << et << ")(int64_t)(r.is_down ? (ss - adj) : (ss + adj));\n";
            } else {
                out << "        uint64_t ss = (uint64_t)r.start;\n";
                out << "        uint64_t ee = (uint64_t)r.end;\n";
                out << "        uint64_t diff = r.is_down ? (ss - ee) : (ee - ss);\n";
                out << "        uint64_t adj = (diff / step_u) * step_u;\n";
                out << "        r.end = (" << et << ")(r.is_down ? (ss - adj) : (ss + adj));\n";
            }
            out << "    }\n";
            out << "    return r;\n";
            out << "}\n\n";

            out << "static inline uint8_t ykrt_c_range_contains_" << tag << "(" << et << " x, " << tag << " r) {\n";
            out << "    if (r.is_empty) { return 0u; }\n";
            if (isSigned) {
                out << "    if (!r.is_down) { return (uint8_t)(x >= r.start && x <= r.end && (((uint64_t)(int64_t)x - (uint64_t)(int64_t)r.start) % r.step == 0ULL)); }\n";
                out << "    return (uint8_t)(x <= r.start && x >= r.end && (((uint64_t)(int64_t)r.start - (uint64_t)(int64_t)x) % r.step == 0ULL));\n";
            } else {
                out << "    if (!r.is_down) { return (uint8_t)(x >= r.start && x <= r.end && (((uint64_t)x - (uint64_t)r.start) % r.step == 0ULL)); }\n";
                out << "    return (uint8_t)(x <= r.start && x >= r.end && (((uint64_t)r.start - (uint64_t)x) % r.step == 0ULL));\n";
            }
            out << "}\n\n";
        } else if (ti.kind == TypeKind::Enum && ti.isPayloadEnum) {
            out << "typedef struct " << tag << " {\n";
            out << "    uint32_t tag;\n";
            out << "    union {\n";
            for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                const auto& ev = ti.enumVariants[vi];
                if (ev.fields.empty()) {
                    continue;
                }
                out << "        struct {\n";
                for (size_t fi = 0; fi < ev.fields.size(); ++fi) {
                    out << "            " << cTypeName(mod.types, ev.fields[fi].type) << " f_" << fi << ";\n";
                }
                out << "        } v_" << vi << ";\n";
            }
            out << "    } u;\n";
            out << "} " << tag << ";\n\n";
        } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
            out << "typedef struct " << tag << " {\n";
            if (mod.types.get(ti.elemType).kind != TypeKind::Unit) {
                out << "    " << cTypeName(mod.types, ti.elemType) << " value;\n";
            }
            out << "    uint8_t has;\n";
            out << "} " << tag << ";\n\n";
        }
    }

    // 输出全部引用类（class / object / companion / 匿名对象）C 结构体定义
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind != TypeKind::Class || ti.isBuiltinArray || ti.canonicalTypeId != INVALID_TYPE_ID) {
            continue;
        }
        std::string ctag = cClassTag(mod.types, tid);
        out << "typedef struct " << ctag << " {\n";
        out << "    YkObjHeader ykc_hdr;\n";
        out << "    uint32_t ykc_idhash;\n";
        for (size_t fi = 0; fi < ti.fields.size(); ++fi) {
            const auto& f = ti.fields[fi];
            out << "    ";
            if (f.explicitAlign > 1u) {
                out << "_Alignas(" << f.explicitAlign << ") ";
            }
            out << cTypeName(mod.types, f.type) << " f_" << fi << ";\n";
        }
        out << "} " << ctag << ";\n\n";
    }

    if (!mod.globals.empty()) {
        out << "typedef struct YkGlobals_" << sanitizeIdent(mod.moduleName) << " {\n";
        for (const auto& g : mod.globals) {
            out << "    ";
            if (g.explicitAlign > 1u) {
                out << "_Alignas(" << g.explicitAlign << ") ";
            }
            if (!isValueStorageType(mod.types, g.type)) {
                out << "uint8_t g_" << g.id << ";\n";
            } else {
                out << cTypeName(mod.types, g.type) << " g_" << g.id << ";\n";
            }
        }
        out << "} YkGlobals_" << sanitizeIdent(mod.moduleName) << ";\n\n";
    }
    // 前置声明全部生成函数与虚表包装函数
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (fn.isImported) {
            continue;
        }
        // 对仅有类型上下文的共享工厂保留调用边界，避免优化器在每个实参处展开整段分配逻辑
        if (fn.paramTypes.size() == 1 && fn.paramTypes.front() == mod.types.typeWitnessType())
            out << "YKRT_NOINLINE ";
        out << "static inline " << cAbiReturn(mod.types, fn) << " " << funcSymbols[fi];
        emitParamList(out, mod.types, fn);
        out << ";\n";
        if (fn.isClosureEntry) {
            out << "static void ykc_clo_" << fi << "(YkSpace* ykc_sp, void* ykc_env, void* ykc_vm_ctx, const void* ykc_args, void* ykc_ret);\n";
        }
    }
    out << "\n";

    // 预生成本模块用到的全部 std.ffi 原生回调静态签名描述符表
    std::unordered_map<TypeId, uint32_t> callbackSigIndexByType;
    std::vector<ComputedCallbackSig> emittedCallbackSigs;
    for (const auto& fn : mod.functions) {
        if (fn.isImported) {
            continue;
        }
        for (const auto& bb : fn.blocks) {
            for (const auto& inst : bb.insts) {
                if (inst.op == LirOp::CallbackAlloc && mod.types.isValid(inst.srcType)) {
                    if (callbackSigIndexByType.find(inst.srcType) == callbackSigIndexByType.end()) {
                        uint32_t idx = static_cast<uint32_t>(emittedCallbackSigs.size());
                        callbackSigIndexByType.emplace(inst.srcType, idx);
                        emittedCallbackSigs.push_back(computeCallbackSigDesc(mod.types, inst.srcType));
                    }
                }
            }
        }
    }
    for (size_t csi = 0; csi < emittedCallbackSigs.size(); ++csi) {
        const auto& cs = emittedCallbackSigs[csi];
        if (!cs.params.empty()) {
            out << "static const YkCallbackParamDesc ykc_cb_params_" << csi << "[" << cs.params.size() << "] = {\n";
            for (size_t pi = 0; pi < cs.params.size(); ++pi) {
                const auto& p = cs.params[pi];
                out << "    { " << static_cast<uint32_t>(p.runtimeKind) << "u, " << static_cast<uint32_t>(p.hfaKind) << "u, " << static_cast<uint32_t>(p.hfaCount) << "u, " << static_cast<uint32_t>(p.align) << "u, "
                    << static_cast<uint32_t>(p.size) << "u, " << static_cast<uint32_t>(p.frameOffset) << "u },\n";
            }
            out << "};\n";
        }
        out << "static const YkCallbackSigDesc ykc_cb_sig_" << csi << " = { " << cs.params.size() << "u, " << static_cast<uint32_t>(cs.retRuntimeKind) << "u, " << static_cast<uint32_t>(cs.retHfaKind) << "u, "
            << static_cast<uint32_t>(cs.retHfaCount) << "u, " << static_cast<uint32_t>(cs.retAlign) << "u, 0u, " << static_cast<uint32_t>(cs.retSize) << "u, " << static_cast<uint32_t>(cs.argsFrameSize) << "u, "
            << static_cast<uint32_t>(cs.argsFrameAlign) << "u, " << (cs.params.empty() ? "NULL" : ("ykc_cb_params_" + std::to_string(csi))) << " };\n";
    }
    if (!emittedCallbackSigs.empty()) {
        out << "\n";
    }

    // 收集需要输出 YkTypeDesc 的值类型（供 Class/Global sub_fields 与 YkFrame::typed_roots 使用）
    std::vector<bool> needsValueTd(allTypes.size(), false);
    auto markValueTdRec = [&](auto& self, TypeId tid) -> void {
        if (!mod.types.isValid(tid)) {
            return;
        }
        tid = mod.types.canonicalOf(tid);
        if (tid >= needsValueTd.size()) {
            return;
        }
        const TypeInfo& ti = mod.types.get(tid);
        if (mod.types.isReference(tid) || !ti.hasRefs) {
            return;
        }
        if (needsValueTd[tid]) {
            return;
        }
        needsValueTd[tid] = true;
        if (ti.kind == TypeKind::InlineArray || (ti.kind == TypeKind::Nullable && ti.isNullableValue)) {
            self(self, ti.elemType);
        }
        for (const auto& sf : ti.subFields) {
            self(self, sf.type);
        }
        for (const auto& ev : ti.enumVariants) {
            for (const auto& sf : ev.subFields) {
                self(self, sf.type);
            }
        }
    };
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind == TypeKind::Class) {
            if (ti.isBuiltinArray) {
                if (mod.types.isValid(ti.elemType) && mod.types.get(ti.elemType).hasRefs) {
                    markValueTdRec(markValueTdRec, ti.elemType);
                }
            } else {
                for (const auto& sf : ti.subFields) {
                    markValueTdRec(markValueTdRec, sf.type);
                }
            }
        } else if (ti.kind == TypeKind::RawArray) {
            if (mod.types.isValid(ti.elemType) && mod.types.get(ti.elemType).hasRefs) {
                markValueTdRec(markValueTdRec, ti.elemType);
            }
        }
    }
    for (const auto& g : mod.globals) {
        const TypeInfo& gti = mod.types.get(g.type);
        if (gti.hasRefs && (gti.hasConditionalRefs || !gti.subFields.empty() || gti.refOffsets.empty())) {
            markValueTdRec(markValueTdRec, g.type);
        }
    }
    std::vector<TypeId> nativeResultRoots(nativeReqs.size(), INVALID_TYPE_ID);
    for (const auto& fn : mod.functions) {
        if (fn.isNative && fn.isSuspend && !fn.isImported && mod.types.hasReferences(fn.returnType)) {
            nativeResultRoots.at(fn.nativeIndex) = fn.returnType;
            markValueTdRec(markValueTdRec, fn.returnType);
        }
        if (!fn.coroStates.empty())
            markValueTdRec(markValueTdRec, fn.returnType);
        for (const auto& loc : fn.locals) {
            if (!mod.types.hasReferences(loc.type)) {
                continue;
            }
            const TypeInfo& lti = mod.types.get(loc.type);
            bool directRef = (mod.types.isReference(loc.type) && !loc.isMutatingThis);
            bool plainStruct = (!lti.hasConditionalRefs && lti.subFields.empty() && !lti.refOffsets.empty());
            if (!directRef && (!plainStruct || !fn.coroStates.empty())) {
                markValueTdRec(markValueTdRec, loc.type);
            }
        }
    }
    for (const auto& ht : mod.hostTypeContracts) {
        if ((ht.kind == HostContractTypeKind::Struct || ht.kind == HostContractTypeKind::Enum) && mod.types.isValid(ht.typeIdInModule) && mod.types.get(ht.typeIdInModule).hasRefs) {
            markValueTdRec(markValueTdRec, ht.typeIdInModule);
        }
    }

    // 统一参数帧按自然对齐紧密排列，末尾不含结构体尾部填充：入口包装只读到最后一个参数的末尾
    auto argFrameReadSize = [](const std::string& structTag, size_t lastIndex) -> std::string {
        std::string last = "p_" + std::to_string(lastIndex);
        return "offsetof(" + structTag + ", " + last + ") + sizeof(((" + structTag + "*)0)->" + last + ")";
    };

    // 模块类型描述符表：每个静态描述符记录自身序号，运行时据此为每个装载实例克隆副本
    std::vector<std::string> tdTableSyms;
    // 描述符尾部：模块内序号、实例号占位与声明模块（失败来源按声明归属判定）
    auto tdIndexTail = [&](const std::string& sym, TypeId declTid = INVALID_TYPE_ID) -> std::string {
        tdTableSyms.push_back(sym);
        std::string decl = "NULL";
        if (declTid != INVALID_TYPE_ID && declTid < mod.typeMigrationMetas.size()) {
            const std::string& dm = mod.typeMigrationMetas[declTid].declModule;
            decl = "\"" + escapeCString(dm.empty() ? mod.moduleName : dm) + "\"";
        }
        std::string projection = "NULL";
        if (mod.types.isValid(declTid) && !mod.types.get(mod.types.canonicalOf(declTid)).projectionSig.empty())
            projection = "\"" + escapeCString(mod.types.get(mod.types.canonicalOf(declTid)).projectionSig) + "\"";
        std::string offsets = "NULL";
        if (mod.types.isValid(declTid) && mod.types.get(declTid).kind == TypeKind::Class) {
            std::string values;
            size_t count = 0;
            for (const auto& field : mod.types.get(declTid).fields)
                if (field.type == mod.types.typeWitnessType()) {
                    values += ", " + std::to_string(field.offset) + "u";
                    ++count;
                }
            if (count)
                offsets = "(const uint32_t[]){ " + std::to_string(count) + "u" + values + " }";
        }
        return ", " + std::to_string(tdTableSyms.size() - 1u) + "u, 0u, " + decl + ", " + projection + ", " + offsets + ", " + std::to_string(mod.types.isValid(declTid) ? mod.types.get(declTid).equalityParamMask : 0u) + "ULL";
    };

    auto tdRefExpr = [&](TypeId tid) { return valueTdRef(mod.types, tid); };

    out << "static const YkTypeDesc ykc_td_ref_slot = { 0ULL, \"AnyRef\", YK_TYPE_ANYREF, (uint32_t)sizeof(void*), (uint32_t)_Alignof(void*), 0u, NULL, 0u, 0u, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL, 0ULL"
        << tdIndexTail("ykc_td_ref_slot") << " };\n\n";

    for (TypeId tid : topoOrder) {
        if (!needsValueTd[tid]) {
            continue;
        }
        const TypeInfo& ti = mod.types.get(tid);
        if (!ti.refOffsets.empty()) {
            out << "static const uint32_t ykc_val_refs_" << tid << "[] = { ";
            for (size_t ri = 0; ri < ti.refOffsets.size(); ++ri) {
                if (ri > 0) {
                    out << ", ";
                }
                out << ti.refOffsets[ri] << "u";
            }
            out << " };\n";
        }
        if (!ti.subFields.empty()) {
            out << "static const YkGcSubField ykc_val_subs_" << tid << "[] = {\n";
            for (size_t si = 0; si < ti.subFields.size(); ++si) {
                const auto& sf = ti.subFields[si];
                out << "    { " << sf.offset << "u, " << sf.count << "u, " << sf.stride << "u, " << tdRefExpr(sf.type) << " }";
                if (si + 1 < ti.subFields.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "};\n";
        }
        if (ti.kind == TypeKind::Enum && ti.isPayloadEnum && !ti.enumVariants.empty()) {
            for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                const auto& ev = ti.enumVariants[vi];
                if (!ev.refOffsets.empty()) {
                    out << "static const uint32_t ykc_ev_refs_" << tid << "_" << vi << "[] = { ";
                    for (size_t ri = 0; ri < ev.refOffsets.size(); ++ri) {
                        if (ri > 0) {
                            out << ", ";
                        }
                        out << ev.refOffsets[ri] << "u";
                    }
                    out << " };\n";
                }
                if (!ev.subFields.empty()) {
                    out << "static const YkGcSubField ykc_ev_subs_" << tid << "_" << vi << "[] = {\n";
                    for (size_t si = 0; si < ev.subFields.size(); ++si) {
                        const auto& sf = ev.subFields[si];
                        out << "    { " << sf.offset << "u, " << sf.count << "u, " << sf.stride << "u, " << tdRefExpr(sf.type) << " }";
                        if (si + 1 < ev.subFields.size()) {
                            out << ",";
                        }
                        out << "\n";
                    }
                    out << "};\n";
                }
            }
            out << "static const YkEnumVariantGcDesc ykc_ev_tbl_" << tid << "[] = {\n";
            for (size_t vi = 0; vi < ti.enumVariants.size(); ++vi) {
                const auto& ev = ti.enumVariants[vi];
                out << "    { " << ev.refOffsets.size() << "u, " << (!ev.refOffsets.empty() ? ("ykc_ev_refs_" + std::to_string(tid) + "_" + std::to_string(vi)) : "NULL") << ", " << ev.subFields.size() << "u, "
                    << (!ev.subFields.empty() ? ("ykc_ev_subs_" + std::to_string(tid) + "_" + std::to_string(vi)) : "NULL") << " }";
                if (vi + 1 < ti.enumVariants.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "};\n";
        }
        const char* rtKind = "YK_TYPE_STRUCT";
        if (ti.kind == TypeKind::InlineArray) {
            rtKind = "YK_TYPE_ARRAY";
        } else if (ti.kind == TypeKind::Nullable && ti.isNullableValue) {
            rtKind = "YK_TYPE_NULLABLE_VALUE";
        } else if (ti.kind == TypeKind::Enum && ti.isPayloadEnum) {
            rtKind = "YK_TYPE_ENUM";
        }
        std::string elemTdExpr = (mod.types.isValid(ti.elemType) && (ti.kind == TypeKind::InlineArray || (ti.kind == TypeKind::Nullable && ti.isNullableValue))) ? tdRefExpr(ti.elemType) : "NULL";
        out << "static const YkTypeDesc ykc_td_" << tid << " = { "
            << "0x" << std::hex << ti.typeHash << std::dec << "ULL, "
            << "\"" << escapeCString(ti.name) << "\", " << rtKind << ", " << ti.size << "u, " << ti.align << "u, " << ti.refOffsets.size() << "u, " << (!ti.refOffsets.empty() ? ("ykc_val_refs_" + std::to_string(tid)) : "NULL") << ", "
            << "0u, 0u, 0u, NULL, NULL, 0u, NULL, NULL, " << ti.subFields.size() << "u, " << (!ti.subFields.empty() ? ("ykc_val_subs_" + std::to_string(tid)) : "NULL") << ", " << ti.nullableHasOffset << "u, " << ti.elemStride << "u, "
            << ti.arrayLen << "u, " << elemTdExpr << ", " << (ti.kind == TypeKind::Enum && ti.isPayloadEnum ? ti.enumVariants.size() : 0u) << "u, "
            << (ti.kind == TypeKind::Enum && ti.isPayloadEnum && !ti.enumVariants.empty() ? ("ykc_ev_tbl_" + std::to_string(tid)) : "NULL") << ", 0ULL" << tdIndexTail("ykc_td_" + std::to_string(tid), tid) << " };\n\n";
    }

    // 输出 RawArray 类型描述符（含元素 stride、对齐与精确 GC 扫描 elem_desc）
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind != TypeKind::RawArray) {
            continue;
        }
        std::string elemTdExpr = (mod.types.isValid(ti.elemType) && mod.types.get(ti.elemType).hasRefs) ? tdRefExpr(ti.elemType) : "NULL";
        out << "static const YkTypeDesc ykc_raw_arr_td_" << tid << " = { "
            << "0x" << std::hex << ti.typeHash << std::dec << "ULL, "
            << "\"" << escapeCString(ti.name) << "\", YK_TYPE_RAW_ARRAY, 8u, 8u, 0u, NULL, 24u, " << ti.heapAlign << "u, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, 0u, " << ti.elemStride << "u, 0u, " << elemTdExpr << ", 0u, NULL, 0ULL"
            << tdIndexTail("ykc_raw_arr_td_" + std::to_string(tid), tid) << " };\n";
    }
    out << "\n";

    // 收集所有需要虚分派包装的函数并输出前置声明
    std::vector<uint32_t> vwrapFuncOrder;
    std::unordered_map<uint32_t, bool> vwrapFuncSeen;
    auto markVWrapFunc = [&](uint32_t fid) {
        if (fid != INVALID_LIR_ID && fid < mod.functions.size() && vwrapFuncSeen.emplace(fid, true).second) {
            vwrapFuncOrder.push_back(fid);
        }
    };
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind != TypeKind::Class) {
            continue;
        }
        if (ti.hasBaseVTable) {
            for (uint32_t bi = 0; bi < 3u; ++bi) {
                markVWrapFunc(ti.baseVTable[bi]);
            }
        }
        for (const auto& iti : ti.itable) {
            for (uint32_t fid : iti.methodFuncIds) {
                markVWrapFunc(fid);
            }
        }
    }
    for (uint32_t fid : vwrapFuncOrder) {
        out << "static void ykc_vwrap_fn_" << fid << "(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret);\n";
    }
    if (!vwrapFuncOrder.empty()) {
        out << "\n";
    }

    // 为所有引用类输出 YkTypeDesc（含固定 3 槽 base_vtable 与 itable）
    for (TypeId tid = 1; tid < static_cast<TypeId>(allTypes.size()); ++tid) {
        const TypeInfo& ti = mod.types.get(tid);
        if (ti.kind != TypeKind::Class || ti.canonicalTypeId != INVALID_TYPE_ID) {
            continue;
        }
        std::string ctag = cClassTag(mod.types, tid);
        if (!ti.heapRefOffsets.empty()) {
            out << "static const uint32_t ykc_cls_refs_" << tid << "[] = { ";
            for (size_t ri = 0; ri < ti.heapRefOffsets.size(); ++ri) {
                if (ri > 0) {
                    out << ", ";
                }
                out << ti.heapRefOffsets[ri] << "u";
            }
            out << " };\n";
        }
        if (!ti.subFields.empty()) {
            out << "static const YkGcSubField ykc_cls_subs_" << tid << "[] = {\n";
            for (size_t si = 0; si < ti.subFields.size(); ++si) {
                const auto& sf = ti.subFields[si];
                out << "    { " << sf.offset << "u, " << sf.count << "u, " << sf.stride << "u, " << tdRefExpr(sf.type) << " }";
                if (si + 1 < ti.subFields.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "};\n";
        }
        if (!ti.interfaceTypeHashes.empty()) {
            out << "static const uint64_t ykc_cls_ifaces_" << tid << "[] = { ";
            for (size_t ii = 0; ii < ti.interfaceTypeHashes.size(); ++ii) {
                if (ii > 0) {
                    out << ", ";
                }
                out << "0x" << std::hex << ti.interfaceTypeHashes[ii] << std::dec << "ULL";
            }
            out << " };\n";
        }
        auto emitMethods = [&](const auto& methods) {
            for (size_t i = 0; i < std::size(methods); ++i) {
                const uint32_t fid = methods[i];
                if (fid != INVALID_LIR_ID && fid < mod.functions.size())
                    out << "    { ykc_vwrap_fn_" << fid << ", UINT32_MAX, " << (mod.functions[fid].keepsReceiverLocal ? 1 : 0) << "u }";
                else
                    out << "    { NULL, UINT32_MAX, 0u }";
                out << (i + 1 < std::size(methods) ? ",\n" : "\n");
            }
            out << "};\n";
        };
        if (ti.hasBaseVTable) {
            out << "static const YkVMethodEntry ykc_cls_bvt_" << tid << "[YK_BASE_VTABLE_COUNT] = {\n";
            emitMethods(ti.baseVTable);
        }
        if (!ti.itable.empty()) {
            for (size_t ii = 0; ii < ti.itable.size(); ++ii) {
                const auto& iti = ti.itable[ii];
                if (!iti.methodFuncIds.empty()) {
                    out << "static const YkVMethodEntry ykc_cls_itm_" << tid << "_" << ii << "[] = {\n";
                    emitMethods(iti.methodFuncIds);
                }
            }
            out << "static const YkITableEntry ykc_cls_itable_" << tid << "[] = {\n";
            for (size_t ii = 0; ii < ti.itable.size(); ++ii) {
                const auto& iti = ti.itable[ii];
                out << "    { 0x" << std::hex << iti.ifaceTypeHash << std::dec << "ULL, " << iti.methodFuncIds.size() << "u, 0u, " << (!iti.methodFuncIds.empty() ? ("ykc_cls_itm_" + std::to_string(tid) + "_" + std::to_string(ii)) : "NULL")
                    << " }";
                if (ii + 1 < ti.itable.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "};\n";
        }
        if (ti.isBuiltinArray) {
            std::string elemTdExpr = (mod.types.isValid(ti.elemType) && mod.types.get(ti.elemType).hasRefs) ? tdRefExpr(ti.elemType) : "NULL";
            out << "static const YkTypeDesc ykc_td_" << tid << " = { "
                << "0x" << std::hex << ti.typeHash << std::dec << "ULL, "
                << "\"" << escapeCString(mod.types.runtimeNameOf(tid)) << "\", "
                << "YK_TYPE_RAW_ARRAY, "
                << "8u, 8u, 0u, NULL, "
                << "24u, " << ti.heapAlign << "u, " << ti.interfaceTypeHashes.size() << "u, " << (!ti.interfaceTypeHashes.empty() ? ("ykc_cls_ifaces_" + std::to_string(tid)) : "NULL") << ", "
                << (ti.hasBaseVTable ? ("ykc_cls_bvt_" + std::to_string(tid)) : "NULL") << ", " << ti.itable.size() << "u, " << (!ti.itable.empty() ? ("ykc_cls_itable_" + std::to_string(tid)) : "NULL") << ", "
                << "NULL, 0u, NULL, "
                << "0u, " << ti.elemStride << "u, 0u, " << elemTdExpr << ", 0u, NULL, " << ti.equalityKey << "ULL" << tdIndexTail("ykc_td_" + std::to_string(tid), tid) << " };\n\n";
        } else {
            out << "static const YkTypeDesc ykc_td_" << tid << " = { "
                << "0x" << std::hex << ti.typeHash << std::dec << "ULL, "
                << "\"" << escapeCString(mod.types.runtimeNameOf(tid)) << "\", "
                << "YK_TYPE_CLASS, "
                << "(uint32_t)sizeof(void*), "
                << "(uint32_t)_Alignof(void*), " << ti.heapRefOffsets.size() << "u, " << (!ti.heapRefOffsets.empty() ? ("ykc_cls_refs_" + std::to_string(tid)) : "NULL") << ", "
                << "(uint32_t)sizeof(" << ctag << "), " << ti.heapAlign << "u, " << ti.interfaceTypeHashes.size() << "u, " << (!ti.interfaceTypeHashes.empty() ? ("ykc_cls_ifaces_" + std::to_string(tid)) : "NULL") << ", "
                << (ti.hasBaseVTable ? ("ykc_cls_bvt_" + std::to_string(tid)) : "NULL") << ", " << ti.itable.size() << "u, " << (!ti.itable.empty() ? ("ykc_cls_itable_" + std::to_string(tid)) : "NULL") << ", "
                << "NULL, " << ti.subFields.size() << "u, " << (!ti.subFields.empty() ? ("ykc_cls_subs_" + std::to_string(tid)) : "NULL") << ", "
                << "0u, 0u, 0u, NULL, 0u, NULL, " << ti.equalityKey << "ULL" << tdIndexTail("ykc_td_" + std::to_string(tid), tid) << " };\n\n";
        }
    }

    // 生成跨模块导入函数类型与导入方原生->VM 转接 thunk
    for (size_t ii = 0; ii < mod.imports.size(); ++ii) {
        const auto& imp = mod.imports[ii];
        const auto& ifn = mod.functions[imp.funcId];
        bool isVoidRet = (mod.types.get(ifn.returnType).kind == TypeKind::Unit || mod.types.get(ifn.returnType).kind == TypeKind::Nothing || mod.types.get(ifn.returnType).kind == TypeKind::Invalid);
        std::string retCType = cAbiReturn(mod.types, ifn);
        out << "typedef " << retCType << " (*YkcImpFn_" << ii << ")";
        emitParamList(out, mod.types, ifn, "ykc_p");
        out << ";\n";
        out << "static " << retCType << " ykc_imp_thunk_" << ii;
        emitParamList(out, mod.types, ifn, "ykc_p");
        out << " {\n";
        if (!ifn.paramTypes.empty()) {
            out << "    typedef struct {\n";
            for (size_t pi = 0; pi < ifn.paramTypes.size(); ++pi) {
                bool isPtrSlot = (pi == 0 && ifn.firstParamIsMutatingRef) || (ifn.isExternal && pi < ifn.externalParamModes.size() && ifn.externalParamModes[pi] == ExternalParamMode::MutPtr);
                if (isPtrSlot) {
                    out << "        " << cParamTypeDecl(mod.types, ifn, pi) << " p_" << pi << ";\n";
                } else {
                    out << "        " << cTypeName(mod.types, ifn.paramTypes[pi]) << " p_" << pi << ";\n";
                }
            }
            out << "    } YkcImpArgs_" << ii << ";\n";
            out << "    YkcImpArgs_" << ii << " ykc_ia = { ";
            for (size_t pi = 0; pi < ifn.paramTypes.size(); ++pi) {
                if (pi > 0) {
                    out << ", ";
                }
                bool isPtrSlot = (pi == 0 && ifn.firstParamIsMutatingRef) || (ifn.isExternal && pi < ifn.externalParamModes.size() && ifn.externalParamModes[pi] == ExternalParamMode::MutPtr);
                if (isCByPtrParam(mod.types, ifn, pi) && !isPtrSlot) {
                    out << "(*ykc_p" << pi << ")";
                } else {
                    out << "ykc_p" << pi;
                }
            }
            out << " };\n";
        }
        if (ifn.isSuspend) {
            out << "    yk_space_call_import_vm(ykc_sp, yk_inst, " << ii << "u, " << (!ifn.paramTypes.empty() ? "&ykc_ia" : "NULL") << ", ykc_out);\n";
        } else if (isVoidRet) {
            out << "    yk_space_call_import_vm(ykc_sp, yk_inst, " << ii << "u, " << (!ifn.paramTypes.empty() ? "&ykc_ia" : "NULL") << ", NULL);\n";
        } else {
            out << "    " << cTypeName(mod.types, ifn.returnType) << " ykc_ir = {0};\n";
            out << "    yk_space_call_import_vm(ykc_sp, yk_inst, " << ii << "u, " << (!ifn.paramTypes.empty() ? "&ykc_ia" : "NULL") << ", &ykc_ir);\n";
            out << "    return ykc_ir;\n";
        }
        out << "}\n\n";
    }

    // 导出、虚表与闭包都从参数帧转向同一物理入口。挂起函数只在正常返回时写入结果
    auto emitBridgeCall = [&](const LirFunction& target) {
        if (target.isSuspend) {
            out << "    " << funcSymbols[target.id] << "(ykc_sp, yk_inst, ykc_ret";
        } else if (cReturnTypeName(mod.types, target.returnType) == "void") {
            out << "    (void)ykc_ret;\n";
            out << "    " << funcSymbols[target.id] << "(ykc_sp, yk_inst";
        } else {
            out << "    " << cTypeName(mod.types, target.returnType) << " ykc_r = " << funcSymbols[target.id] << "(ykc_sp, yk_inst";
        }
    };
    auto finishBridgeCall = [&](const LirFunction& target) {
        out << ");\n";
        if (!target.isSuspend && cReturnTypeName(mod.types, target.returnType) != "void")
            out << "    if (ykc_ret != NULL) { memcpy(ykc_ret, &ykc_r, sizeof(ykc_r)); }\n";
        out << "}\n\n";
    };

    // 生成每个函数体
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (fn.isImported) {
            continue;
        }
        const std::string& sym = funcSymbols[fi];
        const std::string fiSym = "ykc_fi_" + sym;
        const std::string fnFile = fn.sourceFile.empty() ? mod.sourceFile : fn.sourceFile;
        const std::string escapedFile = escapeCString(fnFile);
        const std::string lineFile = escapeLineDirectivePath(fnFile);

        out << "static const YkFuncInfo " << fiSym << " = { \"" << escapeCString(fn.name) << "\", \"" << escapedFile << "\" };\n\n";

        auto emitParamSig = [&](std::ostream& os) { emitParamList(os, mod.types, fn); };

        if (fn.isNative) {
            out << "static inline " << cAbiReturn(mod.types, fn) << " " << sym;
            emitParamSig(out);
            out << " {\n";
            bool isVoidRet = (mod.types.get(fn.returnType).kind == TypeKind::Unit || mod.types.get(fn.returnType).kind == TypeKind::Nothing || mod.types.get(fn.returnType).kind == TypeKind::Invalid);
            if (!fn.paramTypes.empty()) {
                out << "    typedef struct {\n";
                for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                    out << "        " << cTypeName(mod.types, fn.paramTypes[pi]) << " p_" << pi << ";\n";
                }
                out << "    } YkcNativeArgs_" << fi << ";\n";
                out << "    YkcNativeArgs_" << fi << " ykc_nargs = { ";
                for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                    if (pi > 0) {
                        out << ", ";
                    }
                    if (isCByPtrParam(mod.types, fn, pi)) {
                        out << "(*ykc_l" << pi << ")";
                    } else {
                        out << "ykc_l" << pi;
                    }
                }
                out << " };\n";
            }
            // 带引用的结果在核验前不能直接写入调用者的类型根
            if (fn.isSuspend && !mod.types.hasReferences(fn.returnType)) {
                out << "    yk_space_call_native(ykc_sp, yk_inst, " << fn.nativeIndex << "u, " << (!fn.paramTypes.empty() ? "&ykc_nargs" : "NULL") << ", ykc_out);\n";
            } else if (!isVoidRet) {
                out << "    " << cTypeName(mod.types, fn.returnType) << " ykc_nret = {0};\n";
                out << "    yk_space_call_native(ykc_sp, yk_inst, " << fn.nativeIndex << "u, " << (!fn.paramTypes.empty() ? "&ykc_nargs" : "NULL") << ", &ykc_nret);\n";
                if (fn.isSuspend)
                    out << "    if (ykc_out) memcpy(ykc_out, &ykc_nret, " << mod.types.sizeOf(fn.returnType) << "u);\n";
                else
                    out << "    return ykc_nret;\n";
            } else {
                out << "    yk_space_call_native(ykc_sp, yk_inst, " << fn.nativeIndex << "u, " << (!fn.paramTypes.empty() ? "&ykc_nargs" : "NULL") << ", NULL);\n";
            }
            out << "}\n\n";
            continue;
        }

        if (fn.isExternal) {
            out << "static inline " << cAbiReturn(mod.types, fn) << " " << sym;
            emitParamSig(out);
            out << " {\n";
            bool isVoidRet = (mod.types.get(fn.returnType).kind == TypeKind::Unit || mod.types.get(fn.returnType).kind == TypeKind::Nothing || mod.types.get(fn.returnType).kind == TypeKind::Invalid);
            std::string retCType = isVoidRet ? "void" : cTypeName(mod.types, fn.returnType);
            out << "    typedef " << retCType << " (*YkcExtFn_" << fi << ")(";
            if (fn.paramTypes.empty()) {
                out << "void";
            } else {
                for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                    if (pi > 0) {
                        out << ", ";
                    }
                    ExternalParamMode pm = (pi < fn.externalParamModes.size()) ? fn.externalParamModes[pi] : ExternalParamMode::Value;
                    if (pm == ExternalParamMode::Ptr || pm == ExternalParamMode::PtrArray || pm == ExternalParamMode::PtrSlice) {
                        out << "const void*";
                    } else if (pm == ExternalParamMode::MutPtr || pm == ExternalParamMode::MutPtrArray || pm == ExternalParamMode::MutPtrSlice) {
                        out << "void*";
                    } else if (pm == ExternalParamMode::WStr) {
                        out << "const uint16_t*";
                    } else if (pm == ExternalParamMode::CStr) {
                        out << "const char*";
                    } else {
                        out << cTypeName(mod.types, fn.paramTypes[pi]);
                    }
                }
            }
            out << ");\n";

            std::vector<size_t> wstrParams;
            std::vector<std::string> callArgExprs;
            callArgExprs.reserve(fn.paramTypes.size());
            for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                ExternalParamMode pm = (pi < fn.externalParamModes.size()) ? fn.externalParamModes[pi] : ExternalParamMode::Value;
                if (pm == ExternalParamMode::Ptr) {
                    if (mod.types.isNullableValue(fn.paramTypes[pi])) {
                        callArgExprs.push_back("(ykc_l" + std::to_string(pi) + "->has ? (const void*)&ykc_l" + std::to_string(pi) + "->value : NULL)");
                    } else {
                        callArgExprs.push_back("(const void*)ykc_l" + std::to_string(pi));
                    }
                } else if (pm == ExternalParamMode::MutPtr) {
                    callArgExprs.push_back("(void*)ykc_l" + std::to_string(pi));
                } else if (pm == ExternalParamMode::PtrArray || pm == ExternalParamMode::MutPtrArray) {
                    std::string pName = "ykc_l" + std::to_string(pi);
                    std::string ptrCast = (pm == ExternalParamMode::PtrArray) ? "(const void*)" : "(void*)";
                    std::string byteCast = (pm == ExternalParamMode::PtrArray) ? "(const uint8_t*)" : "(uint8_t*)";
                    callArgExprs.push_back("(" + pName + " != NULL ? " + ptrCast + "(" + byteCast + pName + " + " + pName + "->data_offset) : NULL)");
                } else if (pm == ExternalParamMode::PtrSlice || pm == ExternalParamMode::MutPtrSlice) {
                    std::string pName = "ykc_l" + std::to_string(pi);
                    bool isOpt = mod.types.isNullableValue(fn.paramTypes[pi]);
                    TypeId sliceTid = mod.types.unwrapNullable(fn.paramTypes[pi]);
                    TypeId bufArrTid = mod.types.get(sliceTid).fields[0].type;
                    uint32_t stride = mod.types.get(bufArrTid).elemStride;
                    std::string ptrCast = (pm == ExternalParamMode::PtrSlice) ? "(const void*)" : "(void*)";
                    std::string byteCast = (pm == ExternalParamMode::PtrSlice) ? "(const uint8_t*)" : "(uint8_t*)";
                    std::string sliceRef = isOpt ? (pName + ".value") : pName;
                    std::string cond = isOpt ? ("(" + pName + ".has && " + sliceRef + ".f_0 != NULL)") : ("(" + sliceRef + ".f_0 != NULL)");
                    callArgExprs.push_back("(" + cond + " ? " + ptrCast + "(" + byteCast + sliceRef + ".f_0 + " + sliceRef + ".f_0->data_offset + (size_t)(uint32_t)" + sliceRef + ".f_1 * " + std::to_string(stride) + "u) : NULL)");
                } else if (pm == ExternalParamMode::WStr) {
                    out << "    uint16_t ykc_wsbuf_" << pi << "[256];\n";
                    out << "    uint16_t* ykc_wsheap_" << pi << " = NULL;\n";
                    out << "    const uint16_t* ykc_ws_" << pi << " = yk_external_wstr_begin(ykc_sp, ykc_l" << pi << ", ykc_wsbuf_" << pi << ", 256u, &ykc_wsheap_" << pi << ");\n";
                    wstrParams.push_back(pi);
                    callArgExprs.push_back("ykc_ws_" + std::to_string(pi));
                } else if (pm == ExternalParamMode::CStr) {
                    out << "    const char* ykc_cs_" << pi << " = (ykc_l" << pi << " != NULL) ? yk_string_data(ykc_l" << pi << ") : NULL;\n";
                    callArgExprs.push_back("ykc_cs_" + std::to_string(pi));
                } else {
                    callArgExprs.push_back("ykc_l" + std::to_string(pi));
                }
            }

            out << "    YkcExtFn_" << fi << " ykc_efn = (YkcExtFn_" << fi << ")(uintptr_t)yk_space_external_get(ykc_sp, yk_inst, " << funcExternalIndices[fi] << "u);\n";
            out << "    yk_external_enter(ykc_sp);\n";
            if (!isVoidRet) {
                out << "    " << retCType << " ykc_eret = ykc_efn(";
            } else {
                out << "    ykc_efn(";
            }
            for (size_t pi = 0; pi < callArgExprs.size(); ++pi) {
                if (pi > 0) {
                    out << ", ";
                }
                out << callArgExprs[pi];
            }
            out << ");\n";
            out << "    yk_external_leave(ykc_sp);\n";
            for (size_t wi = wstrParams.size(); wi > 0u; --wi) {
                out << "    yk_external_wstr_end(ykc_wsheap_" << wstrParams[wi - 1u] << ");\n";
            }
            if (!isVoidRet) {
                out << "    return ykc_eret;\n";
            }
            out << "}\n\n";
            continue;
        }

        // 计算 Shadow Stack 根槽与局部值类型栈帧估算尺寸（超过 32 KB 安全余量一半时拆分检查壳）
        struct LocalRootInfo {
            uint32_t localId = 0;
            uint32_t rootBase = 0;
            bool isDirectStr = false;
            bool isMutatingThis = false;
            std::vector<uint32_t> refOffsets;
        };
        struct TypedRootLocal {
            uint32_t localId = 0;
            TypeId type = INVALID_TYPE_ID;
            bool isMutatingThis = false;
        };
        std::vector<LocalRootInfo> rootLocals;
        std::vector<TypedRootLocal> typedRootLocals;
        uint32_t totalRootSlots = 0;
        size_t estimatedFrameBytes = 0;
        const bool hasStates = !fn.coroStates.empty();
        auto isPtrLocal = [&](uint32_t id) -> bool {
            if (hasStates)
                return false;
            if (id < fn.locals.size() && fn.locals[id].isMutatingThis) {
                return true;
            }
            return id < fn.paramTypes.size() && isCByPtrParam(mod.types, fn, id);
        };
        for (const auto& loc : fn.locals) {
            bool ptrLoc = isPtrLocal(loc.id);
            if (!ptrLoc && isValueStorageType(mod.types, loc.type)) {
                estimatedFrameBytes += mod.types.sizeOf(loc.type);
            }
            if (!mod.types.hasReferences(loc.type)) {
                continue;
            }
            const TypeInfo& lti = mod.types.get(loc.type);
            if (mod.types.isReference(loc.type) && !ptrLoc) {
                rootLocals.push_back(LocalRootInfo{loc.id, totalRootSlots, true, false, {}});
                totalRootSlots += 1u;
            } else if (!lti.hasConditionalRefs && lti.subFields.empty() && !lti.refOffsets.empty()) {
                rootLocals.push_back(LocalRootInfo{loc.id, totalRootSlots, false, ptrLoc, lti.refOffsets});
                totalRootSlots += static_cast<uint32_t>(lti.refOffsets.size());
            } else {
                typedRootLocals.push_back(TypedRootLocal{loc.id, loc.type, ptrLoc});
            }
        }
        estimatedFrameBytes += static_cast<size_t>(totalRootSlots) * sizeof(void*) + typedRootLocals.size() * 16u;

        constexpr size_t largeFrameThresholdBytes = 32u * 1024u;
        bool isLargeFrame = (estimatedFrameBytes > largeFrameThresholdBytes);
        bool isVoidRet = (mod.types.get(fn.returnType).kind == TypeKind::Unit || mod.types.get(fn.returnType).kind == TypeKind::Nothing || mod.types.get(fn.returnType).kind == TypeKind::Invalid);

        if (hasStates)
            emitCoroEntry(out, mod, fn, sym);
        const std::string entrySym = hasStates ? "ykc_resume_" + std::to_string(fi) : sym;
        const std::string entryReturn = cAbiReturn(mod.types, fn);
        auto emitEntrySig = [&]() {
            if (hasStates)
                out << coroParams;
            else
                emitParamSig(out);
        };
        if (isLargeFrame) {
            std::string implSym = "ykc_impl_" + sym;
            out << "YKRT_NOINLINE static " << entryReturn << " " << implSym;
            emitEntrySig();
            out << ";\n\n";
            out << (hasStates ? "static " : "static inline ") << entryReturn << " " << entrySym;
            emitEntrySig();
            out << " {\n";
            out << "    YkFrame ykc_shell_frame = { NULL, &" << fiSym << ", " << static_cast<int32_t>(fn.declLine > 0 ? fn.declLine : 1u) << ", 0u, NULL, 0u, yk_inst, NULL };\n";
            out << "    yk_frame_push(ykc_sp, &ykc_shell_frame);\n";
            out << "    yk_check_stack_margin(ykc_sp, " << (estimatedFrameBytes + 4096u) << "u);\n";
            out << "    yk_frame_pop(ykc_sp, &ykc_shell_frame);\n";
            out << "    " << (isVoidRet || fn.isSuspend ? "" : "return ") << implSym << "(ykc_sp, yk_inst";
            if (hasStates) {
                out << ", ykc_state, ykc_data, ykc_mode, ykc_out";
            } else {
                if (fn.isSuspend)
                    out << ", ykc_out";
                for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi)
                    out << ", ykc_l" << pi;
            }
            out << ");\n}\n\n";
            out << "YKRT_NOINLINE static " << entryReturn << " " << implSym;
        } else {
            out << (hasStates ? "static " : "static inline ") << entryReturn << " " << entrySym;
        }
        emitEntrySig();
        out << " {\n";
        if (fn.isSuspend)
            out << "    (void)ykc_out;\n";
        if (!hasStates) {
            for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi)
                out << "    (void)ykc_l" << pi << ";\n";
        }

        auto localPtrExpr = [&](uint32_t id) -> std::string {
            if (isPtrLocal(id)) {
                return "ykc_l" + std::to_string(id);
            }
            return "(&ykc_l" + std::to_string(id) + ")";
        };

        // 声明非参数局部变量（必须在登记 typed_roots 之前声明，以便在帧入链前取址）
        for (size_t li = hasStates ? 0 : fn.paramTypes.size(); li < fn.locals.size(); ++li) {
            const auto& loc = fn.locals[li];
            if (!isValueStorageType(mod.types, loc.type)) {
                continue;
            }
            if (mod.types.isReference(loc.type)) {
                out << "    " << cTypeName(mod.types, loc.type) << " ykc_l" << loc.id << " = NULL;\n";
            } else if (mod.types.isAggregate(loc.type)) {
                out << "    " << cTypeName(mod.types, loc.type) << " ykc_l" << loc.id << " = {0};\n";
            } else {
                out << "    " << cTypeName(mod.types, loc.type) << " ykc_l" << loc.id << " = 0;\n";
            }
            out << "    (void)ykc_l" << loc.id << ";\n";
        }

        if (hasStates)
            restoreCoroLocals(out, fn);
        if (totalRootSlots > 0) {
            out << "    void* ykc_roots[" << totalRootSlots << "] = { NULL };\n";
        }
        if (!typedRootLocals.empty()) {
            out << "    YkTypedRoot ykc_troots[" << typedRootLocals.size() << "] = {\n";
            for (size_t ti = 0; ti < typedRootLocals.size(); ++ti) {
                const auto& tr = typedRootLocals[ti];
                out << "        { (void*)" << localPtrExpr(tr.localId) << ", " << tdRefExpr(tr.type) << " }";
                if (ti + 1 < typedRootLocals.size()) {
                    out << ",";
                }
                out << "\n";
            }
            out << "    };\n";
        }
        out << "    YkFrame ykc_frame = { NULL, &" << fiSym << ", " << static_cast<int32_t>(fn.declLine > 0 ? fn.declLine : 1u) << ", " << totalRootSlots << "u, " << (totalRootSlots > 0 ? "ykc_roots" : "NULL") << ", "
            << typedRootLocals.size() << "u, yk_inst, " << (!typedRootLocals.empty() ? "ykc_troots" : "NULL") << " };\n";
        out << "    yk_frame_push(ykc_sp, &ykc_frame);\n";

        auto emitSyncRoots = [&]() {
            for (const auto& rl : rootLocals) {
                if (rl.isDirectStr) {
                    out << "    ykc_roots[" << rl.rootBase << "] = (void*)ykc_l" << rl.localId << ";\n";
                } else if (rl.isMutatingThis) {
                    for (size_t oi = 0; oi < rl.refOffsets.size(); ++oi) {
                        out << "    memcpy(&ykc_roots[" << (rl.rootBase + oi) << "], (const char*)ykc_l" << rl.localId << " + " << rl.refOffsets[oi] << "u, sizeof(void*));\n";
                    }
                } else {
                    for (size_t oi = 0; oi < rl.refOffsets.size(); ++oi) {
                        out << "    memcpy(&ykc_roots[" << (rl.rootBase + oi) << "], (const char*)&ykc_l" << rl.localId << " + " << rl.refOffsets[oi] << "u, sizeof(void*));\n";
                    }
                }
            }
        };

        bool usesGlobals = false;
        for (const auto& bb : fn.blocks) {
            for (const auto& inst : bb.insts) {
                if (inst.op == LirOp::LoadGlobal || inst.op == LirOp::StoreGlobal) {
                    usesGlobals = true;
                    break;
                }
            }
            if (usesGlobals) {
                break;
            }
        }
        // 与 VM 读取同一组对象状态位：成员核验构造与来源，字段只核验构造
        auto emitObjGuardC = [&](const LirInst& g, const std::string& obj, uint32_t line) {
            bool member = g.immSubKind == 1u;
            out << "    if ((((const YkObjHeader*)" << obj << ")->desc_and_mark & " << (member ? "(YK_OBJ_FLAG_CTOR_FAILED | YK_OBJ_FLAG_SOURCE_FAILED)" : "YK_OBJ_FLAG_CTOR_FAILED") << ") != 0u) {\n";
            out << "        ykc_frame.line = " << static_cast<int32_t>(line) << ";\n";
            out << "        yk_obj_guard_failed(ykc_sp, " << obj << ", " << ((member && !g.immStr.empty()) ? ("\"" + escapeCString(g.immStr) + "\"") : std::string("NULL")) << ");\n";
            out << "    }\n";
        };
        // 成员入口先判执行资格再触及任何模块状态：入口守卫提到取模块全局区之前
        bool entryGuardHoisted = !fn.blocks.empty() && !fn.blocks[0].insts.empty() && fn.blocks[0].insts[0].op == LirOp::ObjGuard && fn.blocks[0].insts[0].lhs < fn.paramTypes.size();
        if (entryGuardHoisted) {
            if (hasStates)
                out << "    if (ykc_state == 0u)\n";
            emitObjGuardC(fn.blocks[0].insts[0], "ykc_l" + std::to_string(fn.blocks[0].insts[0].lhs), fn.declLine > 0 ? fn.declLine : 1u);
        }
        if (usesGlobals && !mod.globals.empty()) {
            out << "    YkGlobals_" << sanitizeIdent(mod.moduleName) << "* ykc_g = (YkGlobals_" << sanitizeIdent(mod.moduleName) << "*)yk_space_module_globals(ykc_sp, yk_inst);\n";
        }

        if (totalRootSlots > 0) {
            emitSyncRoots();
        }

        if (hasStates)
            emitCoroDispatch(out, fn);
        std::vector<bool> blockReferenced(fn.blocks.size(), false);
        for (const auto& bb : fn.blocks) {
            if (bb.term.kind == LirTerm::Kind::Jump && bb.term.targetTrue < blockReferenced.size()) {
                blockReferenced[bb.term.targetTrue] = true;
            } else if (bb.term.kind == LirTerm::Kind::Branch || bb.term.kind == LirTerm::Kind::Suspend) {
                if (bb.term.targetTrue < blockReferenced.size()) {
                    blockReferenced[bb.term.targetTrue] = true;
                }
                if (bb.term.targetFalse < blockReferenced.size()) {
                    blockReferenced[bb.term.targetFalse] = true;
                }
            }
        }

        auto localValExpr = [&](uint32_t id) -> std::string {
            if (isPtrLocal(id)) {
                return "(*ykc_l" + std::to_string(id) + ")";
            }
            return "ykc_l" + std::to_string(id);
        };

        for (const auto& bb : fn.blocks) {
            if (blockReferenced[bb.id]) {
                out << "ykc_bb_" << bb.id << ":;\n";
            }
            size_t instCounter = 0;
            for (const auto& inst : bb.insts) {
                ++instCounter;
                if (entryGuardHoisted && bb.id == fn.blocks[0].id && instCounter == 1u) {
                    continue;
                }
                emitLineDirective(out, inst.loc.line, lineFile);
                uint32_t useLine = (inst.loc.line > 0 ? inst.loc.line : (fn.declLine > 0 ? fn.declLine : 1u));
                switch (inst.op) {
                case LirOp::ConstInt:
                    out << "    ykc_l" << inst.dst << " = " << emitCIntLiteral(mod.types, inst.type, inst.immU64) << ";\n";
                    break;
                case LirOp::ConstFloat:
                    if (mod.types.get(inst.type).kind == TypeKind::F32) {
                        float fv = static_cast<float>(inst.immF64);
                        uint32_t bits = 0;
                        std::memcpy(&bits, &fv, 4u);
                        out << "    ykc_l" << inst.dst << " = ykrt_c_bits_to_f32(0x" << std::hex << bits << std::dec << "u);\n";
                    } else {
                        uint64_t bits = 0;
                        std::memcpy(&bits, &inst.immF64, 8u);
                        out << "    ykc_l" << inst.dst << " = ykrt_c_bits_to_f64(0x" << std::hex << bits << std::dec << "ULL);\n";
                    }
                    break;
                case LirOp::ConstBool:
                    out << "    ykc_l" << inst.dst << " = " << (inst.immBool ? "1u" : "0u") << ";\n";
                    break;
                case LirOp::ConstChar:
                    out << "    ykc_l" << inst.dst << " = " << inst.immChar << "u;\n";
                    break;
                case LirOp::ConstString:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_l" << inst.dst << " = yk_string_new(ykc_sp, \"" << escapeCString(inst.immStr) << "\", " << inst.immStr.size() << "u);\n";
                    break;
                case LirOp::ZeroInit:
                    if (mod.types.get(inst.type).kind == TypeKind::String) {
                        if (totalRootSlots > 0) {
                            emitSyncRoots();
                        }
                        out << "    ykc_l" << inst.dst << " = yk_string_new(ykc_sp, \"\", 0u);\n";
                    } else if (mod.types.isReference(inst.type)) {
                        out << "    ykc_l" << inst.dst << " = NULL;\n";
                    } else if (mod.types.isAggregate(inst.type)) {
                        out << "    memset(&ykc_l" << inst.dst << ", 0, sizeof(ykc_l" << inst.dst << "));\n";
                    } else {
                        out << "    ykc_l" << inst.dst << " = 0;\n";
                    }
                    break;
                case LirOp::Copy:
                    if (mod.types.isReference(fn.locals[inst.dst].type) && mod.types.isReference(fn.locals[inst.lhs].type) && cTypeName(mod.types, fn.locals[inst.dst].type) != cTypeName(mod.types, fn.locals[inst.lhs].type)) {
                        out << "    " << localValExpr(inst.dst) << " = (" << cTypeName(mod.types, fn.locals[inst.dst].type) << ")(" << localValExpr(inst.lhs) << ");\n";
                    } else if (mod.types.isAggregate(fn.locals[inst.dst].type) && mod.types.isAggregate(fn.locals[inst.lhs].type) && cTypeName(mod.types, fn.locals[inst.dst].type) != cTypeName(mod.types, fn.locals[inst.lhs].type) &&
                               mod.types.sizeOf(fn.locals[inst.dst].type) == mod.types.sizeOf(fn.locals[inst.lhs].type)) {
                        out << "    memcpy(&" << localValExpr(inst.dst) << ", &" << localValExpr(inst.lhs) << ", sizeof(" << localValExpr(inst.dst) << "));\n";
                    } else {
                        out << "    " << localValExpr(inst.dst) << " = " << localValExpr(inst.lhs) << ";\n";
                    }
                    break;
                case LirOp::LoadGlobal:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_space_global_check_ready(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    out << "    ykc_l" << inst.dst << " = ykc_g->g_" << inst.targetId << ";\n";
                    break;
                case LirOp::StoreGlobal:
                    if (!inst.immBool) {
                        out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                        out << "    yk_space_global_check_ready(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    }
                    out << "    ykc_g->g_" << inst.targetId << " = " << localValExpr(inst.lhs) << ";\n";
                    break;
                case LirOp::GlobalBeginInit:
                    out << "    yk_space_global_begin_init(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    break;
                case LirOp::GlobalFinishInit:
                    out << "    yk_space_global_finish_init(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    break;
                case LirOp::GlobalIsReady:
                    out << "    ykc_l" << inst.dst << " = 0u;\n";
                    break;
                case LirOp::ObjGuard:
                    emitObjGuardC(inst, localValExpr(inst.lhs), useLine);
                    break;
                case LirOp::CtorEnter:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_ctor_enter(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::CtorLeave:
                    out << "    yk_ctor_leave(ykc_sp);\n";
                    break;
                case LirOp::Neg:
                    if (mod.types.isFloat(inst.type)) {
                        out << "    ykc_l" << inst.dst << " = -" << localValExpr(inst.lhs) << ";\n";
                    } else {
                        out << "    ykc_l" << inst.dst << " = ykrt_c_neg_" << cTypeName(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ");\n";
                    }
                    break;
                case LirOp::Not:
                    out << "    ykc_l" << inst.dst << " = (uint8_t)(" << localValExpr(inst.lhs) << " == 0u);\n";
                    break;
                case LirOp::Inv:
                    out << "    ykc_l" << inst.dst << " = (" << cTypeName(mod.types, inst.type) << ")(~" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::Add:
                case LirOp::Sub:
                case LirOp::Mul:
                    if (mod.types.isFloat(inst.type)) {
                        const char* opSym = (inst.op == LirOp::Add) ? " + " : (inst.op == LirOp::Sub ? " - " : " * ");
                        out << "    ykc_l" << inst.dst << " = " << localValExpr(inst.lhs) << opSym << localValExpr(inst.rhs) << ";\n";
                    } else {
                        const char* fnOp = (inst.op == LirOp::Add) ? "add" : (inst.op == LirOp::Sub ? "sub" : "mul");
                        out << "    ykc_l" << inst.dst << " = ykrt_c_" << fnOp << "_" << cTypeName(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    }
                    break;
                case LirOp::Div:
                case LirOp::Rem:
                    if (mod.types.get(inst.type).kind == TypeKind::F32) {
                        if (inst.op == LirOp::Div) {
                            out << "    ykc_l" << inst.dst << " = " << localValExpr(inst.lhs) << " / " << localValExpr(inst.rhs) << ";\n";
                        } else {
                            out << "    ykc_l" << inst.dst << " = fmodf(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                        }
                    } else if (mod.types.get(inst.type).kind == TypeKind::F64) {
                        if (inst.op == LirOp::Div) {
                            out << "    ykc_l" << inst.dst << " = " << localValExpr(inst.lhs) << " / " << localValExpr(inst.rhs) << ";\n";
                        } else {
                            out << "    ykc_l" << inst.dst << " = fmod(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                        }
                    } else {
                        out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                        const char* fnOp = (inst.op == LirOp::Div) ? "div" : "rem";
                        out << "    ykc_l" << inst.dst << " = ykrt_c_" << fnOp << "_" << cTypeName(mod.types, inst.type) << "(ykc_sp, " << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    }
                    break;
                case LirOp::BitAnd:
                    out << "    ykc_l" << inst.dst << " = (" << cTypeName(mod.types, inst.type) << ")(" << localValExpr(inst.lhs) << " & " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::BitOr:
                    out << "    ykc_l" << inst.dst << " = (" << cTypeName(mod.types, inst.type) << ")(" << localValExpr(inst.lhs) << " | " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::BitXor:
                    out << "    ykc_l" << inst.dst << " = (" << cTypeName(mod.types, inst.type) << ")(" << localValExpr(inst.lhs) << " ^ " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::Shl:
                    out << "    ykc_l" << inst.dst << " = ykrt_c_shl_" << cTypeName(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::Shr:
                    out << "    ykc_l" << inst.dst << " = ykrt_c_shr_" << cTypeName(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::Ushr:
                    out << "    ykc_l" << inst.dst << " = ykrt_c_ushr_" << cTypeName(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::Eq:
                case LirOp::Ne:
                case LirOp::Lt:
                case LirOp::Le:
                case LirOp::Gt:
                case LirOp::Ge: {
                    const char* cmpOp = (inst.op == LirOp::Eq) ? " == " : (inst.op == LirOp::Ne ? " != " : (inst.op == LirOp::Lt ? " < " : (inst.op == LirOp::Le ? " <= " : (inst.op == LirOp::Gt ? " > " : " >= "))));
                    if (mod.types.get(inst.type).kind == TypeKind::Boolean) {
                        out << "    ykc_l" << inst.dst << " = (uint8_t)((" << localValExpr(inst.lhs) << " != 0u)" << cmpOp << "(" << localValExpr(inst.rhs) << " != 0u));\n";
                    } else {
                        out << "    ykc_l" << inst.dst << " = (uint8_t)(" << localValExpr(inst.lhs) << cmpOp << localValExpr(inst.rhs) << ");\n";
                    }
                    break;
                }
                case LirOp::NumCast: {
                    std::string dstC = cTypeName(mod.types, inst.type);
                    std::string srcV = localValExpr(inst.lhs);
                    if (mod.types.isFloat(inst.srcType) && mod.types.isInteger(inst.type)) {
                        std::string helper = "yk_f64_to_" + cTypeSuffix(mod.types, inst.type);
                        out << "    ykc_l" << inst.dst << " = " << helper << "((double)" << srcV << ");\n";
                    } else if (mod.types.isInteger(inst.srcType) && mod.types.isInteger(inst.type)) {
                        if (mod.types.isSignedInt(inst.type) && !mod.types.isSignedInt(inst.srcType)) {
                            std::string uDst = "uint" + std::to_string(mod.types.intBitWidth(inst.type)) + "_t";
                            out << "    ykc_l" << inst.dst << " = (" << dstC << ")(" << uDst << ")" << srcV << ";\n";
                        } else if (mod.types.isSignedInt(inst.type)) {
                            std::string uDst = "uint" + std::to_string(mod.types.intBitWidth(inst.type)) + "_t";
                            out << "    ykc_l" << inst.dst << " = (" << dstC << ")(" << uDst << ")(" << srcV << ");\n";
                        } else {
                            out << "    ykc_l" << inst.dst << " = (" << dstC << ")" << srcV << ";\n";
                        }
                    } else {
                        out << "    ykc_l" << inst.dst << " = (" << dstC << ")" << srcV << ";\n";
                    }
                    break;
                }
                case LirOp::CharFromInt:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_char_from_i32(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::CharCode:
                    out << "    ykc_l" << inst.dst << " = (int32_t)" << localValExpr(inst.lhs) << ";\n";
                    break;
                case LirOp::FloatToBits:
                    if (inst.type == mod.types.intType()) {
                        out << "    { float ykc_fb = " << localValExpr(inst.lhs) << "; int32_t ykc_ib = 0; memcpy(&ykc_ib, &ykc_fb, sizeof(ykc_ib)); ykc_l" << inst.dst << " = ykc_ib; }\n";
                    } else {
                        out << "    { double ykc_db = " << localValExpr(inst.lhs) << "; int64_t ykc_lb = 0; memcpy(&ykc_lb, &ykc_db, sizeof(ykc_lb)); ykc_l" << inst.dst << " = ykc_lb; }\n";
                    }
                    break;
                case LirOp::FloatFromBits:
                    if (inst.type == mod.types.floatType()) {
                        out << "    { int32_t ykc_ib = " << localValExpr(inst.lhs) << "; float ykc_fb = 0.0f; memcpy(&ykc_fb, &ykc_ib, sizeof(ykc_fb)); ykc_l" << inst.dst << " = ykc_fb; }\n";
                    } else {
                        out << "    { int64_t ykc_lb = " << localValExpr(inst.lhs) << "; double ykc_db = 0.0; memcpy(&ykc_db, &ykc_lb, sizeof(ykc_db)); ykc_l" << inst.dst << " = ykc_db; }\n";
                    }
                    break;
                case LirOp::CharAddInt:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_char_add_i32(ykc_sp, " << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::CharSubInt:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_char_sub_i32(ykc_sp, " << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::CharSubChar:
                    out << "    ykc_l" << inst.dst << " = (int32_t)((int64_t)" << localValExpr(inst.lhs) << " - (int64_t)" << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::StrLen:
                    out << "    ykc_l" << inst.dst << " = (int32_t)yk_string_len(" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::StrConcat:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_l" << inst.dst << " = yk_string_concat(ykc_sp, " << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::StrEq:
                    out << "    ykc_l" << inst.dst << " = (uint8_t)yk_string_equals(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::StrHash:
                    out << "    ykc_l" << inst.dst << " = yk_string_hash(" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::StrTrimIndent:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_l" << inst.dst << " = yk_string_trim_indent(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::Panic:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_panic_str(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::StrDecodeNext:
                    out << "    {\n";
                    out << "        uint32_t ykc_cur = (uint32_t)" << localValExpr(inst.rhs) << ";\n";
                    out << "        uint32_t ykc_cp = 0u;\n";
                    out << "        ykc_l" << inst.dst << " = (uint8_t)(yk_string_decode_next(" << localValExpr(inst.lhs) << ", &ykc_cur, &ykc_cp) != 0);\n";
                    out << "        " << localValExpr(inst.rhs) << " = (int32_t)ykc_cur;\n";
                    out << "        ykc_l" << inst.targetId << " = ykc_cp;\n";
                    out << "    }\n";
                    break;
                case LirOp::FmtScalar:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    switch (mod.types.get(inst.srcType).kind) {
                    case TypeKind::Boolean:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_bool(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::I8:
                    case TypeKind::I16:
                    case TypeKind::I32:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_i32(ykc_sp, (int32_t)" << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::I64:
                    case TypeKind::NInt:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_i64(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::U8:
                    case TypeKind::U16:
                    case TypeKind::U32:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_u32(ykc_sp, (uint32_t)" << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::U64:
                    case TypeKind::NUInt:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_u64(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::F32:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_f32(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::F64:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_f64(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::Char:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_char(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::Unit:
                        out << "    ykc_l" << inst.dst << " = yk_fmt_unit(ykc_sp);\n";
                        break;
                    default:
                        out << "    ykc_l" << inst.dst << " = " << localValExpr(inst.lhs) << ";\n";
                        break;
                    }
                    break;
                case LirOp::HashScalar:
                    switch (mod.types.get(inst.srcType).kind) {
                    case TypeKind::Boolean:
                        out << "    ykc_l" << inst.dst << " = (" << localValExpr(inst.lhs) << " != 0u) ? 1231 : 1237;\n";
                        break;
                    case TypeKind::I8:
                    case TypeKind::I16:
                    case TypeKind::I32:
                    case TypeKind::U8:
                    case TypeKind::U16:
                    case TypeKind::U32:
                    case TypeKind::Char:
                        out << "    ykc_l" << inst.dst << " = (int32_t)" << localValExpr(inst.lhs) << ";\n";
                        break;
                    case TypeKind::I64:
                    case TypeKind::U64:
                    case TypeKind::NInt:
                    case TypeKind::NUInt:
                        out << "    { uint64_t ykc_hv = (uint64_t)" << localValExpr(inst.lhs) << "; ykc_l" << inst.dst << " = (int32_t)(uint32_t)(ykc_hv ^ (ykc_hv >> 32u)); }\n";
                        break;
                    case TypeKind::F32:
                        out << "    ykc_l" << inst.dst << " = yk_hash_f32(" << localValExpr(inst.lhs) << ");\n";
                        break;
                    case TypeKind::F64:
                        out << "    ykc_l" << inst.dst << " = yk_hash_f64(" << localValExpr(inst.lhs) << ");\n";
                        break;
                    default:
                        out << "    ykc_l" << inst.dst << " = 0;\n";
                        break;
                    }
                    break;
                case LirOp::FieldGet:
                    out << "    ykc_l" << inst.dst << " = " << localPtrExpr(inst.lhs) << "->f_" << inst.targetId << ";\n";
                    break;
                case LirOp::FieldSet:
                    out << "    " << localPtrExpr(inst.lhs) << "->f_" << inst.targetId << " = " << localValExpr(inst.rhs) << ";\n";
                    break;
                case LirOp::ClassAlloc: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    TypeId canonTid = mod.types.canonicalOf(inst.type);
                    std::string ctag = cClassTag(mod.types, canonTid);
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    if (inst.lhs != INVALID_LIR_ID) {
                        out << "    ykc_l" << inst.dst << " = (" << ctag << "*)yk_aot_alloc_context(ykc_sp, yk_inst, &ykc_td_" << canonTid << ", sizeof(" << ctag << "), " << localValExpr(inst.lhs) << ");\n";
                        break;
                    }
                    out << "    ykc_l" << inst.dst << " = (" << ctag << "*)yk_aot_alloc(ykc_sp, yk_inst, &ykc_td_" << canonTid << ", sizeof(" << ctag << "));\n";
                    break;
                }
                case LirOp::ClassFieldGet:
                    out << "    ykc_l" << inst.dst << " = " << localValExpr(inst.lhs) << "->f_" << inst.targetId << ";\n";
                    break;
                case LirOp::ClassFieldSet:
                    out << "    " << localValExpr(inst.lhs) << "->f_" << inst.targetId << " = " << localValExpr(inst.rhs) << ";\n";
                    break;
                case LirOp::GetSingleton:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = (" << cTypeName(mod.types, inst.type) << ")yk_space_singleton_get(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    break;
                case LirOp::RefEq:
                    out << "    ykc_l" << inst.dst << " = (uint8_t)((void*)" << localValExpr(inst.lhs) << " == (void*)" << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::RefNe:
                    out << "    ykc_l" << inst.dst << " = (uint8_t)((void*)" << localValExpr(inst.lhs) << " != (void*)" << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::DefaultToString:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_l" << inst.dst << " = yk_default_to_string(ykc_sp, (void*)" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::ObjIdentityHash:
                    out << "    ykc_l" << inst.dst << " = yk_object_identity_hash(ykc_sp, (void*)" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::AnyToString:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_any_to_string(ykc_sp, (void*)" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::AnyHash:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_any_hash_code(ykc_sp, (void*)" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::AnyEq:
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_any_equals(ykc_sp, (void*)" << localValExpr(inst.lhs) << ", (void*)" << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::VCall: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    {\n";
                    out << "        typedef struct {\n";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        out << "            " << cTypeName(mod.types, fn.locals[inst.args[ai]].type) << " p_" << ai << ";\n";
                    }
                    out << "        } YkcVArgs_" << fi << "_" << bb.id << "_" << instCounter << ";\n";
                    out << "        YkcVArgs_" << fi << "_" << bb.id << "_" << instCounter << " ykc_va = { ";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << localValExpr(inst.args[ai]);
                    }
                    out << " };\n";
                    if (inst.dst != INVALID_LIR_ID) {
                        out << "        " << cTypeName(mod.types, inst.type) << " ykc_vr = {0};\n";
                        out << "        yk_vcall(ykc_sp, (void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << inst.immU64 << std::dec << "ULL, " << inst.targetId << "u, &ykc_va, &ykc_vr);\n";
                        out << "        ykc_l" << inst.dst << " = ykc_vr;\n";
                    } else {
                        out << "        yk_vcall(ykc_sp, (void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << inst.immU64 << std::dec << "ULL, " << inst.targetId << "u, &ykc_va, NULL);\n";
                    }
                    out << "    }\n";
                    break;
                }
                case LirOp::BoundsCheck:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_bounds_check(ykc_sp, " << localValExpr(inst.lhs) << ", " << static_cast<uint32_t>(inst.immU64) << "u);\n";
                    break;
                case LirOp::ArrayGet:
                    out << "    ykc_l" << inst.dst << " = " << localPtrExpr(inst.lhs) << "->data[" << localValExpr(inst.rhs) << "];\n";
                    break;
                case LirOp::ArraySet:
                    out << "    " << localPtrExpr(inst.lhs) << "->data[" << localValExpr(inst.rhs) << "] = " << localValExpr(inst.args[0]) << ";\n";
                    break;
                case LirOp::RawArrayNew: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    TypeId canonArr = mod.types.canonicalOf(inst.type);
                    const char* tdPrefix = mod.types.get(canonArr).isBuiltinArray ? "&ykc_td_" : "&ykc_raw_arr_td_";
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_aot_raw_array_new(ykc_sp, yk_inst, " << tdPrefix << canonArr << ", " << localValExpr(inst.lhs) << ");\n";
                    if (inst.rhs != INVALID_LIR_ID)
                        out << "    yk_bind_context(ykc_sp, ykc_l" << inst.dst << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                }
                case LirOp::RawArrayLen:
                    out << "    ykc_l" << inst.dst << " = yk_raw_array_len(" << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::RawArrayGet: {
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { YkRawArray* ykc_ra = " << localValExpr(inst.lhs) << "; int32_t ykc_ri = " << localValExpr(inst.rhs) << "; ";
                    out << "if (ykc_ra == NULL) { yk_panic(ykc_sp, \"null raw array dereference\"); } ";
                    out << "if (ykc_ri < 0 || (uint32_t)ykc_ri >= ykc_ra->length) { yk_panic(ykc_sp, \"RawArray index out of bounds\"); } ";
                    if (inst.type == mod.types.unitType()) {
                        out << "ykc_l" << inst.dst << " = 0; }\n";
                    } else {
                        out << "ykc_l" << inst.dst << " = ((" << cTypeName(mod.types, inst.type) << "*)((uint8_t*)ykc_ra + ykc_ra->data_offset))[ykc_ri]; }\n";
                    }
                    break;
                }
                case LirOp::RawArraySet: {
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { YkRawArray* ykc_ra = " << localValExpr(inst.lhs) << "; int32_t ykc_ri = " << localValExpr(inst.rhs) << "; ";
                    out << "if (ykc_ra == NULL) { yk_panic(ykc_sp, \"null raw array dereference\"); } ";
                    out << "if (ykc_ri < 0 || (uint32_t)ykc_ri >= ykc_ra->length) { yk_panic(ykc_sp, \"RawArray index out of bounds\"); } ";
                    if (inst.srcType != mod.types.unitType()) {
                        out << "((" << cTypeName(mod.types, inst.srcType) << "*)((uint8_t*)ykc_ra + ykc_ra->data_offset))[ykc_ri] = " << localValExpr(inst.args[0]) << "; ";
                    }
                    out << "}\n";
                    break;
                }
                case LirOp::RawArrayCopy:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_raw_array_copy(ykc_sp, " << localValExpr(inst.args[0]) << ", " << localValExpr(inst.args[1]) << ", " << localValExpr(inst.args[2]) << ", " << localValExpr(inst.args[3]) << ", "
                        << localValExpr(inst.args[4]) << ");\n";
                    break;
                case LirOp::RawArrayClear:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_raw_array_clear(ykc_sp, " << localValExpr(inst.args[0]) << ", " << localValExpr(inst.args[1]) << ", " << localValExpr(inst.args[2]) << ");\n";
                    break;
                case LirOp::HeapOffField: {
                    TypeId canonSty = mod.types.canonicalOf(inst.srcType);
                    std::string tag = (mod.types.get(canonSty).kind == TypeKind::Class) ? cClassTag(mod.types, canonSty) : cAggregateTag(mod.types, canonSty);
                    if (inst.immSubKind == 1u) {
                        out << "    ykc_l" << inst.dst << " = (uint64_t)offsetof(" << tag << ", f_" << inst.targetId << ");\n";
                    } else {
                        out << "    ykc_l" << inst.dst << " += (uint64_t)offsetof(" << tag << ", f_" << inst.targetId << ");\n";
                    }
                    break;
                }
                case LirOp::HeapOffIndex: {
                    TypeId canonArr = mod.types.canonicalOf(inst.srcType);
                    TypeId elemT = mod.types.get(canonArr).elemType;
                    out << "    ykc_l" << inst.dst << " += (uint64_t)(uint32_t)" << localValExpr(inst.lhs) << " * (uint64_t)sizeof(" << cTypeName(mod.types, elemT) << ");\n";
                    break;
                }
                case LirOp::HeapOffRawElem: {
                    TypeId elemT = mod.types.get(inst.srcType).elemType;
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { YkRawArray* ykc_ra = " << localValExpr(inst.lhs) << "; int32_t ykc_ri = " << localValExpr(inst.rhs) << "; ";
                    out << "if (ykc_ra == NULL) { yk_panic(ykc_sp, \"null raw array dereference\"); } ";
                    out << "if (ykc_ri < 0 || (uint32_t)ykc_ri >= ykc_ra->length) { yk_panic(ykc_sp, \"RawArray index out of bounds\"); } ";
                    if (mod.types.get(elemT).kind == TypeKind::Unit) {
                        out << "ykc_l" << inst.dst << " = (uint64_t)ykc_ra->data_offset; }\n";
                    } else {
                        out << "ykc_l" << inst.dst << " = (uint64_t)ykc_ra->data_offset + ((uint64_t)(uint32_t)ykc_ri * (uint64_t)sizeof(" << cTypeName(mod.types, elemT) << ")); }\n";
                    }
                    break;
                }
                case LirOp::HeapOffGet: {
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { const void* ykc_hb = (const void*)" << localValExpr(inst.lhs) << "; if (ykc_hb == NULL) { yk_panic(ykc_sp, \"null object dereference\"); } ";
                    if (inst.dst != INVALID_LIR_ID) {
                        if (inst.type == mod.types.unitType()) {
                            out << "ykc_l" << inst.dst << " = 0u; ";
                        } else {
                            out << "memcpy(&ykc_l" << inst.dst << ", (const uint8_t*)ykc_hb + " << localValExpr(inst.rhs) << ", sizeof(ykc_l" << inst.dst << ")); ";
                        }
                    }
                    out << "}\n";
                    break;
                }
                case LirOp::HeapOffSet: {
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { void* ykc_hb = (void*)" << localValExpr(inst.lhs) << "; if (ykc_hb == NULL) { yk_panic(ykc_sp, \"null object dereference\"); } ";
                    if (inst.srcType != mod.types.unitType()) {
                        out << cTypeName(mod.types, inst.srcType) << " ykc_hv = " << localValExpr(inst.args[0]) << "; ";
                        out << "memcpy((uint8_t*)ykc_hb + " << localValExpr(inst.rhs) << ", &ykc_hv, sizeof(ykc_hv)); ";
                    }
                    out << "}\n";
                    break;
                }
                case LirOp::HeapOffZero: {
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    { void* ykc_hb = (void*)" << localValExpr(inst.lhs) << "; if (ykc_hb == NULL) { yk_panic(ykc_sp, \"null object dereference\"); } ";
                    if (inst.srcType != mod.types.unitType()) {
                        out << "memset((uint8_t*)ykc_hb + " << localValExpr(inst.rhs) << ", 0, sizeof(" << cTypeName(mod.types, inst.srcType) << ")); ";
                    }
                    out << "}\n";
                    break;
                }
                case LirOp::RangeMake:
                    out << "    ykc_l" << inst.dst << " = ykrt_c_range_make_" << cAggregateTag(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ", " << static_cast<unsigned>(inst.immSubKind)
                        << "u);\n";
                    break;
                case LirOp::RangeSetStep:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = ykrt_c_range_step_" << cAggregateTag(mod.types, inst.type) << "(ykc_sp, " << localValExpr(inst.lhs) << ", (int64_t)" << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::RangeContains:
                    out << "    ykc_l" << inst.dst << " = ykrt_c_range_contains_" << cAggregateTag(mod.types, inst.type) << "(" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    break;
                case LirOp::RangeStart:
                    out << "    ykc_l" << inst.dst << " = ykc_l" << inst.lhs << ".start;\n";
                    break;
                case LirOp::RangeEnd:
                    out << "    ykc_l" << inst.dst << " = ykc_l" << inst.lhs << ".end;\n";
                    break;
                case LirOp::RangeStepVal:
                    out << "    ykc_l" << inst.dst << " = ykc_l" << inst.lhs << ".step;\n";
                    break;
                case LirOp::RangeIsDown:
                    out << "    ykc_l" << inst.dst << " = ykc_l" << inst.lhs << ".is_down;\n";
                    break;
                case LirOp::RangeIsEmpty:
                    out << "    ykc_l" << inst.dst << " = ykc_l" << inst.lhs << ".is_empty;\n";
                    break;
                case LirOp::Call:
                case LirOp::CallImport: {
                    emitSyncRoots();
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    bool imported = inst.op == LirOp::CallImport;
                    if (imported)
                        out << "    { const YkAotImportSlot* ykc_is = yk_space_import_get(ykc_sp, yk_inst, " << inst.targetId << "u);\n";
                    out << "    ";
                    const auto& calleeFn = mod.functions[imported ? mod.imports[inst.targetId].funcId : inst.targetId];
                    if (!calleeFn.isSuspend && inst.dst != INVALID_LIR_ID) {
                        out << "ykc_l" << inst.dst << " = ";
                        TypeId dstT = fn.locals[inst.dst].type;
                        if (mod.types.isReference(dstT) && mod.types.isReference(calleeFn.returnType) && cTypeName(mod.types, dstT) != cTypeName(mod.types, calleeFn.returnType))
                            out << "(" << cTypeName(mod.types, dstT) << ")";
                    }
                    if (imported)
                        out << "((YkcImpFn_" << inst.targetId << ")(uintptr_t)ykc_is->fn)(ykc_sp, ykc_is->call_inst_id";
                    else
                        out << funcSymbols[inst.targetId] << "(ykc_sp, yk_inst";
                    if (calleeFn.isSuspend)
                        out << ", " << (inst.dst == INVALID_LIR_ID ? "NULL" : localPtrExpr(inst.dst));
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        TypeId argT = fn.locals[inst.args[ai]].type;
                        bool byPtr = isCByPtrParam(mod.types, calleeFn, ai);
                        out << ", ";
                        if (ai < calleeFn.paramTypes.size() && (byPtr || (mod.types.isReference(argT) && mod.types.isReference(calleeFn.paramTypes[ai]))) && cTypeName(mod.types, argT) != cTypeName(mod.types, calleeFn.paramTypes[ai]))
                            out << "(" << cParamTypeDecl(mod.types, calleeFn, ai) << ")";
                        out << (byPtr ? localPtrExpr(inst.args[ai]) : localValExpr(inst.args[ai]));
                    }
                    out << (imported ? "); }\n" : ");\n");
                    break;
                }
                case LirOp::IsInstance: {
                    uint64_t tidHash = mod.types.get(inst.type).typeHash;
                    if (inst.immBool) {
                        out << "    ykc_l" << inst.dst << " = (uint8_t)(" << localValExpr(inst.lhs) << " == NULL || yk_is_instance((const void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << tidHash << std::dec << "ULL) != 0);\n";
                    } else {
                        out << "    ykc_l" << inst.dst << " = (uint8_t)(yk_is_instance((const void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << tidHash << std::dec << "ULL) != 0);\n";
                    }
                    break;
                }
                case LirOp::CastRef: {
                    const TypeInfo& targetInfo = mod.types.get(inst.type);
                    std::string dstC = cTypeName(mod.types, inst.type);
                    if (inst.immSubKind == 2u) {
                        out << "    ykc_l" << inst.dst << " = (" << dstC << ")(yk_is_instance((const void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << targetInfo.typeHash << std::dec << "ULL) ? (void*)" << localValExpr(inst.lhs)
                            << " : NULL);\n";
                    } else {
                        out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                        const char* fnName = (inst.immSubKind == 1u) ? "yk_check_cast_nullable" : "yk_check_cast";
                        out << "    ykc_l" << inst.dst << " = (" << dstC << ")" << fnName << "(ykc_sp, (void*)" << localValExpr(inst.lhs) << ", 0x" << std::hex << targetInfo.typeHash << std::dec << "ULL, \""
                            << escapeCString(mod.types.runtimeNameOf(inst.type)) << "\");\n";
                    }
                    break;
                }
                case LirOp::OwnerContext:
                    out << "    ykc_l" << inst.dst << " = " << (inst.immBool ? "yk_project_context" : "yk_owner_context") << "(ykc_sp, " << localValExpr(inst.lhs) << ", ";
                    if (!inst.immBool)
                        out << "0x" << std::hex << mod.types.get(mod.types.canonicalOf(inst.type)).typeHash << std::dec << "ULL, ";
                    out << inst.immU64 << "u);\n";
                    break;
                case LirOp::ComposeContext: {
                    const auto hash = mod.types.get(mod.types.canonicalOf(mod.types.unwrapNullable(inst.type))).typeHash;
                    out << "    ykc_l" << inst.dst << " = yk_compose_context(ykc_sp, 0x" << std::hex << hash << std::dec << "ULL, \"" << escapeCString(inst.immStr) << "\", ";
                    if (inst.args.empty()) {
                        out << "NULL";
                    } else {
                        out << "(const YkTypeContext[]){";
                        for (auto arg : inst.args)
                            out << localValExpr(arg) << ", ";
                        out << "}";
                    }
                    out << ", " << inst.args.size() << "u);\n";
                    break;
                }
                case LirOp::MakeWitness: {
                    uint64_t tidHash = mod.types.get(inst.type).typeHash;
                    out << "    ykc_l" << inst.dst << " = yk_type_context(ykc_sp, 0x" << std::hex << tidHash << std::dec << "ULL, \"" << escapeCString(inst.immStr) << "\", " << (inst.immBool ? "1u" : "0u") << ");\n";
                    break;
                }
                case LirOp::DeriveWitnessNullable:
                    out << "    ykc_l" << inst.dst << " = yk_nullable_context(ykc_sp, " << localValExpr(inst.lhs) << ");\n";
                    break;
                case LirOp::IsInstanceWitness:
                    out << "    ykc_l" << inst.dst << " = (uint8_t)(yk_is_instance_witness((const void*)" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ", " << (inst.immBool ? "1u" : "0u") << ") != 0);\n";
                    break;
                case LirOp::CastRefWitness: {
                    std::string dstC = cTypeName(mod.types, inst.type);
                    if (inst.immSubKind == 2u) {
                        out << "    ykc_l" << inst.dst << " = (" << dstC << ")yk_try_cast_witness((const void*)" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ");\n";
                    } else {
                        out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                        out << "    ykc_l" << inst.dst << " = (" << dstC << ")yk_check_cast_witness(ykc_sp, (void*)" << localValExpr(inst.lhs) << ", " << localValExpr(inst.rhs) << ", " << (inst.immSubKind == 1u ? "1u" : "0u") << ");\n";
                    }
                    break;
                }
                case LirOp::NullableGetHas:
                    out << "    ykc_l" << inst.dst << " = " << localPtrExpr(inst.lhs) << "->has;\n";
                    break;
                case LirOp::NullableGetVal:
                    if (mod.types.get(inst.type).kind != TypeKind::Unit && isValueStorageType(mod.types, inst.type)) {
                        out << "    ykc_l" << inst.dst << " = " << localPtrExpr(inst.lhs) << "->value;\n";
                    }
                    break;
                case LirOp::NullableSetVal:
                    out << "    memset(" << localPtrExpr(inst.dst) << ", 0, sizeof(*" << localPtrExpr(inst.dst) << "));\n";
                    if (mod.types.get(inst.srcType).kind != TypeKind::Unit && isValueStorageType(mod.types, inst.srcType)) {
                        out << "    " << localPtrExpr(inst.dst) << "->value = " << localValExpr(inst.lhs) << ";\n";
                    }
                    out << "    " << localPtrExpr(inst.dst) << "->has = 1u;\n";
                    break;
                case LirOp::NullableSetNull:
                    out << "    memset(" << localPtrExpr(inst.dst) << ", 0, sizeof(*" << localPtrExpr(inst.dst) << "));\n";
                    break;
                case LirOp::EnumGetTag:
                    out << "    ykc_l" << inst.dst << " = (int32_t)" << localPtrExpr(inst.lhs) << "->tag;\n";
                    break;
                case LirOp::EnumSetTag:
                    if (inst.immBool) {
                        out << "    memset(" << localPtrExpr(inst.dst) << ", 0, sizeof(*" << localPtrExpr(inst.dst) << "));\n";
                    }
                    out << "    " << localPtrExpr(inst.dst) << "->tag = " << static_cast<uint32_t>(inst.immU64) << "u;\n";
                    break;
                case LirOp::EnumFieldGet: {
                    uint32_t vi = static_cast<uint32_t>(inst.immU64 >> 32u);
                    uint32_t efi = static_cast<uint32_t>(inst.immU64 & 0xFFFFFFFFu);
                    out << "    ykc_l" << inst.dst << " = " << localPtrExpr(inst.lhs) << "->u.v_" << vi << ".f_" << efi << ";\n";
                    break;
                }
                case LirOp::EnumFieldSet: {
                    uint32_t vi = static_cast<uint32_t>(inst.immU64 >> 32u);
                    uint32_t efi = static_cast<uint32_t>(inst.immU64 & 0xFFFFFFFFu);
                    out << "    " << localPtrExpr(inst.lhs) << "->u.v_" << vi << ".f_" << efi << " = " << localValExpr(inst.rhs) << ";\n";
                    break;
                }
                case LirOp::PanicNullAssert:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_panic_null_assertion(ykc_sp);\n";
                    break;
                case LirOp::PanicCastNull:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_panic_cast(ykc_sp, \"null\", \"" << escapeCString(inst.immStr) << "\");\n";
                    break;
                case LirOp::PanicLateinit:
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    yk_panic_lateinit(ykc_sp, \"" << escapeCString(inst.immStr) << "\");\n";
                    break;
                case LirOp::ClosureNew: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    std::string envExpr = (inst.lhs != INVALID_LIR_ID) ? ("(void*)" + localValExpr(inst.lhs)) : "NULL";
                    const auto& target = mod.functions[inst.targetId];
                    const auto& signature = mod.types.get(mod.types.unwrapNullable(inst.type));
                    // 闭包签名由提升函数提供，接收者计入首个用户参数，环境指针占另一个物理槽
                    if (!target.isClosureEntry || target.closureTypeSig.empty() || signature.kind != TypeKind::Function || signature.funcParamTypes.size() + 1u != target.paramTypes.size() || signature.isSuspend != target.isSuspend) {
                        out << "#error Invalid closure entry contract. Regenerate C with a matching compiler.\n";
                        break;
                    }
                    size_t cloParamCount = signature.funcParamTypes.size();
                    const auto& cloSig = target.closureTypeSig;
                    out << "    ykc_l" << inst.dst << " = yk_aot_closure_new(ykc_sp, yk_inst, ykc_clo_" << inst.targetId << ", " << envExpr << ", " << cloParamCount << "u, \"" << escapeCString(cloSig) << "\");\n";
                    break;
                }
                case LirOp::CallbackAlloc: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    uint32_t cbSigIdx = callbackSigIndexByType.at(inst.srcType);
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    ykc_l" << inst.dst << " = yk_callback_alloc(ykc_sp, (YkClosure*)" << localValExpr(inst.lhs) << ", &ykc_cb_sig_" << cbSigIdx << ", " << (inst.immBool ? "1u" : "0u") << ");\n";
                    break;
                }
                case LirOp::CallClosure: {
                    if (totalRootSlots > 0) {
                        emitSyncRoots();
                    }
                    out << "    ykc_frame.line = " << static_cast<int32_t>(useLine) << ";\n";
                    out << "    {\n";
                    std::string argPtr = "NULL";
                    if (!inst.args.empty()) {
                        out << "        typedef struct {\n";
                        for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                            out << "            " << cTypeName(mod.types, fn.locals[inst.args[ai]].type) << " p_" << ai << ";\n";
                        }
                        out << "        } YkcCloCallArgs_" << fi << "_" << bb.id << "_" << instCounter << ";\n";
                        out << "        YkcCloCallArgs_" << fi << "_" << bb.id << "_" << instCounter << " ykc_ca = { ";
                        for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                            if (ai > 0) {
                                out << ", ";
                            }
                            out << localValExpr(inst.args[ai]);
                        }
                        out << " };\n";
                        argPtr = "&ykc_ca";
                    }
                    if (inst.dst != INVALID_LIR_ID) {
                        out << "        " << cTypeName(mod.types, inst.type) << " ykc_cr = {0};\n";
                        out << "        yk_closure_invoke(ykc_sp, " << localValExpr(inst.lhs) << ", " << argPtr << ", &ykc_cr);\n";
                        out << "        ykc_l" << inst.dst << " = ykc_cr;\n";
                    } else {
                        out << "        yk_closure_invoke(ykc_sp, " << localValExpr(inst.lhs) << ", " << argPtr << ", NULL);\n";
                    }
                    out << "    }\n";
                    break;
                }
                }
            }

            emitLineDirective(out, bb.term.loc.line, lineFile);
            switch (bb.term.kind) {
            case LirTerm::Kind::Jump:
                out << "    goto ykc_bb_" << bb.term.targetTrue << ";\n";
                break;
            case LirTerm::Kind::Branch:
                out << "    if (" << localValExpr(bb.term.valueLocal) << " != 0u) { goto ykc_bb_" << bb.term.targetTrue << "; } else { goto ykc_bb_" << bb.term.targetFalse << "; }\n";
                break;
            case LirTerm::Kind::Suspend:
                emitSyncRoots();
                emitCoroCheckpoint(out, fn, bb.term);
                break;
            case LirTerm::Kind::Cancel:
                out << "    yk_frame_pop(ykc_sp, &ykc_frame);\n    return;\n";
                break;
            case LirTerm::Kind::Return:
                if (fn.isSuspend) {
                    if (bb.term.hasReturnValue && !isVoidRet)
                        out << "    if (ykc_out) memcpy(ykc_out, " << localPtrExpr(bb.term.valueLocal) << ", " << mod.types.sizeOf(fn.returnType) << "u);\n";
                    out << "    yk_frame_pop(ykc_sp, &ykc_frame);\n    return;\n";
                    break;
                }
                out << "    yk_frame_pop(ykc_sp, &ykc_frame);\n";
                if (bb.term.hasReturnValue && !isVoidRet) {
                    out << "    return " << localValExpr(bb.term.valueLocal) << ";\n";
                } else if (!isVoidRet) {
                    if (mod.types.isAggregate(fn.returnType)) {
                        out << "    { " << cTypeName(mod.types, fn.returnType) << " ykc_z = {0}; return ykc_z; }\n";
                    } else {
                        out << "    return 0;\n";
                    }
                } else {
                    out << "    return;\n";
                }
                break;
            case LirTerm::Kind::Unreachable:
                out << "    yk_frame_pop(ykc_sp, &ykc_frame);\n";
                if (!isVoidRet && !fn.isSuspend) {
                    if (mod.types.isAggregate(fn.returnType)) {
                        out << "    { " << cTypeName(mod.types, fn.returnType) << " ykc_z = {0}; return ykc_z; }\n";
                    } else {
                        out << "    return 0;\n";
                    }
                } else {
                    out << "    return;\n";
                }
                break;
            }
        }

        out << "}\n\n";
        if (fn.isClosureEntry) {
            out << "static void ykc_clo_" << fi << "(YkSpace* ykc_sp, void* ykc_env, void* ykc_vm_ctx, const void* ykc_args, void* ykc_ret) {\n";
            out << "    uint32_t yk_inst = (uint32_t)(uintptr_t)ykc_vm_ctx;\n";
            if (fn.paramTypes.size() <= 1u) {
                out << "    (void)ykc_args;\n";
            } else {
                out << "    typedef struct {\n";
                for (size_t pi = 1; pi < fn.paramTypes.size(); ++pi) {
                    out << "        " << cTypeName(mod.types, fn.paramTypes[pi]) << " p_" << (pi - 1) << ";\n";
                }
                out << "    } YkcCloEntryArgs_" << fi << ";\n";
                out << "    if (ykc_args == NULL) { yk_panic(ykc_sp, \"missing arguments\"); }\n";
                out << "    YkcCloEntryArgs_" << fi << " ykc_wa;\n";
                out << "    memcpy(&ykc_wa, ykc_args, " << argFrameReadSize("YkcCloEntryArgs_" + std::to_string(fi), fn.paramTypes.size() - 2u) << ");\n";
            }
            std::string envType = fn.paramTypes.empty() ? "void*" : cTypeName(mod.types, fn.paramTypes[0]);
            emitBridgeCall(fn);
            out << ", (" << envType << ")ykc_env";
            for (size_t pi = 1; pi < fn.paramTypes.size(); ++pi) {
                if (isCByPtrParam(mod.types, fn, pi)) {
                    out << ", &ykc_wa.p_" << (pi - 1);
                } else {
                    out << ", ykc_wa.p_" << (pi - 1);
                }
            }
            finishBridgeCall(fn);
        }
    }

    if (mod.initFuncIndex >= 0) {
        out << "static void ykc_mod_init(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_globals) {\n";
        out << "    (void)ykc_globals;\n";
        out << "    " << funcSymbols[static_cast<size_t>(mod.initFuncIndex)] << "(ykc_sp, yk_inst);\n";
        out << "}\n\n";
    }

    // 生成导出表（覆盖宿主入口与全部跨模块导出函数，含原生入口与统一参数帧封包）
    struct ExportEntry {
        std::string ykName;
        std::string wrapSym;
        std::string retKind;
        size_t paramCount = 0;
        std::string symbolKey;
        uint64_t sigHash = 0;
        std::string nativeSym;
        bool isSuspend;
    };
    std::vector<ExportEntry> exports;
    auto exportWrapper = [](const LirFunction& fn) { return "ykc_wrap_" + std::to_string(fn.id) + "_" + sanitizeIdent(fn.name); };
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (fn.isInit || fn.isImported || fn.isClosureEntry || !fn.isExported) {
            continue;
        }
        std::string wrapSym = exportWrapper(fn);
        bool isVoidRet = (mod.types.get(fn.returnType).kind == TypeKind::Unit || mod.types.get(fn.returnType).kind == TypeKind::Nothing || mod.types.get(fn.returnType).kind == TypeKind::Invalid);
        bool isIntRet = (mod.types.get(fn.returnType).kind == TypeKind::I32);

        out << "static void " << wrapSym << "(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret) {\n";
        if (fn.paramTypes.empty()) {
            out << "    (void)ykc_args;\n";
        } else {
            out << "    typedef struct {\n";
            for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                bool isPtrSlot = (pi == 0 && fn.firstParamIsMutatingRef) || (fn.isExternal && pi < fn.externalParamModes.size() && fn.externalParamModes[pi] == ExternalParamMode::MutPtr);
                if (isPtrSlot) {
                    out << "        " << cParamTypeDecl(mod.types, fn, pi) << " p_" << pi << ";\n";
                } else {
                    out << "        " << cTypeName(mod.types, fn.paramTypes[pi]) << " p_" << pi << ";\n";
                }
            }
            out << "    } YkcExpArgs_" << fi << ";\n";
            out << "    if (ykc_args == NULL) { yk_panic(ykc_sp, \"missing arguments\"); }\n";
            out << "    YkcExpArgs_" << fi << " ykc_wa;\n";
            out << "    memcpy(&ykc_wa, ykc_args, " << argFrameReadSize("YkcExpArgs_" + std::to_string(fi), fn.paramTypes.size() - 1u) << ");\n";
        }
        emitBridgeCall(fn);
        for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
            bool isPtrSlot = (pi == 0 && fn.firstParamIsMutatingRef) || (fn.isExternal && pi < fn.externalParamModes.size() && fn.externalParamModes[pi] == ExternalParamMode::MutPtr);
            if (isCByPtrParam(mod.types, fn, pi) && !isPtrSlot) {
                out << ", &ykc_wa.p_" << pi;
            } else {
                out << ", ykc_wa.p_" << pi;
            }
        }
        finishBridgeCall(fn);

        std::string rk = "YK_VAL_SCALAR";
        if (isVoidRet) {
            rk = "YK_VAL_UNIT";
        } else if (isIntRet) {
            rk = "YK_VAL_INT";
        } else if (mod.types.get(fn.returnType).kind == TypeKind::Boolean) {
            rk = "YK_VAL_BOOL";
        } else if (mod.types.isReference(fn.returnType)) {
            rk = "YK_VAL_REF";
        } else if (mod.types.isAggregate(fn.returnType)) {
            rk = "YK_VAL_AGG";
        }
        std::string symKey = fn.exportSymbolKey.empty() ? fn.name : fn.exportSymbolKey;
        exports.push_back(ExportEntry{fn.name, std::move(wrapSym), rk, fn.paramTypes.size(), std::move(symKey), fn.sigHash, funcSymbols[fi], fn.isSuspend});
    }

    if (!exports.empty()) {
        out << "static const YkExportFuncDesc ykc_exports[] = {\n";
        for (size_t ei = 0; ei < exports.size(); ++ei) {
            out << "    { \"" << escapeCString(exports[ei].ykName) << "\", " << exports[ei].wrapSym << ", " << exports[ei].retKind << ", " << (exports[ei].isSuspend ? "1u" : "0u") << ", " << exports[ei].paramCount << "u, \""
                << escapeCString(exports[ei].symbolKey) << "\", 0x" << std::hex << exports[ei].sigHash << std::dec << "ULL, (void*)(uintptr_t)" << exports[ei].nativeSym << " }";
            if (ei + 1 < exports.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    if (!nativeReqs.empty()) {
        for (size_t ni = 0; ni < nativeReqs.size(); ++ni) {
            if (!nativeReqs[ni].paramTypeSigs.empty()) {
                out << "static const char* const ykc_native_req_params_" << ni << "[] = { ";
                for (size_t pi = 0; pi < nativeReqs[ni].paramTypeSigs.size(); ++pi) {
                    if (pi > 0) {
                        out << ", ";
                    }
                    out << "\"" << escapeCString(nativeReqs[ni].paramTypeSigs[pi]) << "\"";
                }
                out << " };\n";
            }
        }
        out << "static const YkNativeReqDesc ykc_native_reqs[] = {\n";
        for (size_t ni = 0; ni < nativeReqs.size(); ++ni) {
            out << "    { \"" << escapeCString(nativeReqs[ni].name) << "\", " << (nativeReqs[ni].isVal ? "1u" : "0u") << ", " << (nativeReqs[ni].isSuspend ? "1u" : "0u") << ", " << nativeReqs[ni].paramTypeSigs.size() << "u, ";
            if (!nativeReqs[ni].paramTypeSigs.empty()) {
                out << "ykc_native_req_params_" << ni;
            } else {
                out << "NULL";
            }
            out << ", \"" << escapeCString(nativeReqs[ni].retTypeSig) << "\", " << (nativeResultRoots[ni] == INVALID_TYPE_ID ? "NULL" : valueTdRef(mod.types, nativeResultRoots[ni])) << " }";
            if (ni + 1 < nativeReqs.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    std::vector<std::string> globalRefOffsetExprs;
    std::vector<std::string> globalSubFieldExprs;
    std::string globalStructTag = "YkGlobals_" + sanitizeIdent(mod.moduleName);
    for (const auto& g : mod.globals) {
        const TypeInfo& gti = mod.types.get(g.type);
        if (!gti.hasRefs) {
            continue;
        }
        if (!gti.hasConditionalRefs && gti.subFields.empty() && !gti.refOffsets.empty()) {
            for (uint32_t ro : gti.refOffsets) {
                globalRefOffsetExprs.push_back("(uint32_t)(offsetof(" + globalStructTag + ", g_" + std::to_string(g.id) + ") + " + std::to_string(ro) + "u)");
            }
        } else {
            globalSubFieldExprs.push_back("{ (uint32_t)offsetof(" + globalStructTag + ", g_" + std::to_string(g.id) + "), 1u, 0u, " + tdRefExpr(g.type) + " }");
        }
    }
    if (!globalRefOffsetExprs.empty()) {
        out << "static const uint32_t ykc_global_ref_offsets[] = {\n    ";
        for (size_t i = 0; i < globalRefOffsetExprs.size(); ++i) {
            if (i > 0) {
                out << ", ";
            }
            out << globalRefOffsetExprs[i];
        }
        out << "\n};\n\n";
    }
    if (!globalSubFieldExprs.empty()) {
        out << "static const YkGcSubField ykc_global_sub_fields[] = {\n";
        for (size_t i = 0; i < globalSubFieldExprs.size(); ++i) {
            out << "    " << globalSubFieldExprs[i];
            if (i + 1 < globalSubFieldExprs.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    // 输出虚表包装函数体与单例初始化包装函数体
    for (uint32_t targetFi : vwrapFuncOrder) {
        const auto& vfn = mod.functions[targetFi];
        out << "static void ykc_vwrap_fn_" << targetFi << "(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret) {\n";
        if (vfn.paramTypes.empty()) {
            out << "    (void)ykc_args;\n";
        } else {
            out << "    typedef struct {\n";
            for (size_t pi = 0; pi < vfn.paramTypes.size(); ++pi) {
                out << "        " << cTypeName(mod.types, vfn.paramTypes[pi]) << " p_" << pi << ";\n";
            }
            out << "    } YkcVwArgs_" << targetFi << ";\n";
            out << "    if (ykc_args == NULL) { yk_panic(ykc_sp, \"missing arguments\"); }\n";
            out << "    YkcVwArgs_" << targetFi << " ykc_wa;\n";
            out << "    memcpy(&ykc_wa, ykc_args, " << argFrameReadSize("YkcVwArgs_" + std::to_string(targetFi), vfn.paramTypes.size() - 1u) << ");\n";
        }
        emitBridgeCall(vfn);
        for (size_t pi = 0; pi < vfn.paramTypes.size(); ++pi) {
            if (isCByPtrParam(mod.types, vfn, pi)) {
                out << ", &ykc_wa.p_" << pi;
            } else {
                out << ", ykc_wa.p_" << pi;
            }
        }
        finishBridgeCall(vfn);
    }

    for (size_t si = 0; si < mod.singletons.size(); ++si) {
        const auto& s = mod.singletons[si];
        out << "static void ykc_sinit_" << si << "(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret) {\n";
        out << "    (void)ykc_args;\n";
        out << "    " << cTypeName(mod.types, s.type) << " ykc_inst = " << funcSymbols[s.initFuncId] << "(ykc_sp, yk_inst);\n";
        out << "    if (ykc_ret != NULL) { memcpy(ykc_ret, &ykc_inst, sizeof(ykc_inst)); }\n";
        out << "}\n\n";
    }
    if (!mod.singletons.empty()) {
        out << "static const YkSingletonDesc ykc_singletons[] = {\n";
        for (size_t si = 0; si < mod.singletons.size(); ++si) {
            out << "    { \"" << escapeCString(mod.singletons[si].name) << "\", ykc_sinit_" << si << " }";
            if (si + 1 < mod.singletons.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    if (!externalImports.empty()) {
        out << "static const YkExternalImportDesc ykc_externals[] = {\n";
        for (size_t ei = 0; ei < externalImports.size(); ++ei) {
            out << "    { \"" << escapeCString(externalImports[ei].dll) << "\", \"" << escapeCString(externalImports[ei].symbol) << "\" }";
            if (ei + 1 < externalImports.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    if (!mod.requiredDepModules.empty()) {
        out << "static const char* const ykc_dep_names[] = {\n";
        for (size_t di = 0; di < mod.requiredDepModules.size(); ++di) {
            out << "    \"" << escapeCString(mod.requiredDepModules[di]) << "\"";
            if (di + 1 < mod.requiredDepModules.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    if (!mod.imports.empty()) {
        out << "static const YkImportFuncDesc ykc_import_funcs[] = {\n";
        for (size_t ii = 0; ii < mod.imports.size(); ++ii) {
            out << "    { \"" << escapeCString(mod.imports[ii].moduleName) << "\", \"" << escapeCString(mod.imports[ii].symbolKey) << "\", 0x" << std::hex << mod.imports[ii].sigHash << std::dec << "ULL, (void*)(uintptr_t)ykc_imp_thunk_"
                << ii << " }";
            if (ii + 1 < mod.imports.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    auto emitContractTable = [&](const char* varName, const std::vector<LirContractEntry>& entries) {
        if (entries.empty()) {
            return;
        }
        out << "static const YkContractEntryDesc " << varName << "[] = {\n";
        for (size_t ci = 0; ci < entries.size(); ++ci) {
            out << "    { \"" << escapeCString(entries[ci].moduleName) << "\", \"" << escapeCString(entries[ci].key) << "\", 0x" << std::hex << entries[ci].hash << std::dec << "ULL }";
            if (ci + 1 < entries.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    };
    emitContractTable("ykc_export_type_contracts", mod.exportedTypeContracts);
    emitContractTable("ykc_import_type_contracts", mod.importedTypeContracts);
    emitContractTable("ykc_export_body_contracts", mod.exportedBodyContracts);
    emitContractTable("ykc_import_body_contracts", mod.importedBodyContracts);

    if (!mod.hostTypeContracts.empty()) {
        auto emitOptCStr = [&](const std::string& s) {
            if (s.empty()) {
                out << "NULL";
            } else {
                out << "\"" << escapeCString(s) << "\"";
            }
        };
        for (size_t ti = 0; ti < mod.hostTypeContracts.size(); ++ti) {
            const auto& ht = mod.hostTypeContracts[ti];
            if (!ht.fields.empty()) {
                out << "static const YkTypeFieldContractDesc ykc_ht_fields_" << ti << "[] = {\n";
                for (size_t fi = 0; fi < ht.fields.size(); ++fi) {
                    const auto& f = ht.fields[fi];
                    out << "    { \"" << escapeCString(f.name) << "\", \"" << escapeCString(f.typeSig) << "\", " << f.offset << "u, " << f.size << "u, " << f.align << "u, " << (f.isMutable ? "1u" : "0u") << " }";
                    if (fi + 1 < ht.fields.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
                out << "};\n";
            }
            if (!ht.variants.empty()) {
                for (size_t vi = 0; vi < ht.variants.size(); ++vi) {
                    const auto& v = ht.variants[vi];
                    if (!v.payloadFields.empty()) {
                        out << "static const YkTypeFieldContractDesc ykc_ht_vfields_" << ti << "_" << vi << "[] = {\n";
                        for (size_t fi = 0; fi < v.payloadFields.size(); ++fi) {
                            const auto& f = v.payloadFields[fi];
                            out << "    { \"" << escapeCString(f.name) << "\", \"" << escapeCString(f.typeSig) << "\", " << f.offset << "u, " << f.size << "u, " << f.align << "u, 0u }";
                            if (fi + 1 < v.payloadFields.size()) {
                                out << ",";
                            }
                            out << "\n";
                        }
                        out << "};\n";
                    }
                }
                out << "static const YkEnumVariantContractDesc ykc_ht_variants_" << ti << "[] = {\n";
                for (size_t vi = 0; vi < ht.variants.size(); ++vi) {
                    const auto& v = ht.variants[vi];
                    out << "    { \"" << escapeCString(v.name) << "\", " << v.ordinal << "u, " << v.payloadFields.size() << "u, ";
                    if (!v.payloadFields.empty()) {
                        out << "ykc_ht_vfields_" << ti << "_" << vi;
                    } else {
                        out << "NULL";
                    }
                    out << " }";
                    if (vi + 1 < ht.variants.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
                out << "};\n";
            }
            if (!ht.ctors.empty()) {
                for (size_t ci = 0; ci < ht.ctors.size(); ++ci) {
                    if (!ht.ctors[ci].paramTypeSigs.empty()) {
                        out << "static const char* const ykc_ht_ctor_params_" << ti << "_" << ci << "[] = { ";
                        for (size_t pi = 0; pi < ht.ctors[ci].paramTypeSigs.size(); ++pi) {
                            if (pi > 0) {
                                out << ", ";
                            }
                            out << "\"" << escapeCString(ht.ctors[ci].paramTypeSigs[pi]) << "\"";
                        }
                        out << " };\n";
                    }
                }
                out << "static const YkTypeCtorContractDesc ykc_ht_ctors_" << ti << "[] = {\n";
                for (size_t ci = 0; ci < ht.ctors.size(); ++ci) {
                    const auto& c = ht.ctors[ci];
                    out << "    { " << c.paramTypeSigs.size() << "u, ";
                    if (!c.paramTypeSigs.empty()) {
                        out << "ykc_ht_ctor_params_" << ti << "_" << ci;
                    } else {
                        out << "NULL";
                    }
                    out << ", ";
                    emitOptCStr(c.exportSymbolKey);
                    out << ", " << (c.hasHiddenContext ? "1u" : "0u") << " }";
                    if (ci + 1 < ht.ctors.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
                out << "};\n";
            }
            if (!ht.props.empty()) {
                out << "static const YkTypePropContractDesc ykc_ht_props_" << ti << "[] = {\n";
                for (size_t pi = 0; pi < ht.props.size(); ++pi) {
                    const auto& p = ht.props[pi];
                    out << "    { \"" << escapeCString(p.name) << "\", \"" << escapeCString(p.typeSig) << "\", " << (p.hasPublicSetter ? "1u" : "0u") << ", ";
                    emitOptCStr(p.getterSymbolKey);
                    out << ", ";
                    emitOptCStr(p.setterSymbolKey);
                    out << ", " << (p.getterHasHiddenContext ? "1u" : "0u") << ", " << (p.setterHasHiddenContext ? "1u" : "0u") << " }";
                    if (pi + 1 < ht.props.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
                out << "};\n";
            }
            if (!ht.methods.empty()) {
                for (size_t mi = 0; mi < ht.methods.size(); ++mi) {
                    if (!ht.methods[mi].paramTypeSigs.empty()) {
                        out << "static const char* const ykc_ht_method_params_" << ti << "_" << mi << "[] = { ";
                        for (size_t pi = 0; pi < ht.methods[mi].paramTypeSigs.size(); ++pi) {
                            if (pi > 0) {
                                out << ", ";
                            }
                            out << "\"" << escapeCString(ht.methods[mi].paramTypeSigs[pi]) << "\"";
                        }
                        out << " };\n";
                    }
                }
                out << "static const YkTypeMethodContractDesc ykc_ht_methods_" << ti << "[] = {\n";
                for (size_t mi = 0; mi < ht.methods.size(); ++mi) {
                    const auto& m = ht.methods[mi];
                    out << "    { \"" << escapeCString(m.name) << "\", " << m.paramTypeSigs.size() << "u, ";
                    if (!m.paramTypeSigs.empty()) {
                        out << "ykc_ht_method_params_" << ti << "_" << mi;
                    } else {
                        out << "NULL";
                    }
                    out << ", \"" << escapeCString(m.retTypeSig) << "\", " << (m.isMutating ? "1u" : "0u") << ", ";
                    emitOptCStr(m.exportSymbolKey);
                    out << ", " << (m.hasHiddenContext ? "1u" : "0u") << " }";
                    if (mi + 1 < ht.methods.size()) {
                        out << ",";
                    }
                    out << "\n";
                }
                out << "};\n";
            }
        }
        out << "static const YkTypeContractDesc ykc_host_types[] = {\n";
        for (size_t ti = 0; ti < mod.hostTypeContracts.size(); ++ti) {
            const auto& ht = mod.hostTypeContracts[ti];
            out << "    { \"" << escapeCString(ht.qualifiedName) << "\", " << static_cast<unsigned>(ht.kind) << "u, 0x" << std::hex << ht.flags << std::dec << "u, 0x" << std::hex << ht.typeId << std::dec << "ULL, " << ht.size << "u, "
                << ht.align << "u, 0x" << std::hex << ht.layoutHash << std::dec << "ULL, " << ht.fields.size() << "u, ";
            out << (!ht.fields.empty() ? ("ykc_ht_fields_" + std::to_string(ti)) : "NULL") << ", " << ht.enumPayloadOffset << "u, " << ht.variants.size() << "u, ";
            out << (!ht.variants.empty() ? ("ykc_ht_variants_" + std::to_string(ti)) : "NULL") << ", " << ht.ctors.size() << "u, ";
            out << (!ht.ctors.empty() ? ("ykc_ht_ctors_" + std::to_string(ti)) : "NULL") << ", " << ht.props.size() << "u, ";
            out << (!ht.props.empty() ? ("ykc_ht_props_" + std::to_string(ti)) : "NULL") << ", " << ht.methods.size() << "u, ";
            out << (!ht.methods.empty() ? ("ykc_ht_methods_" + std::to_string(ti)) : "NULL") << ", ";
            std::string gcDescExpr = "NULL";
            if ((ht.kind == HostContractTypeKind::Struct || ht.kind == HostContractTypeKind::Enum) && mod.types.isValid(ht.typeIdInModule)) {
                TypeId canonHt = mod.types.canonicalOf(ht.typeIdInModule);
                if (canonHt < needsValueTd.size() && needsValueTd[canonHt]) {
                    gcDescExpr = "&ykc_td_" + std::to_string(canonHt);
                }
            }
            std::string arrDescExpr = "NULL";
            if (mod.types.isValid(ht.valueArrayTypeId)) {
                TypeId canonArr = mod.types.canonicalOf(ht.valueArrayTypeId);
                if (mod.types.get(canonArr).kind == TypeKind::Class && mod.types.get(canonArr).isBuiltinArray) {
                    arrDescExpr = "&ykc_td_" + std::to_string(canonArr);
                }
            }
            out << gcDescExpr << ", " << arrDescExpr << " }";
            if (ti + 1 < mod.hostTypeContracts.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    if (!mod.globals.empty()) {
        out << "static const YkGlobalSlotDesc ykc_global_slots[] = {\n";
        for (size_t gi = 0; gi < mod.globals.size(); ++gi) {
            const auto& g = mod.globals[gi];
            bool gIsRef = mod.types.isReference(g.type);
            bool gAllowsNull = mod.types.isNullable(g.type);
            uint64_t gRefTypeId = 0ULL;
            if (gIsRef) {
                TypeId base = mod.types.canonicalOf(mod.types.unwrapNullable(g.type));
                TypeKind bk = mod.types.get(base).kind;
                if (bk == TypeKind::String) {
                    gRefTypeId = 0x58B4B3ECD4EB6238ULL;
                } else if (bk == TypeKind::AnyRef) {
                    gRefTypeId = 0x47C32D9C7E3804FAULL;
                } else if (bk == TypeKind::NativeHandle) {
                    gRefTypeId = 0x1D0D7DF0009F49D4ULL;
                } else if (bk == TypeKind::Function) {
                    gRefTypeId = 0x594B5F434C4F5352ULL;
                } else if (bk == TypeKind::Class || bk == TypeKind::Interface) {
                    gRefTypeId = mod.types.get(base).typeHash;
                }
            }
            out << "    { \"" << escapeCString(g.name) << "\", (uint32_t)offsetof(" << globalStructTag << ", g_" << g.id << "), (uint32_t)sizeof(((" << globalStructTag << "*)0)->g_" << g.id << "), " << (g.isNative ? "1u" : "0u") << ", "
                << (gIsRef ? "1u" : "0u") << ", " << (gAllowsNull ? "1u" : "0u") << ", ";
            if (g.isNative) {
                out << "\"" << escapeCString(g.nativeName) << "\"";
            } else {
                out << "NULL";
            }
            out << ", \"" << escapeCString(mod.types.hostTypeSigOf(g.type)) << "\", 0x" << std::hex << gRefTypeId << std::dec << "ULL }";
            if (gi + 1 < mod.globals.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    std::vector<std::pair<std::string, TypeId>> validValueArrayDescs;
    for (const auto& vad : mod.valueArrayDescs) {
        if (!mod.types.isValid(vad.arrayTypeId)) {
            continue;
        }
        TypeId canonArr = mod.types.canonicalOf(vad.arrayTypeId);
        if (mod.types.get(canonArr).kind == TypeKind::Class && mod.types.get(canonArr).isBuiltinArray) {
            validValueArrayDescs.emplace_back(vad.elemTypeSig, canonArr);
        }
    }
    if (!validValueArrayDescs.empty()) {
        out << "static const YkValueArrayDesc ykc_value_array_descs[] = {\n";
        for (size_t vi = 0; vi < validValueArrayDescs.size(); ++vi) {
            out << "    { \"" << escapeCString(validValueArrayDescs[vi].first) << "\", &ykc_td_" << validValueArrayDescs[vi].second << " }";
            if (vi + 1 < validValueArrayDescs.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    std::string mainEntryExpr = "NULL";
    std::string mainRetKindExpr = "YK_VAL_UNIT";
    if (mod.mainFuncIndex >= 0 && static_cast<size_t>(mod.mainFuncIndex) < mod.functions.size()) {
        size_t mfi = static_cast<size_t>(mod.mainFuncIndex);
        const auto& mfn = mod.functions[mfi];
        bool mainIsInt = (mod.types.get(mfn.returnType).kind == TypeKind::I32);
        mainEntryExpr = "ykc_main_entry";
        mainRetKindExpr = mainIsInt ? "YK_VAL_INT" : "YK_VAL_UNIT";
        out << "static void ykc_main_entry(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret) {\n";
        out << "    (void)ykc_args;\n";
        if (mainIsInt) {
            out << "    int32_t ykc_r = " << funcSymbols[mfi] << "(ykc_sp, yk_inst);\n";
            out << "    if (ykc_ret != NULL) { memcpy(ykc_ret, &ykc_r, sizeof(ykc_r)); }\n";
        } else {
            out << "    (void)ykc_ret;\n";
            out << "    " << funcSymbols[mfi] << "(ykc_sp, yk_inst);\n";
        }
        out << "}\n\n";
    }

    if (!mod.hostExportFuncs.empty()) {
        for (size_t hi = 0; hi < mod.hostExportFuncs.size(); ++hi) {
            const auto& hf = mod.hostExportFuncs[hi];
            if (!hf.paramTypeSigs.empty()) {
                out << "static const char* const ykc_hfp_" << hi << "[] = { ";
                for (size_t pi = 0; pi < hf.paramTypeSigs.size(); ++pi) {
                    if (pi > 0) {
                        out << ", ";
                    }
                    out << "\"" << escapeCString(hf.paramTypeSigs[pi]) << "\"";
                }
                out << " };\n";
            }
        }
        out << "static const YkHostExportFuncDesc ykc_host_funcs[] = {\n";
        for (size_t hi = 0; hi < mod.hostExportFuncs.size(); ++hi) {
            const auto& hf = mod.hostExportFuncs[hi];
            out << "    { \"" << escapeCString(hf.qualifiedName) << "\", \"" << escapeCString(hf.shortName) << "\", " << (hf.isRootNs ? "1u" : "0u") << ", " << static_cast<unsigned>(hf.visibility) << "u, "
                << (hf.hasHiddenContext ? "1u" : "0u") << ", " << (hf.isSuspend ? "1u" : "0u") << ", " << hf.paramTypeSigs.size() << "u, " << (!hf.paramTypeSigs.empty() ? ("ykc_hfp_" + std::to_string(hi)) : "NULL") << ", \""
                << escapeCString(hf.retTypeSig) << "\", ";
            if (hf.exportSymbolKey.empty()) {
                out << "NULL";
            } else {
                out << "\"" << escapeCString(hf.exportSymbolKey) << "\"";
            }
            out << ", 0x" << std::hex << hf.sigHash << std::dec << "ULL }";
            if (hi + 1 < mod.hostExportFuncs.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    struct AotTestEntry {
        std::string symbol;
        std::string wrapSym;
    };
    std::vector<AotTestEntry> testEntries;
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (!fn.isTestEntry || fn.isImported || !fn.paramTypes.empty()) {
            continue;
        }
        std::string wrapSym = "ykc_test_wrap_" + std::to_string(fi) + "_" + sanitizeIdent(fn.name);
        out << "static void " << wrapSym << "(YkSpace* ykc_sp, uint32_t yk_inst, void* ykc_args, void* ykc_ret) {\n";
        out << "    (void)ykc_args;\n";
        out << "    (void)ykc_ret;\n";
        out << "    " << funcSymbols[fi] << "(ykc_sp, yk_inst);\n";
        out << "}\n\n";
        testEntries.push_back(AotTestEntry{fn.name, std::move(wrapSym)});
    }
    if (!testEntries.empty()) {
        out << "static const YkTestEntryDesc ykc_test_entries[] = {\n";
        for (size_t ti = 0; ti < testEntries.size(); ++ti) {
            out << "    { \"" << escapeCString(testEntries[ti].symbol) << "\", " << testEntries[ti].wrapSym << " }";
            if (ti + 1 < testEntries.size()) {
                out << ",";
            }
            out << "\n";
        }
        out << "};\n\n";
    }

    out << "static const YkTypeDesc* const ykc_type_descs[] = {\n";
    for (const auto& sym : tdTableSyms) {
        out << "    &" << sym << ",\n";
    }
    out << "};\n\n";

    // 本模块引入的名义类型表示（D11）：与字节码的类型尾段出自同一计算
    size_t typeRepCount = 0;
    for (size_t ti = 0; ti < mod.typeMigrationMetas.size(); ++ti) {
        const auto& tm = mod.typeMigrationMetas[ti];
        if (tm.repHash == 0u && tm.instRepHash == 0u) {
            continue;
        }
        if (tm.repHash != 0u) {
            if (typeRepCount == 0u) {
                out << "static const YkTypeRepDesc ykc_type_reps[] = {\n";
            }
            out << "    { 0x" << std::hex << mod.types.get(static_cast<TypeId>(ti)).typeHash << "ULL, 0x" << tm.repHash << std::dec << "ULL, \"" << escapeCString(tm.fallbackKey.empty() ? tm.primaryKey : tm.fallbackKey) << "\" },\n";
            ++typeRepCount;
        }
        if (tm.instRepHash != 0u && tm.instRepKeyHash != 0u) {
            if (typeRepCount == 0u) {
                out << "static const YkTypeRepDesc ykc_type_reps[] = {\n";
            }
            out << "    { 0x" << std::hex << tm.instRepKeyHash << "ULL, 0x" << tm.instRepHash << std::dec << "ULL, \"" << escapeCString(tm.instRepName) << "\" },\n";
            ++typeRepCount;
        }
    }
    if (typeRepCount > 0u) {
        out << "};\n\n";
    }

    // 通过既有入口地址查找。导出与虚分派包装可共用同一函数的读取表
    size_t readEntries = 0;
    if (!mod.coroReads.empty()) {
        for (const auto& [id, reads] : mod.coroReads)
            emitCoroReads(out, mod, "fn_" + std::to_string(id), reads);
        out << "static const YkCoroEntryReads ykc_read_entries[] = {\n";
        for (const auto& [id, reads] : mod.coroReads) {
            auto entry = [&](const std::string& symbol) {
                out << "    { (uintptr_t)" << symbol << ", " << reads.size() << "u, ykc_reads_fn_" << id << " },\n";
                ++readEntries;
            };
            const auto& fn = mod.functions.at(id);
            if (fn.isClosureEntry)
                entry("ykc_clo_" + std::to_string(id));
            else if (fn.isExported && !fn.isInit && !fn.isImported)
                entry(exportWrapper(fn));
            if (vwrapFuncSeen.contains(id))
                entry("ykc_vwrap_fn_" + std::to_string(id));
        }
        for (size_t i = 0; i < mod.singletons.size(); ++i) {
            auto id = mod.singletons[i].initFuncId;
            if (auto it = mod.coroReads.find(id); it != mod.coroReads.end()) {
                out << "    { (uintptr_t)ykc_sinit_" << i << ", " << it->second.size() << "u, ykc_reads_fn_" << id << " },\n";
                ++readEntries;
            }
        }
        out << "};\n\n";
    }
    out << "const YkModuleDesc " << result.moduleSymbol << " = {\n";
    out << "    YK_MODULE_MAGIC,\n";
    out << "    YK_RUNTIME_ABI_VERSION,\n";
    out << "    \"" << escapeCString(mod.moduleName) << "\",\n";
    out << "    " << (!mod.globals.empty() ? ("sizeof(" + globalStructTag + ")") : "0u") << ",\n";
    out << "    " << (!mod.globals.empty() ? ("_Alignof(" + globalStructTag + ")") : "0u") << ",\n";
    out << "    " << (mod.initFuncIndex >= 0 ? "ykc_mod_init" : "NULL") << ",\n";
    out << "    " << exports.size() << "u,\n";
    out << "    " << (!exports.empty() ? "ykc_exports" : "NULL") << ",\n";
    out << "    " << globalRefOffsetExprs.size() << "u,\n";
    out << "    " << (!globalRefOffsetExprs.empty() ? "ykc_global_ref_offsets" : "NULL") << ",\n";
    out << "    " << nativeReqs.size() << "u,\n";
    out << "    " << (!nativeReqs.empty() ? "ykc_native_reqs" : "NULL") << ",\n";
    out << "    " << mod.singletons.size() << "u,\n";
    out << "    " << (!mod.singletons.empty() ? "ykc_singletons" : "NULL") << ",\n";
    out << "    " << globalSubFieldExprs.size() << "u,\n";
    out << "    " << (!globalSubFieldExprs.empty() ? "ykc_global_sub_fields" : "NULL") << ",\n";
    out << "    " << externalImports.size() << "u,\n";
    out << "    " << (!externalImports.empty() ? "ykc_externals" : "NULL") << ",\n";
    out << "    " << mod.requiredDepModules.size() << "u,\n";
    out << "    " << (!mod.requiredDepModules.empty() ? "ykc_dep_names" : "NULL") << ",\n";
    out << "    " << mod.imports.size() << "u,\n";
    out << "    " << (!mod.imports.empty() ? "ykc_import_funcs" : "NULL") << ",\n";
    out << "    " << mod.exportedTypeContracts.size() << "u,\n";
    out << "    " << (!mod.exportedTypeContracts.empty() ? "ykc_export_type_contracts" : "NULL") << ",\n";
    out << "    " << mod.importedTypeContracts.size() << "u,\n";
    out << "    " << (!mod.importedTypeContracts.empty() ? "ykc_import_type_contracts" : "NULL") << ",\n";
    out << "    " << mod.exportedBodyContracts.size() << "u,\n";
    out << "    " << (!mod.exportedBodyContracts.empty() ? "ykc_export_body_contracts" : "NULL") << ",\n";
    out << "    " << mod.importedBodyContracts.size() << "u,\n";
    out << "    " << (!mod.importedBodyContracts.empty() ? "ykc_import_body_contracts" : "NULL") << ",\n";
    out << "    " << mod.hostTypeContracts.size() << "u,\n";
    out << "    " << (!mod.hostTypeContracts.empty() ? "ykc_host_types" : "NULL") << ",\n";
    out << "    " << mod.globals.size() << "u,\n";
    out << "    " << (!mod.globals.empty() ? "ykc_global_slots" : "NULL") << ",\n";
    out << "    " << validValueArrayDescs.size() << "u,\n";
    out << "    " << (!validValueArrayDescs.empty() ? "ykc_value_array_descs" : "NULL") << ",\n";
    out << "    " << mainEntryExpr << ",\n";
    out << "    " << mainRetKindExpr << ",\n";
    out << "    " << mod.hostExportFuncs.size() << "u,\n";
    out << "    " << (!mod.hostExportFuncs.empty() ? "ykc_host_funcs" : "NULL") << ",\n";
    out << "    " << testEntries.size() << "u,\n";
    out << "    " << (!testEntries.empty() ? "ykc_test_entries" : "NULL") << ",\n";
    out << "    " << tdTableSyms.size() << "u,\n";
    out << "    ykc_type_descs,\n";
    out << "    " << typeRepCount << "u,\n";
    out << "    " << (typeRepCount > 0u ? "ykc_type_reps" : "NULL") << ",\n";
    out << "    " << readEntries << "u, " << (readEntries ? "ykc_read_entries" : "NULL") << "\n";
    out << "};\n\n";
    out << "const YkModuleDesc* const YK_AOT_IMAGE_DESC(YK_RUNTIME_ABI_VERSION) = &" << result.moduleSymbol << ";\n";
    // 映像元数据节 .ykmeta：装载、校验与打包时无需执行映像即可核对运行时 ABI 与模块名（布局见 ykrt/core/image_meta.h）
    if (!mod.moduleName.empty() && mod.moduleName.size() <= 235u) {
        out << "\n#if defined(YK_AOT_IMAGE)\n";
        // 以 clang 节编译指示放入 .ykmeta，避免生成保留的下划线前缀标识符；链接时由 /INCLUDE:ykc_image_meta 保留
        out << "#pragma clang section rodata=\".ykmeta\"\n";
        out << "const unsigned char ykc_image_meta[256] = {\n    'Y', 'K', 'N', 'M', 'E', 'T', 'A', '1', 1u, 0u, 0u, 0u,\n";
        for (unsigned shift = 0; shift < 32u; shift += 8u)
            out << " " << ((YK_RUNTIME_ABI_VERSION >> shift) & 0xFFu) << "u,";
        out << "\n";
        const size_t n = mod.moduleName.size();
        out << "    " << (n & 0xFFu) << "u, " << ((n >> 8u) & 0xFFu) << "u, 0u, 0u,\n   ";
        for (unsigned char c : mod.moduleName) {
            out << " " << static_cast<unsigned>(c) << "u,";
        }
        out << "\n};\n#pragma clang section rodata=\"\"\n#endif\n";
    }

    result.cSource = out.str();
    return result;
}

} // namespace yk
