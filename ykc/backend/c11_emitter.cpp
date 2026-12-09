#include "backend/c11_emitter.hpp"
#include "backend/mangler.hpp"

#include <limits>
#include <sstream>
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
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

const char* cTypeName(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Int:
        return "int32_t";
    case TypeKind::Boolean:
        return "uint8_t";
    case TypeKind::Unit:
    case TypeKind::Nothing:
    case TypeKind::Invalid:
        return "void";
    }
    return "void";
}

bool isValueStorageType(const TypeTable& types, TypeId id) {
    TypeKind k = types.get(id).kind;
    return k == TypeKind::Int || k == TypeKind::Boolean;
}

void emitLineDirective(std::ostringstream& out, uint32_t line, const std::string& escapedFile) {
    uint32_t useLine = (line > 0) ? line : 1u;
    out << "#line " << useLine << " \"" << escapedFile << "\"\n";
}

} // namespace

C11EmitOutput emitC11(const LirModule& mod) {
    C11EmitOutput result;
    result.moduleSymbol = mangleModuleDescriptor(mod.moduleName);

    std::vector<std::string> funcSymbols;
    funcSymbols.reserve(mod.functions.size());
    for (const auto& fn : mod.functions) {
        funcSymbols.push_back(mangleFuncSymbol(mod.moduleName, "", fn.name, fn.paramTypes, mod.types, fn.isInit));
    }

    const std::string escapedFile = escapeCString(mod.sourceFile);

    std::ostringstream out;
    out << "#include \"yaniko/runtime.h\"\n";
    out << "#include <limits.h>\n";
    out << "#include <stdint.h>\n\n";

    // 运行期数值保护辅助（避免 C 有符号未定义行为，并在除零时触发 panic）
    out << "static inline int32_t ykrt_c_div_i32(YkSpace* sp, int32_t a, int32_t b) {\n";
    out << "    if (b == 0) {\n";
    out << "        yk_panic(sp, \"integer division by zero\");\n";
    out << "    }\n";
    out << "    if (a == INT32_MIN && b == -1) {\n";
    out << "        return INT32_MIN;\n";
    out << "    }\n";
    out << "    return a / b;\n";
    out << "}\n\n";

    out << "static inline int32_t ykrt_c_rem_i32(YkSpace* sp, int32_t a, int32_t b) {\n";
    out << "    if (b == 0) {\n";
    out << "        yk_panic(sp, \"integer division by zero\");\n";
    out << "    }\n";
    out << "    if (a == INT32_MIN && b == -1) {\n";
    out << "        return 0;\n";
    out << "    }\n";
    out << "    return a % b;\n";
    out << "}\n\n";

    if (!mod.globals.empty()) {
        out << "typedef struct YkGlobals_" << mod.moduleName << " {\n";
        for (const auto& g : mod.globals) {
            out << "    " << cTypeName(mod.types, g.type) << " g_" << g.id << ";\n";
        }
        out << "} YkGlobals_" << mod.moduleName << ";\n\n";
        out << "static uint32_t _yk_mod_slot = UINT32_MAX;\n\n";
    }

    // 前置声明全部生成函数
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        out << "static inline " << cTypeName(mod.types, fn.returnType) << " " << funcSymbols[fi] << "(YkSpace* _sp";
        for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
            out << ", " << cTypeName(mod.types, fn.paramTypes[pi]) << " _l" << pi;
        }
        out << ");\n";
    }
    out << "\n";

    // 生成函数体
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        const std::string& sym = funcSymbols[fi];
        const std::string fiSym = "_fi_" + sym;

        out << "static const YkFuncInfo " << fiSym << " = { \"" << escapeCString(fn.name) << "\", \"" << escapedFile << "\" };\n\n";

        out << "static inline " << cTypeName(mod.types, fn.returnType) << " " << sym << "(YkSpace* _sp";
        for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
            out << ", " << cTypeName(mod.types, fn.paramTypes[pi]) << " _l" << pi;
        }
        out << ") {\n";

        for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
            out << "    (void)_l" << pi << ";\n";
        }

        // 统一帧与源码行号追踪（含 Shadow Stack 头部）
        out << "    YkFrame _frame = { NULL, &" << fiSym << ", " << static_cast<int32_t>(fn.declLine > 0 ? fn.declLine : 1u) << ", 0, NULL };\n";
        out << "    yk_frame_push(_sp, &_frame);\n";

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
        if (usesGlobals && !mod.globals.empty()) {
            out << "    YkGlobals_" << mod.moduleName << "* _g = (YkGlobals_" << mod.moduleName << "*)yk_space_module_globals(_sp, _yk_mod_slot);\n";
        }

        // 声明局部与临时变量
        for (size_t li = fn.paramTypes.size(); li < fn.locals.size(); ++li) {
            const auto& loc = fn.locals[li];
            if (!isValueStorageType(mod.types, loc.type)) {
                continue;
            }
            out << "    " << cTypeName(mod.types, loc.type) << " _l" << loc.id << " = 0;\n";
            out << "    (void)_l" << loc.id << ";\n";
        }

        bool isVoidRet = (mod.types.get(fn.returnType).kind == TypeKind::Unit || mod.types.get(fn.returnType).kind == TypeKind::Nothing);

        std::vector<bool> blockReferenced(fn.blocks.size(), false);
        for (const auto& bb : fn.blocks) {
            if (bb.term.kind == LirTerm::Kind::Jump && bb.term.targetTrue < blockReferenced.size()) {
                blockReferenced[bb.term.targetTrue] = true;
            } else if (bb.term.kind == LirTerm::Kind::Branch) {
                if (bb.term.targetTrue < blockReferenced.size()) {
                    blockReferenced[bb.term.targetTrue] = true;
                }
                if (bb.term.targetFalse < blockReferenced.size()) {
                    blockReferenced[bb.term.targetFalse] = true;
                }
            }
        }

        for (const auto& bb : fn.blocks) {
            if (blockReferenced[bb.id]) {
                out << "_bb_" << bb.id << ":;\n";
            }
            for (const auto& inst : bb.insts) {
                emitLineDirective(out, inst.loc.line, escapedFile);
                switch (inst.op) {
                case LirOp::ConstInt:
                    if (inst.immInt == std::numeric_limits<int32_t>::min()) {
                        out << "    _l" << inst.dst << " = INT32_MIN;\n";
                    } else {
                        out << "    _l" << inst.dst << " = " << inst.immInt << ";\n";
                    }
                    break;
                case LirOp::ConstBool:
                    out << "    _l" << inst.dst << " = " << (inst.immBool ? "1" : "0") << ";\n";
                    break;
                case LirOp::Copy:
                    out << "    _l" << inst.dst << " = _l" << inst.lhs << ";\n";
                    break;
                case LirOp::LoadGlobal:
                    out << "    _l" << inst.dst << " = _g->g_" << inst.targetId << ";\n";
                    break;
                case LirOp::StoreGlobal:
                    out << "    _g->g_" << inst.targetId << " = _l" << inst.lhs << ";\n";
                    break;
                case LirOp::NegI32:
                    out << "    _l" << inst.dst << " = (int32_t)(0u - (uint32_t)_l" << inst.lhs << ");\n";
                    break;
                case LirOp::NotBool:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " == 0);\n";
                    break;
                case LirOp::AddI32:
                    out << "    _l" << inst.dst << " = (int32_t)((uint32_t)_l" << inst.lhs << " + (uint32_t)_l" << inst.rhs << ");\n";
                    break;
                case LirOp::SubI32:
                    out << "    _l" << inst.dst << " = (int32_t)((uint32_t)_l" << inst.lhs << " - (uint32_t)_l" << inst.rhs << ");\n";
                    break;
                case LirOp::MulI32:
                    out << "    _l" << inst.dst << " = (int32_t)((uint32_t)_l" << inst.lhs << " * (uint32_t)_l" << inst.rhs << ");\n";
                    break;
                case LirOp::DivI32:
                    out << "    _frame.line = " << static_cast<int32_t>(inst.loc.line > 0 ? inst.loc.line : fn.declLine) << ";\n";
                    out << "    _l" << inst.dst << " = ykrt_c_div_i32(_sp, _l" << inst.lhs << ", _l" << inst.rhs << ");\n";
                    break;
                case LirOp::RemI32:
                    out << "    _frame.line = " << static_cast<int32_t>(inst.loc.line > 0 ? inst.loc.line : fn.declLine) << ";\n";
                    out << "    _l" << inst.dst << " = ykrt_c_rem_i32(_sp, _l" << inst.lhs << ", _l" << inst.rhs << ");\n";
                    break;
                case LirOp::EqI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " == _l" << inst.rhs << ");\n";
                    break;
                case LirOp::NeI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " != _l" << inst.rhs << ");\n";
                    break;
                case LirOp::LtI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " < _l" << inst.rhs << ");\n";
                    break;
                case LirOp::LeI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " <= _l" << inst.rhs << ");\n";
                    break;
                case LirOp::GtI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " > _l" << inst.rhs << ");\n";
                    break;
                case LirOp::GeI32:
                    out << "    _l" << inst.dst << " = (uint8_t)(_l" << inst.lhs << " >= _l" << inst.rhs << ");\n";
                    break;
                case LirOp::EqBool:
                    out << "    _l" << inst.dst << " = (uint8_t)((_l" << inst.lhs << " != 0) == (_l" << inst.rhs << " != 0));\n";
                    break;
                case LirOp::NeBool:
                    out << "    _l" << inst.dst << " = (uint8_t)((_l" << inst.lhs << " != 0) != (_l" << inst.rhs << " != 0));\n";
                    break;
                case LirOp::Call:
                    out << "    _frame.line = " << static_cast<int32_t>(inst.loc.line > 0 ? inst.loc.line : fn.declLine) << ";\n";
                    out << "    ";
                    if (inst.dst != INVALID_LIR_ID) {
                        out << "_l" << inst.dst << " = ";
                    }
                    out << funcSymbols[inst.targetId] << "(_sp";
                    for (uint32_t argLocal : inst.args) {
                        out << ", _l" << argLocal;
                    }
                    out << ");\n";
                    break;
                case LirOp::BuiltinPrintlnInt:
                    out << "    _frame.line = " << static_cast<int32_t>(inst.loc.line > 0 ? inst.loc.line : fn.declLine) << ";\n";
                    out << "    yk_println_int(_l" << inst.lhs << ");\n";
                    break;
                }
            }

            emitLineDirective(out, bb.term.loc.line, escapedFile);
            switch (bb.term.kind) {
            case LirTerm::Kind::Jump:
                out << "    goto _bb_" << bb.term.targetTrue << ";\n";
                break;
            case LirTerm::Kind::Branch:
                out << "    if (_l" << bb.term.valueLocal << " != 0) { goto _bb_" << bb.term.targetTrue << "; } else { goto _bb_" << bb.term.targetFalse << "; }\n";
                break;
            case LirTerm::Kind::Return:
                out << "    yk_frame_pop(_sp, &_frame);\n";
                if (bb.term.hasReturnValue && !isVoidRet) {
                    out << "    return _l" << bb.term.valueLocal << ";\n";
                } else if (!isVoidRet) {
                    out << "    return 0;\n";
                } else {
                    out << "    return;\n";
                }
                break;
            case LirTerm::Kind::Unreachable:
                out << "    yk_frame_pop(_sp, &_frame);\n";
                if (!isVoidRet) {
                    out << "    return 0;\n";
                } else {
                    out << "    return;\n";
                }
                break;
            }
        }

        out << "}\n\n";
    }

    // 初始化包装
    if (mod.initFuncIndex >= 0) {
        out << "static void _yk_mod_init(YkSpace* _sp, void* _globals) {\n";
        out << "    (void)_globals;\n";
        out << "    " << funcSymbols[static_cast<size_t>(mod.initFuncIndex)] << "(_sp);\n";
        out << "}\n\n";
    }

    // 入口包装（当前导出 main）
    bool hasMain = (mod.mainFuncIndex >= 0);
    if (hasMain) {
        const auto& mainFn = mod.functions[static_cast<size_t>(mod.mainFuncIndex)];
        bool mainReturnsInt = (mod.types.get(mainFn.returnType).kind == TypeKind::Int);
        out << "static void _yk_wrap_main(YkSpace* _sp, void* _args, void* _ret) {\n";
        out << "    (void)_args;\n";
        if (mainReturnsInt) {
            out << "    int32_t _r = " << funcSymbols[static_cast<size_t>(mod.mainFuncIndex)] << "(_sp);\n";
            out << "    if (_ret != NULL) { *(int32_t*)_ret = _r; }\n";
        } else {
            out << "    (void)_ret;\n";
            out << "    " << funcSymbols[static_cast<size_t>(mod.mainFuncIndex)] << "(_sp);\n";
        }
        out << "}\n\n";

        out << "static const YkExportFuncDesc _yk_exports[] = {\n";
        out << "    { \"main\", _yk_wrap_main, " << (mainReturnsInt ? "YK_VAL_INT" : "YK_VAL_UNIT") << ", 0u }\n";
        out << "};\n\n";
    }

    // 模块描述符
    out << "const YkModuleDesc " << result.moduleSymbol << " = {\n";
    out << "    YK_RUNTIME_ABI_VERSION,\n";
    out << "    \"" << escapeCString(mod.moduleName) << "\",\n";
    out << "    " << (!mod.globals.empty() ? "&_yk_mod_slot" : "NULL") << ",\n";
    out << "    " << (!mod.globals.empty() ? ("sizeof(YkGlobals_" + mod.moduleName + ")") : "0u") << ",\n";
    out << "    " << (!mod.globals.empty() ? ("_Alignof(YkGlobals_" + mod.moduleName + ")") : "0u") << ",\n";
    out << "    " << (mod.initFuncIndex >= 0 ? "_yk_mod_init" : "NULL") << ",\n";
    out << "    " << (hasMain ? "1u" : "0u") << ",\n";
    out << "    " << (hasMain ? "_yk_exports" : "NULL") << "\n";
    out << "};\n";

    result.cSource = out.str();
    return result;
}

} // namespace yk
