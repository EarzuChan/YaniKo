#include "backend/bytecode_emitter.hpp"
#include "vm/ykb_format.h"
#include "yaniko/detail/type_id.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace yk {

namespace {

void writeU8(std::vector<uint8_t>& out, uint8_t v) {
    out.push_back(v);
}

void writeU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
}

void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
}

void writeI32(std::vector<uint8_t>& out, int32_t v) {
    writeU32(out, static_cast<uint32_t>(v));
}

void writeU64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> static_cast<unsigned>(i * 8)) & 0xFFu));
    }
}

void writeString(std::vector<uint8_t>& out, const std::string& s) {
    writeU32(out, static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

YkTypeKind toRuntimeTypeKind(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Boolean:
        return YK_TYPE_BOOL;
    case TypeKind::I8:
        return YK_TYPE_I8;
    case TypeKind::I16:
        return YK_TYPE_I16;
    case TypeKind::I32:
        return YK_TYPE_I32;
    case TypeKind::I64:
    case TypeKind::NInt:
        return YK_TYPE_I64;
    case TypeKind::U8:
        return YK_TYPE_U8;
    case TypeKind::U16:
        return YK_TYPE_U16;
    case TypeKind::U32:
        return YK_TYPE_U32;
    case TypeKind::U64:
    case TypeKind::NUInt:
        return YK_TYPE_U64;
    case TypeKind::F32:
        return YK_TYPE_F32;
    case TypeKind::F64:
        return YK_TYPE_F64;
    case TypeKind::Char:
        return YK_TYPE_CHAR;
    case TypeKind::String:
        return YK_TYPE_STRING;
    case TypeKind::AnyRef:
        return YK_TYPE_ANYREF;
    case TypeKind::NativeHandle:
        return YK_TYPE_NATIVE_WRAPPER;
    case TypeKind::Interface:
        return YK_TYPE_INTERFACE;
    case TypeKind::Class:
        return types.get(id).isBuiltinArray ? YK_TYPE_RAW_ARRAY : YK_TYPE_CLASS;
    case TypeKind::Struct:
    case TypeKind::TypeWitness:
        return YK_TYPE_STRUCT;
    case TypeKind::InlineArray:
        return YK_TYPE_ARRAY;
    case TypeKind::Range:
        return YK_TYPE_RANGE;
    case TypeKind::Enum:
        return types.get(id).isPayloadEnum ? YK_TYPE_ENUM : YK_TYPE_ENUM_TAG;
    case TypeKind::Nullable:
        return types.get(id).isNullableValue ? YK_TYPE_NULLABLE_VALUE : toRuntimeTypeKind(types, types.get(id).elemType);
    case TypeKind::NullableNothing:
        return YK_TYPE_U8;
    case TypeKind::Function:
        return YK_TYPE_CLOSURE;
    case TypeKind::RawArray:
        return YK_TYPE_RAW_ARRAY;
    default:
        return YK_TYPE_UNIT;
    }
}

uint8_t toSubType(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Boolean:
        return YK_STY_BOOL;
    case TypeKind::I8:
        return YK_STY_I8;
    case TypeKind::I16:
        return YK_STY_I16;
    case TypeKind::I32:
        return YK_STY_I32;
    case TypeKind::I64:
    case TypeKind::NInt:
        return YK_STY_I64;
    case TypeKind::U8:
        return YK_STY_U8;
    case TypeKind::U16:
        return YK_STY_U16;
    case TypeKind::U32:
        return YK_STY_U32;
    case TypeKind::U64:
    case TypeKind::NUInt:
        return YK_STY_U64;
    case TypeKind::F32:
        return YK_STY_F32;
    case TypeKind::F64:
        return YK_STY_F64;
    case TypeKind::Char:
        return YK_STY_CHAR;
    case TypeKind::String:
        return YK_STY_STR;
    case TypeKind::AnyRef:
    case TypeKind::NativeHandle:
    case TypeKind::Interface:
    case TypeKind::Class:
        return YK_STY_REF;
    case TypeKind::Struct:
    case TypeKind::InlineArray:
    case TypeKind::Range:
    case TypeKind::TypeWitness:
        return YK_STY_AGG;
    case TypeKind::Enum:
        return static_cast<uint8_t>(types.get(id).isPayloadEnum ? YK_STY_AGG : YK_STY_I32);
    case TypeKind::Nullable:
        return static_cast<uint8_t>(types.get(id).isNullableValue ? YK_STY_AGG : YK_STY_REF);
    case TypeKind::NullableNothing:
        return YK_STY_U8;
    case TypeKind::Function:
    case TypeKind::RawArray:
        return YK_STY_REF;
    default:
        return YK_STY_UNIT;
    }
}

struct JumpPatch {
    uint32_t insnIndex = 0;
    uint32_t targetBlock = 0;
    uint8_t op = YK_OP_JMP;
    uint16_t regA = 0;
};

struct LineEntry {
    uint32_t pc = 0;
    uint32_t line = 1;
};

struct ConstPoolEntry {
    uint8_t kind = 0; // 0=u64, 1=str
    uint64_t u64Val = 0;
    std::string strVal;
};

} // namespace

std::vector<uint8_t> emitBytecode(const LirModule& mod, DiagnosticEngine& diag) {
    std::vector<uint8_t> out;

    const auto& allTypes = mod.types.allTypes();
    if (allTypes.size() > 65536u) {
        diag.error(mod.sourceFile, SourceLoc{1, 1, 0, 0}, "bytecode type table size exceeds 65535 limit");
        return {};
    }
    if (mod.functions.size() > 65536u) {
        diag.error(mod.sourceFile, SourceLoc{1, 1, 0, 0}, "bytecode function count exceeds 65535 limit");
        return {};
    }

    // 收集常量池与文件表
    std::vector<ConstPoolEntry> constPool;
    std::unordered_map<uint64_t, uint32_t> u64ConstMap;
    std::unordered_map<std::string, uint32_t> strConstMap;

    auto internU64 = [&](uint64_t bits) -> uint32_t {
        auto it = u64ConstMap.find(bits);
        if (it != u64ConstMap.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(constPool.size());
        constPool.push_back(ConstPoolEntry{0u, bits, ""});
        u64ConstMap.emplace(bits, id);
        return id;
    };

    auto internStr = [&](const std::string& s) -> uint32_t {
        auto it = strConstMap.find(s);
        if (it != strConstMap.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(constPool.size());
        constPool.push_back(ConstPoolEntry{1u, 0ULL, s});
        strConstMap.emplace(s, id);
        return id;
    };

    // 诊断标签（常量种类 2）：只供运行时错误信息使用，VM 装载时不物化为堆字符串
    std::unordered_map<std::string, uint32_t> labelConstMap;
    auto internLabel = [&](const std::string& s) -> uint32_t {
        auto it = labelConstMap.find(s);
        if (it != labelConstMap.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(constPool.size());
        constPool.push_back(ConstPoolEntry{2u, 0ULL, s});
        labelConstMap.emplace(s, id);
        return id;
    };

    std::vector<std::string> files;
    std::unordered_map<std::string, uint32_t> fileMap;
    auto internFile = [&](const std::string& f) -> uint32_t {
        const std::string& useF = f.empty() ? mod.sourceFile : f;
        auto it = fileMap.find(useF);
        if (it != fileMap.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(files.size());
        files.push_back(useF);
        fileMap.emplace(useF, id);
        return id;
    };
    internFile(mod.sourceFile);

    // 预生成每函数指令与常量池项
    struct EmittedFunc {
        std::string name;
        std::string closureTypeSig;
        uint32_t fileIndex = 0;
        uint32_t retTypeIdx = 0;
        uint8_t firstParamMutRef = 0;
        uint8_t isNative = 0;
        uint32_t nativeIndex = 0;
        uint8_t isExternal = 0;
        uint32_t externalIndex = 0;
        std::vector<uint8_t> externalParamModes;
        uint16_t paramCount = 0;
        uint16_t regCount = 0;
        std::vector<uint32_t> localTypeIndices;
        std::vector<uint64_t> insns;
        std::vector<LineEntry> lines;
        std::vector<uint32_t> coroBlockPcs;
    };

    std::vector<HostNativeReq> nativeReqs = mod.nativeRequirements;
    std::unordered_map<std::string, uint32_t> nativeMap;
    for (size_t ni = 0; ni < nativeReqs.size(); ++ni) {
        nativeMap.emplace(nativeReqs[ni].name, static_cast<uint32_t>(ni));
    }
    auto internNative = [&](const LirFunction& lfn) -> uint32_t {
        auto it = nativeMap.find(lfn.nativeName);
        if (it != nativeMap.end()) {
            return it->second;
        }
        uint32_t idx = static_cast<uint32_t>(nativeReqs.size());
        HostNativeReq fallbackReq;
        fallbackReq.name = lfn.nativeName;
        fallbackReq.isVal = false;
        for (TypeId pt : lfn.paramTypes) {
            fallbackReq.paramTypeSigs.push_back(mod.types.hostTypeSigOf(pt));
        }
        fallbackReq.retTypeSig = mod.types.hostTypeSigOf(lfn.returnType);
        nativeReqs.push_back(std::move(fallbackReq));
        nativeMap.emplace(lfn.nativeName, idx);
        return idx;
    };

    struct ExternalImportEntry {
        std::string dll;
        std::string symbol;
    };
    std::vector<ExternalImportEntry> externalImports;
    std::unordered_map<std::string, uint32_t> externalMap;
    auto internExternal = [&](const std::string& dll, const std::string& sym) -> uint32_t {
        std::string key = dll + '\0' + sym;
        auto it = externalMap.find(key);
        if (it != externalMap.end()) {
            return it->second;
        }
        uint32_t idx = static_cast<uint32_t>(externalImports.size());
        externalImports.push_back(ExternalImportEntry{dll, sym});
        externalMap.emplace(std::move(key), idx);
        return idx;
    };

    std::vector<ComputedCallbackSig> callbackSigs;
    std::unordered_map<TypeId, uint32_t> callbackSigByType;
    auto internCallbackSig = [&](TypeId fnTypeId) -> uint32_t {
        auto it = callbackSigByType.find(fnTypeId);
        if (it != callbackSigByType.end()) {
            return it->second;
        }
        uint32_t idx = static_cast<uint32_t>(callbackSigs.size());
        callbackSigs.push_back(computeCallbackSigDesc(mod.types, fnTypeId));
        callbackSigByType.emplace(fnTypeId, idx);
        return idx;
    };

    std::vector<EmittedFunc> emittedFuncs;
    emittedFuncs.reserve(mod.functions.size());

    struct CallSigEntry {
        uint32_t retTypeIdx = 0;
        std::vector<uint32_t> paramTypeIndices;
        bool isSuspend = false;
    };
    std::vector<CallSigEntry> callSigs;
    std::unordered_map<std::string, uint32_t> callSigMap;
    auto internCallSig = [&](uint32_t retTypeIdx, const std::vector<uint32_t>& paramTypes, bool isSuspend) -> uint32_t {
        std::string key = std::to_string(retTypeIdx) + (isSuspend ? "S(" : "(");
        for (size_t i = 0; i < paramTypes.size(); ++i) {
            if (i > 0) {
                key += ",";
            }
            key += std::to_string(paramTypes[i]);
        }
        key += ")";
        auto it = callSigMap.find(key);
        if (it != callSigMap.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(callSigs.size());
        callSigs.push_back(CallSigEntry{retTypeIdx, paramTypes, isSuspend});
        callSigMap.emplace(std::move(key), id);
        return id;
    };

    for (const auto& fn : mod.functions) {
        const std::string& fnFile = fn.sourceFile.empty() ? mod.sourceFile : fn.sourceFile;
        auto failLimit = [&](const SourceLoc& loc, const std::string& msg) -> std::vector<uint8_t> {
            diag.error(fnFile, loc, msg);
            return {};
        };
        auto checkU16Val = [&](uint32_t v, const char* what, const SourceLoc& loc) -> bool {
            if (v > 65535u) {
                diag.error(fnFile, loc, std::string(what) + " exceeds 65535 limit");
                return false;
            }
            return true;
        };
        auto checkRegId = [&](uint32_t r, const SourceLoc& loc) -> bool {
            if (r == INVALID_LIR_ID || r > 65535u) {
                diag.error(fnFile, loc, "bytecode register index exceeds 65535 limit");
                return false;
            }
            return true;
        };

        EmittedFunc ef;
        ef.name = fn.name;
        ef.closureTypeSig = fn.closureTypeSig;
        ef.fileIndex = internFile(fn.sourceFile);
        ef.retTypeIdx = mod.types.isValid(fn.returnType) ? fn.returnType : 0u;
        ef.firstParamMutRef = fn.firstParamIsMutatingRef ? 1u : 0u;
        ef.isNative = (fn.isNative && !fn.isImported) ? 1u : 0u;
        ef.nativeIndex = (fn.isNative && !fn.isImported) ? internNative(fn) : 0u;
        ef.isExternal = (fn.isExternal && !fn.isImported) ? 1u : 0u;
        ef.externalIndex = (fn.isExternal && !fn.isImported) ? internExternal(fn.externalDll, fn.externalSymbol) : 0u;
        if (fn.isExternal && !fn.isImported) {
            ef.externalParamModes.reserve(fn.paramTypes.size());
            for (size_t pi = 0; pi < fn.paramTypes.size(); ++pi) {
                ExternalParamMode pm = (pi < fn.externalParamModes.size()) ? fn.externalParamModes[pi] : ExternalParamMode::Value;
                ef.externalParamModes.push_back(static_cast<uint8_t>(pm));
            }
        }
        if (!checkU16Val(static_cast<uint32_t>(fn.paramTypes.size()), "bytecode parameter count", SourceLoc{fn.declLine, 1, 0, 0})) {
            return {};
        }
        ef.paramCount = static_cast<uint16_t>(fn.paramTypes.size());

        if (fn.isNative || fn.isExternal || fn.isImported) {
            ef.regCount = ef.paramCount;
            for (TypeId pt : fn.paramTypes) {
                ef.localTypeIndices.push_back(mod.types.isValid(pt) ? pt : 0u);
            }
            emittedFuncs.push_back(std::move(ef));
            continue;
        }

        uint32_t maxCallArgs = 0;
        bool usesDecodeNext = false;
        bool usesVCall = false;
        for (const auto& bb : fn.blocks) {
            for (const auto& inst : bb.insts) {
                if (inst.op == LirOp::Call || inst.op == LirOp::CallImport || inst.op == LirOp::VCall) {
                    maxCallArgs = std::max(maxCallArgs, static_cast<uint32_t>(inst.args.size()));
                    if (inst.op == LirOp::VCall) {
                        usesVCall = true;
                    }
                } else if (inst.op == LirOp::CallClosure) {
                    maxCallArgs = std::max(maxCallArgs, static_cast<uint32_t>(inst.args.size() + 1u));
                } else if (inst.op == LirOp::StrDecodeNext) {
                    usesDecodeNext = true;
                }
            }
        }
        if (usesDecodeNext && maxCallArgs < 2u) {
            maxCallArgs = 2u;
        }
        uint32_t argWindowBaseU32 = static_cast<uint32_t>(fn.locals.size());
        uint32_t regCountU32 = argWindowBaseU32 + maxCallArgs + (usesVCall ? 2u : 0u);
        if (regCountU32 > 65535u) {
            return failLimit(SourceLoc{fn.declLine, 1, 0, 0}, "bytecode register count exceeds 65535 limit");
        }
        uint16_t argWindowBase = static_cast<uint16_t>(argWindowBaseU32);
        uint16_t regCount = static_cast<uint16_t>(regCountU32);

        ef.localTypeIndices.reserve(regCount);
        for (const auto& l : fn.locals) {
            ef.localTypeIndices.push_back(mod.types.isValid(l.type) ? l.type : 0u);
        }
        while (ef.localTypeIndices.size() < regCount) {
            ef.localTypeIndices.push_back(0u);
        }

        std::vector<uint32_t> blockStartPc(fn.blocks.size(), 0);
        std::vector<JumpPatch> patches;

        auto emitWithLine = [&](uint64_t insn, uint32_t line) {
            uint32_t pc = static_cast<uint32_t>(ef.insns.size());
            uint32_t useLine = line > 0 ? line : fn.declLine;
            if (ef.lines.empty() || ef.lines.back().line != useLine) {
                ef.lines.push_back(LineEntry{pc, useLine});
            }
            ef.insns.push_back(insn);
        };

        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            const auto& bb = fn.blocks[bi];
            blockStartPc[bi] = static_cast<uint32_t>(ef.insns.size());

            for (const auto& inst : bb.insts) {
                uint32_t line = inst.loc.line;
                const bool suspends = bb.term.kind == LirTerm::Kind::Suspend && &inst == &bb.insts.back();
                uint8_t sub = toSubType(mod.types, inst.type);
                if (inst.dst != INVALID_LIR_ID && !checkRegId(inst.dst, inst.loc)) {
                    return {};
                }
                if (inst.lhs != INVALID_LIR_ID && !checkRegId(inst.lhs, inst.loc)) {
                    return {};
                }
                if (inst.rhs != INVALID_LIR_ID && !checkRegId(inst.rhs, inst.loc)) {
                    return {};
                }
                switch (inst.op) {
                case LirOp::CoroYield:
                case LirOp::CoroWait:
                    // 原语与块尾检查点融合为一条指令
                    break;
                case LirOp::ConstInt:
                    if (sub == YK_STY_I64 || sub == YK_STY_U64) {
                        uint32_t cidx = internU64(inst.immU64);
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, static_cast<uint16_t>(inst.dst), cidx), line);
                    } else {
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, sub, static_cast<uint16_t>(inst.dst), static_cast<uint32_t>(inst.immU64)), line);
                    }
                    break;
                case LirOp::ConstFloat:
                    if (sub == YK_STY_F32) {
                        float fv = static_cast<float>(inst.immF64);
                        uint32_t bits = 0;
                        std::memcpy(&bits, &fv, 4u);
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, YK_STY_F32, static_cast<uint16_t>(inst.dst), bits), line);
                    } else {
                        uint64_t bits = 0;
                        std::memcpy(&bits, &inst.immF64, 8u);
                        uint32_t cidx = internU64(bits);
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, static_cast<uint16_t>(inst.dst), cidx), line);
                    }
                    break;
                case LirOp::ConstBool:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, YK_STY_BOOL, static_cast<uint16_t>(inst.dst), inst.immBool ? 1u : 0u), line);
                    break;
                case LirOp::ConstChar:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, YK_STY_CHAR, static_cast<uint16_t>(inst.dst), inst.immChar), line);
                    break;
                case LirOp::ConstString: {
                    uint32_t cidx = internStr(inst.immStr);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 1u, static_cast<uint16_t>(inst.dst), cidx), line);
                    break;
                }
                case LirOp::ZeroInit:
                    if (sub == YK_STY_AGG) {
                        emitWithLine(yk_encode_insn_aimm(YK_OP_ZERO_AGG, 0u, static_cast<uint16_t>(inst.dst), inst.type), line);
                    } else if (sub == YK_STY_STR) {
                        uint32_t cidx = internStr("");
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 1u, static_cast<uint16_t>(inst.dst), cidx), line);
                    } else if (sub == YK_STY_I64 || sub == YK_STY_U64 || sub == YK_STY_F64) {
                        uint32_t cidx = internU64(0ULL);
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, static_cast<uint16_t>(inst.dst), cidx), line);
                    } else {
                        emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, sub, static_cast<uint16_t>(inst.dst), 0u), line);
                    }
                    break;
                case LirOp::Copy:
                    if (sub == YK_STY_AGG) {
                        emitWithLine(yk_encode_insn_abc(YK_OP_MOV, YK_STY_AGG, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.type)), line);
                    } else {
                        emitWithLine(yk_encode_insn_abc(YK_OP_MOV, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    }
                    break;
                case LirOp::LoadGlobal:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_LOAD_GLOBAL, sub, static_cast<uint16_t>(inst.dst), inst.targetId), line);
                    break;
                case LirOp::StoreGlobal:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_STORE_GLOBAL, static_cast<uint8_t>(sub | (inst.immBool ? 0x80u : 0u)), static_cast<uint16_t>(inst.lhs), inst.targetId), line);
                    break;
                case LirOp::GlobalBeginInit:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_GLOBAL_BEGIN_INIT, 0u, 0u, inst.targetId), line);
                    break;
                case LirOp::GlobalFinishInit:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_GLOBAL_FINISH_INIT, 0u, 0u, inst.targetId), line);
                    break;
                case LirOp::GlobalIsReady:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_GLOBAL_IS_READY, YK_STY_BOOL, static_cast<uint16_t>(inst.dst), inst.targetId), line);
                    break;
                case LirOp::ObjGuard:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_OBJ_GUARD, inst.immSubKind, static_cast<uint16_t>(inst.lhs), inst.immStr.empty() ? YK_OBJ_GUARD_NO_LABEL : internLabel(inst.immStr)), line);
                    break;
                case LirOp::CtorEnter:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CTOR_ENTER, 0u, static_cast<uint16_t>(inst.lhs), 0u, 0u), line);
                    break;
                case LirOp::CtorLeave:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CTOR_LEAVE, 0u, 0u, 0u, 0u), line);
                    break;
                case LirOp::Neg:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NEG, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::Not:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NOT, YK_STY_BOOL, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::Inv:
                    emitWithLine(yk_encode_insn_abc(YK_OP_INV, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::Add:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ADD, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Sub:
                    emitWithLine(yk_encode_insn_abc(YK_OP_SUB, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Mul:
                    emitWithLine(yk_encode_insn_abc(YK_OP_MUL, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Div:
                    emitWithLine(yk_encode_insn_abc(YK_OP_DIV, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Rem:
                    emitWithLine(yk_encode_insn_abc(YK_OP_REM, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::BitAnd:
                    emitWithLine(yk_encode_insn_abc(YK_OP_BAND, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::BitOr:
                    emitWithLine(yk_encode_insn_abc(YK_OP_BOR, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::BitXor:
                    emitWithLine(yk_encode_insn_abc(YK_OP_BXOR, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Shl:
                    emitWithLine(yk_encode_insn_abc(YK_OP_SHL, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Shr:
                    emitWithLine(yk_encode_insn_abc(YK_OP_SHR, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Ushr:
                    emitWithLine(yk_encode_insn_abc(YK_OP_USHR, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Eq:
                    emitWithLine(yk_encode_insn_abc(YK_OP_EQ, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Ne:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NE, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Lt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_LT, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Le:
                    emitWithLine(yk_encode_insn_abc(YK_OP_LE, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Gt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_GT, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Ge:
                    emitWithLine(yk_encode_insn_abc(YK_OP_GE, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::NumCast:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NUM_CAST, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(sub)), line);
                    break;
                case LirOp::CharFromInt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CHAR_FROM_INT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::CharCode:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CHAR_CODE, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::FloatToBits: {
                    uint8_t fsty = (inst.type == mod.types.intType()) ? static_cast<uint8_t>(YK_STY_F32) : static_cast<uint8_t>(YK_STY_F64);
                    emitWithLine(yk_encode_insn_abc(YK_OP_FLOAT_TO_BITS, fsty, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                }
                case LirOp::FloatFromBits: {
                    uint8_t fsty = (inst.type == mod.types.floatType()) ? static_cast<uint8_t>(YK_STY_F32) : static_cast<uint8_t>(YK_STY_F64);
                    emitWithLine(yk_encode_insn_abc(YK_OP_FLOAT_FROM_BITS, fsty, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                }
                case LirOp::CharAddInt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CHAR_ADD_INT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::CharSubInt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CHAR_SUB_INT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::CharSubChar:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CHAR_SUB_CHAR, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::StrLen:
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_LEN, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::StrConcat:
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_CONCAT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::StrEq:
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_EQ, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::StrHash:
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_HASH, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::StrTrimIndent:
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_TRIM_INDENT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::Panic:
                    emitWithLine(yk_encode_insn_abc(YK_OP_PANIC_STR, 0u, static_cast<uint16_t>(inst.lhs), 0u, 0u), line);
                    break;
                case LirOp::StrDecodeNext:
                    if (!checkRegId(inst.targetId, inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_MOV, YK_STY_I32, argWindowBase, static_cast<uint16_t>(inst.rhs), 0u), line);
                    emitWithLine(yk_encode_insn_abc(YK_OP_STR_DECODE_NEXT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), argWindowBase), line);
                    emitWithLine(yk_encode_insn_abc(YK_OP_MOV, YK_STY_I32, static_cast<uint16_t>(inst.rhs), argWindowBase, 0u), line);
                    emitWithLine(yk_encode_insn_abc(YK_OP_MOV, YK_STY_CHAR, static_cast<uint16_t>(inst.targetId), static_cast<uint16_t>(argWindowBase + 1u), 0u), line);
                    break;
                case LirOp::FmtScalar: {
                    uint8_t fsub = toSubType(mod.types, inst.srcType);
                    uint16_t srcReg = (fsub == YK_STY_UNIT) ? 0u : static_cast<uint16_t>(inst.lhs);
                    emitWithLine(yk_encode_insn_abc(YK_OP_FMT_SCALAR, fsub, static_cast<uint16_t>(inst.dst), srcReg, 0u), line);
                    break;
                }
                case LirOp::HashScalar:
                    emitWithLine(yk_encode_insn_abc(YK_OP_HASH_SCALAR, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::FieldGet:
                    if (!checkU16Val(inst.targetId, "bytecode field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_FIELD_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::FieldSet:
                    if (!checkU16Val(inst.targetId, "bytecode field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_FIELD_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::ClassAlloc:
                    if (inst.lhs != INVALID_LIR_ID) {
                        const TypeId type = mod.types.canonicalOf(inst.type);
                        if (!checkU16Val(type, "bytecode allocation type index", inst.loc))
                            return {};
                        emitWithLine(yk_encode_insn_abc(YK_OP_CLASS_ALLOC_CONTEXT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(type), static_cast<uint16_t>(inst.lhs)), line);
                        break;
                    }
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CLASS_ALLOC, 0u, static_cast<uint16_t>(inst.dst), mod.types.canonicalOf(inst.type)), line);
                    break;
                case LirOp::ClassFieldGet:
                    if (!checkU16Val(inst.targetId, "bytecode field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CLASS_FIELD_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::ClassFieldSet:
                    if (!checkU16Val(inst.targetId, "bytecode field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CLASS_FIELD_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::GetSingleton:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_GET_SINGLETON, 0u, static_cast<uint16_t>(inst.dst), inst.targetId), line);
                    break;
                case LirOp::RefEq:
                    emitWithLine(yk_encode_insn_abc(YK_OP_REF_EQ, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RefNe:
                    emitWithLine(yk_encode_insn_abc(YK_OP_REF_NE, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::DefaultToString:
                    emitWithLine(yk_encode_insn_abc(YK_OP_DEFAULT_TO_STR, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::ObjIdentityHash:
                    emitWithLine(yk_encode_insn_abc(YK_OP_OBJ_ID_HASH, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::AnyToString:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ANY_TO_STR, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::AnyHash:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ANY_HASH, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::AnyEq:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ANY_EQ, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::VCall: {
                    if (inst.args.size() > 255u) {
                        return failLimit(inst.loc, "bytecode virtual call argument count exceeds 255 limit");
                    }
                    std::vector<uint32_t> argTypes;
                    argTypes.reserve(inst.args.size());
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (!checkRegId(inst.args[ai], inst.loc)) {
                            return {};
                        }
                        uint16_t dstReg = static_cast<uint16_t>(argWindowBase + ai);
                        uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                        TypeId pt = fn.locals[srcReg].type;
                        argTypes.push_back(mod.types.isValid(pt) ? pt : 0u);
                        if (mod.types.isAggregate(pt)) {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV_PTR, 0u, dstReg, srcReg, 0u), line);
                        } else {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, dstReg, srcReg, 0u), line);
                        }
                    }
                    uint16_t ifaceReg = static_cast<uint16_t>(argWindowBase + inst.args.size());
                    uint16_t slotReg = static_cast<uint16_t>(argWindowBase + inst.args.size() + 1u);
                    uint32_t cidx = internU64(inst.immU64);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, ifaceReg, cidx), line);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_IMM32, 0u, slotReg, inst.targetId), line);
                    TypeId retTypeId = (inst.dst != INVALID_LIR_ID && mod.types.isValid(inst.type)) ? inst.type : mod.types.unitType();
                    uint32_t sigIdx = internCallSig(mod.types.isValid(retTypeId) ? retTypeId : 0u, argTypes, suspends);
                    if (!checkU16Val(sigIdx, "bytecode call signature index", inst.loc)) {
                        return {};
                    }
                    uint16_t dstReg = (inst.dst != INVALID_LIR_ID) ? static_cast<uint16_t>(inst.dst) : argWindowBase;
                    if (regCount <= dstReg) {
                        uint32_t newRegCount = static_cast<uint32_t>(dstReg) + 1u;
                        if (newRegCount > 65535u) {
                            return failLimit(inst.loc, "bytecode register count exceeds 65535 limit");
                        }
                        regCount = static_cast<uint16_t>(newRegCount);
                        while (ef.localTypeIndices.size() < regCount) {
                            ef.localTypeIndices.push_back(0u);
                        }
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_VCALL, static_cast<uint8_t>(inst.args.size()), dstReg, argWindowBase, static_cast<uint16_t>(sigIdx)), line);
                    break;
                }
                case LirOp::BoundsCheck:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_BOUNDS_CHECK, 0u, static_cast<uint16_t>(inst.lhs), static_cast<uint32_t>(inst.immU64)), line);
                    break;
                case LirOp::ArrayGet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ARRAY_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::ArraySet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ARRAY_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.args[0])), line);
                    break;
                case LirOp::RawArrayNew:
                    if (!checkU16Val(mod.types.canonicalOf(inst.type), "bytecode type index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_NEW, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(mod.types.canonicalOf(inst.type))), line);
                    if (inst.rhs != INVALID_LIR_ID)
                        emitWithLine(yk_encode_insn_abc(YK_OP_BIND_ARRAY_CONTEXT, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.rhs), 0u), line);
                    break;
                case LirOp::RawArrayLen:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_LEN, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::RawArrayGet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RawArraySet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.args[0])), line);
                    break;
                case LirOp::RawArrayCopy: {
                    uint16_t argBase = argWindowBase;
                    uint32_t neededRegs = static_cast<uint32_t>(argBase) + 5u;
                    if (neededRegs > 65535u) {
                        return failLimit(inst.loc, "bytecode register count exceeds 65535 limit");
                    }
                    if (regCount < neededRegs) {
                        regCount = static_cast<uint16_t>(neededRegs);
                        while (ef.localTypeIndices.size() < regCount) {
                            ef.localTypeIndices.push_back(0u);
                        }
                    }
                    for (size_t ai = 0; ai < 5 && ai < inst.args.size(); ++ai) {
                        emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, static_cast<uint16_t>(argBase + ai), static_cast<uint16_t>(inst.args[ai]), 0u), line);
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_COPY, 0u, argBase, 0u, 0u), line);
                    break;
                }
                case LirOp::RawArrayClear:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RAW_ARRAY_CLEAR, 0u, static_cast<uint16_t>(inst.args[0]), static_cast<uint16_t>(inst.args[1]), static_cast<uint16_t>(inst.args[2])), line);
                    break;
                case LirOp::HeapOffField: {
                    uint32_t canonSty = mod.types.canonicalOf(inst.srcType);
                    if (!checkU16Val(canonSty, "bytecode type index", inst.loc) || !checkU16Val(inst.targetId, "bytecode field index", inst.loc)) {
                        return {};
                    }
                    uint32_t packed = (canonSty << 16u) | static_cast<uint32_t>(inst.targetId);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_HEAP_OFF_FIELD, inst.immSubKind, static_cast<uint16_t>(inst.dst), packed), line);
                    break;
                }
                case LirOp::HeapOffIndex: {
                    uint32_t canonArr = mod.types.canonicalOf(inst.srcType);
                    if (!checkU16Val(canonArr, "bytecode type index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_HEAP_OFF_INDEX, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(canonArr)), line);
                    break;
                }
                case LirOp::HeapOffRawElem:
                    emitWithLine(yk_encode_insn_abc(YK_OP_HEAP_OFF_RAW_ELEM, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::HeapOffGet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_HEAP_OFF_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::HeapOffSet:
                    emitWithLine(yk_encode_insn_abc(YK_OP_HEAP_OFF_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.args[0])), line);
                    break;
                case LirOp::HeapOffZero: {
                    uint32_t canonLeaf = mod.types.canonicalOf(inst.srcType);
                    if (!checkU16Val(canonLeaf, "bytecode type index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_HEAP_OFF_ZERO, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(canonLeaf)), line);
                    break;
                }
                case LirOp::RangeMake:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_MAKE, inst.immSubKind, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RangeSetStep:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_STEP, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RangeContains:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_CONTAINS, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RangeStart:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_FIELD, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::RangeEnd:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_FIELD, 1u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::RangeStepVal:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_FIELD, 2u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::RangeIsDown:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_FIELD, 3u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::RangeIsEmpty:
                    emitWithLine(yk_encode_insn_abc(YK_OP_RANGE_FIELD, 4u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::Call: {
                    if (!checkU16Val(inst.targetId, "bytecode function index", inst.loc)) {
                        return {};
                    }
                    const auto& calleeFn = mod.functions[inst.targetId];
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (!checkRegId(inst.args[ai], inst.loc)) {
                            return {};
                        }
                        uint16_t dstReg = static_cast<uint16_t>(argWindowBase + ai);
                        uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                        if ((ai == 0 && calleeFn.firstParamIsMutatingRef) || (ai < calleeFn.paramTypes.size() && mod.types.isAggregate(calleeFn.paramTypes[ai]))) {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV_PTR, 0u, dstReg, srcReg, 0u), line);
                        } else {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, dstReg, srcReg, 0u), line);
                        }
                    }
                    uint16_t dstReg = (inst.dst != INVALID_LIR_ID) ? static_cast<uint16_t>(inst.dst) : argWindowBase;
                    if (regCount <= dstReg) {
                        uint32_t newRegCount = static_cast<uint32_t>(dstReg) + 1u;
                        if (newRegCount > 65535u) {
                            return failLimit(inst.loc, "bytecode register count exceeds 65535 limit");
                        }
                        regCount = static_cast<uint16_t>(newRegCount);
                        while (ef.localTypeIndices.size() < regCount) {
                            ef.localTypeIndices.push_back(0u);
                        }
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CALL, 0u, dstReg, argWindowBase, static_cast<uint16_t>(inst.targetId)), line);
                    if (calleeFn.isExternal) {
                        for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                            if (ai < calleeFn.externalParamModes.size() && calleeFn.externalParamModes[ai] == ExternalParamMode::MutPtr && ai < calleeFn.paramTypes.size() && !mod.types.isAggregate(calleeFn.paramTypes[ai])) {
                                uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                                uint16_t winReg = static_cast<uint16_t>(argWindowBase + ai);
                                emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, srcReg, winReg, 0u), line);
                            }
                        }
                    }
                    break;
                }
                case LirOp::CallImport: {
                    if (inst.args.size() > 255u) {
                        return failLimit(inst.loc, "bytecode import call argument count exceeds 255 limit");
                    }
                    if (!checkU16Val(inst.targetId, "bytecode import index", inst.loc)) {
                        return {};
                    }
                    const auto& imp = mod.imports[inst.targetId];
                    const auto& calleeFn = mod.functions[imp.funcId];
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (!checkRegId(inst.args[ai], inst.loc)) {
                            return {};
                        }
                        uint16_t argSlot = static_cast<uint16_t>(argWindowBase + static_cast<uint16_t>(ai));
                        TypeId argType = fn.locals[inst.args[ai]].type;
                        if ((ai == 0u && calleeFn.firstParamIsMutatingRef) || mod.types.isAggregate(argType)) {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV_PTR, 0u, argSlot, static_cast<uint16_t>(inst.args[ai]), 0u), line);
                        } else {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, argSlot, static_cast<uint16_t>(inst.args[ai]), 0u), line);
                        }
                    }
                    uint16_t dstReg = (inst.dst != INVALID_LIR_ID) ? static_cast<uint16_t>(inst.dst) : argWindowBase;
                    if (regCount <= dstReg) {
                        uint32_t newRegCount = static_cast<uint32_t>(dstReg) + 1u;
                        if (newRegCount > 65535u) {
                            return failLimit(inst.loc, "bytecode register count exceeds 65535 limit");
                        }
                        regCount = static_cast<uint16_t>(newRegCount);
                        while (ef.localTypeIndices.size() < regCount) {
                            ef.localTypeIndices.push_back(0u);
                        }
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CALL_IMPORT, static_cast<uint8_t>(inst.args.size()), dstReg, argWindowBase, static_cast<uint16_t>(inst.targetId)), line);
                    if (calleeFn.isExternal) {
                        for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                            if (ai < calleeFn.externalParamModes.size() && calleeFn.externalParamModes[ai] == ExternalParamMode::MutPtr && ai < calleeFn.paramTypes.size() && !mod.types.isAggregate(calleeFn.paramTypes[ai])) {
                                uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                                uint16_t winReg = static_cast<uint16_t>(argWindowBase + ai);
                                emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, srcReg, winReg, 0u), line);
                            }
                        }
                    }
                    break;
                }
                case LirOp::IsInstance:
                    emitWithLine(yk_encode_insn_abc(YK_OP_IS_INSTANCE, inst.immBool ? 1u : 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.type)), line);
                    break;
                case LirOp::CastRef:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CAST_REF, inst.immSubKind, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.type)), line);
                    break;
                case LirOp::OwnerContext: {
                    const auto owner = inst.immBool ? 0u : mod.types.canonicalOf(inst.type);
                    if (!checkU16Val(owner, "bytecode context owner", inst.loc) || inst.immU64 > 255u) {
                        diag.error(fnFile, inst.loc, "type parameter index exceeds bytecode limit");
                        return {};
                    }
                    emitWithLine(
                        yk_encode_insn_abc(inst.immBool ? YK_OP_PROJECT_CONTEXT : YK_OP_OWNER_CONTEXT, static_cast<uint8_t>(inst.immU64), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(owner)),
                        line);
                    break;
                }
                case LirOp::ComposeContext: {
                    // 常量前缀是有序的 16 位局部槽号，后续为组合表达式，装载时逐项核验
                    std::string recipe;
                    for (auto arg : inst.args) {
                        if (!checkRegId(arg, inst.loc))
                            return {};
                        recipe.push_back(static_cast<char>(arg & 255u));
                        recipe.push_back(static_cast<char>(arg >> 8u));
                    }
                    const auto cidx = internStr(recipe + inst.immStr);
                    const auto type = mod.types.canonicalOf(mod.types.unwrapNullable(inst.type));
                    if (!checkU16Val(type, "bytecode context type", inst.loc) || !checkU16Val(cidx, "bytecode context constant", inst.loc))
                        return {};
                    if (inst.args.size() > YK_TYPE_MAX_NODES) {
                        diag.error(fnFile, inst.loc, "type composition exceeds 64 arguments");
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_COMPOSE_CONTEXT, static_cast<uint8_t>(inst.args.size()), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(type), static_cast<uint16_t>(cidx)), line);
                    break;
                }
                case LirOp::MakeWitness: {
                    uint32_t cidx = internStr(inst.immStr);
                    if (!checkU16Val(inst.type, "bytecode witness type index", inst.loc) || !checkU16Val(cidx, "bytecode witness name constant index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_MAKE_WITNESS, inst.immBool ? 1u : 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.type), static_cast<uint16_t>(cidx)), line);
                    break;
                }
                case LirOp::DeriveWitnessNullable:
                    emitWithLine(yk_encode_insn_abc(YK_OP_DERIVE_WITNESS_NULLABLE, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::IsInstanceWitness:
                    emitWithLine(yk_encode_insn_abc(YK_OP_IS_INSTANCE_WITNESS, inst.immBool ? 1u : 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::CastRefWitness:
                    emitWithLine(yk_encode_insn_abc(YK_OP_CAST_REF_WITNESS, inst.immSubKind, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::NullableGetHas:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NULLABLE_GET_HAS, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::NullableGetVal:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NULLABLE_GET_VAL, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::NullableSetVal:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NULLABLE_SET_VAL, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::NullableSetNull:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_NULLABLE_SET_NULL, 0u, static_cast<uint16_t>(inst.dst), 0u), line);
                    break;
                case LirOp::EnumGetTag:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ENUM_GET_TAG, 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0u), line);
                    break;
                case LirOp::EnumSetTag:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_ENUM_SET_TAG, inst.immBool ? 1u : 0u, static_cast<uint16_t>(inst.dst), static_cast<uint32_t>(inst.immU64)), line);
                    break;
                case LirOp::EnumFieldGet:
                    if (!checkU16Val(inst.targetId, "bytecode enum field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_FIELD_GET, sub, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::EnumFieldSet:
                    if (!checkU16Val(inst.targetId, "bytecode enum field index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_FIELD_SET, toSubType(mod.types, inst.srcType), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs), static_cast<uint16_t>(inst.targetId)), line);
                    break;
                case LirOp::PanicNullAssert:
                    emitWithLine(yk_encode_insn_abc(YK_OP_PANIC_NULL_ASSERT, 0u, 0u, 0u, 0u), line);
                    break;
                case LirOp::PanicCastNull: {
                    uint32_t cidx = internStr(inst.immStr);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_PANIC_CAST_NULL, 0u, 0u, cidx), line);
                    break;
                }
                case LirOp::PanicLateinit: {
                    uint32_t cidx = internStr(inst.immStr);
                    emitWithLine(yk_encode_insn_aimm(YK_OP_PANIC_LATEINIT, 0u, 0u, cidx), line);
                    break;
                }
                case LirOp::ClosureNew: {
                    if (!checkU16Val(inst.targetId, "bytecode closure target index", inst.loc)) {
                        return {};
                    }
                    uint8_t hasEnv = (inst.lhs != INVALID_LIR_ID) ? 1u : 0u;
                    uint16_t envReg = hasEnv ? static_cast<uint16_t>(inst.lhs) : 0u;
                    emitWithLine(yk_encode_insn_abc(YK_OP_CLOSURE_NEW, hasEnv, static_cast<uint16_t>(inst.dst), envReg, static_cast<uint16_t>(inst.targetId)), line);
                    break;
                }
                case LirOp::CallbackAlloc: {
                    uint32_t cbSigIdx = internCallbackSig(inst.srcType);
                    if (!checkU16Val(cbSigIdx, "bytecode callback signature index", inst.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CALLBACK_ALLOC, inst.immBool ? 1u : 0u, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(cbSigIdx)), line);
                    break;
                }
                case LirOp::CallClosure: {
                    if (inst.args.size() > 255u) {
                        return failLimit(inst.loc, "bytecode closure call argument count exceeds 255 limit");
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, argWindowBase, static_cast<uint16_t>(inst.lhs), 0u), line);
                    std::vector<uint32_t> argTypes;
                    argTypes.reserve(inst.args.size());
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (!checkRegId(inst.args[ai], inst.loc)) {
                            return {};
                        }
                        uint16_t dstReg = static_cast<uint16_t>(argWindowBase + 1u + ai);
                        uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                        TypeId pt = fn.locals[srcReg].type;
                        argTypes.push_back(mod.types.isValid(pt) ? pt : 0u);
                        if (mod.types.isAggregate(pt)) {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV_PTR, 0u, dstReg, srcReg, 0u), line);
                        } else {
                            emitWithLine(yk_encode_insn_abc(YK_OP_MOV, 0u, dstReg, srcReg, 0u), line);
                        }
                    }
                    TypeId retTypeId = (inst.dst != INVALID_LIR_ID && mod.types.isValid(inst.type)) ? inst.type : mod.types.unitType();
                    uint32_t sigIdx = internCallSig(mod.types.isValid(retTypeId) ? retTypeId : 0u, argTypes, suspends);
                    if (!checkU16Val(sigIdx, "bytecode call signature index", inst.loc)) {
                        return {};
                    }
                    uint16_t dstReg = (inst.dst != INVALID_LIR_ID) ? static_cast<uint16_t>(inst.dst) : argWindowBase;
                    if (regCount <= dstReg) {
                        uint32_t newRegCount = static_cast<uint32_t>(dstReg) + 1u;
                        if (newRegCount > 65535u) {
                            return failLimit(inst.loc, "bytecode register count exceeds 65535 limit");
                        }
                        regCount = static_cast<uint16_t>(newRegCount);
                        while (ef.localTypeIndices.size() < regCount) {
                            ef.localTypeIndices.push_back(0u);
                        }
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CALL_CLOSURE, static_cast<uint8_t>(inst.args.size()), dstReg, argWindowBase, static_cast<uint16_t>(sigIdx)), line);
                    break;
                }
                }
            }

            uint32_t tline = bb.term.loc.line;
            switch (bb.term.kind) {
            case LirTerm::Kind::Suspend: {
                const auto& call = bb.insts.back();
                auto kind = call.op == LirOp::CoroWait ? YK_CHECK_WAIT : call.op == LirOp::CoroYield ? YK_CHECK_YIELD : YK_CHECK_CALL;
                auto token = static_cast<uint16_t>(kind == YK_CHECK_WAIT ? call.lhs : 0u);
                emitWithLine(yk_encode_insn_aimm(YK_OP_CORO_CHECK, kind, token, bb.term.coroState), tline);
                break;
            }
            case LirTerm::Kind::Cancel:
                emitWithLine(yk_encode_insn_abc(YK_OP_CORO_CANCEL, 0u, 0u, 0u, 0u), tline);
                break;
            case LirTerm::Kind::Jump:
                if (bb.term.targetTrue != bi + 1) {
                    uint32_t idx = static_cast<uint32_t>(ef.insns.size());
                    emitWithLine(yk_encode_insn_aimm(YK_OP_JMP, 0u, 0u, 0u), tline);
                    patches.push_back(JumpPatch{idx, bb.term.targetTrue, YK_OP_JMP, 0u});
                }
                break;
            case LirTerm::Kind::Branch: {
                if (!checkRegId(bb.term.valueLocal, bb.term.loc)) {
                    return {};
                }
                uint32_t brIdx = static_cast<uint32_t>(ef.insns.size());
                emitWithLine(yk_encode_insn_aimm(YK_OP_BR_FALSE, 0u, static_cast<uint16_t>(bb.term.valueLocal), 0u), tline);
                patches.push_back(JumpPatch{brIdx, bb.term.targetFalse, YK_OP_BR_FALSE, static_cast<uint16_t>(bb.term.valueLocal)});
                if (bb.term.targetTrue != bi + 1) {
                    uint32_t jIdx = static_cast<uint32_t>(ef.insns.size());
                    emitWithLine(yk_encode_insn_aimm(YK_OP_JMP, 0u, 0u, 0u), tline);
                    patches.push_back(JumpPatch{jIdx, bb.term.targetTrue, YK_OP_JMP, 0u});
                }
                break;
            }
            case LirTerm::Kind::Return:
                if (bb.term.hasReturnValue) {
                    if (!checkRegId(bb.term.valueLocal, bb.term.loc)) {
                        return {};
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_RET, 0u, static_cast<uint16_t>(bb.term.valueLocal), 0u, 0u), tline);
                } else {
                    emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0u, 0u, 0u, 0u), tline);
                }
                break;
            case LirTerm::Kind::Unreachable:
                emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0u, 0u, 0u, 0u), tline);
                break;
            }
        }

        if (ef.insns.empty()) {
            emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0u, 0u, 0u, 0u), fn.declLine);
        }

        for (const auto& p : patches) {
            uint32_t targetPc = (p.targetBlock < blockStartPc.size()) ? blockStartPc[p.targetBlock] : 0u;
            if (targetPc >= ef.insns.size()) {
                targetPc = static_cast<uint32_t>(ef.insns.size() - 1u);
            }
            ef.insns[p.insnIndex] = yk_encode_insn_aimm(p.op, 0u, p.regA, targetPc);
        }

        if (regCount == 0 && !ef.insns.empty()) {
            regCount = 1u;
            ef.localTypeIndices.push_back(0u);
        }
        if (!fn.coroStates.empty())
            ef.coroBlockPcs = std::move(blockStartPc);
        ef.regCount = regCount;
        emittedFuncs.push_back(std::move(ef));
    }

    // 写入 .ykb 头部与各段
    writeU8(out, YK_YKB_MAGIC_0);
    writeU8(out, YK_YKB_MAGIC_1);
    writeU8(out, YK_YKB_MAGIC_2);
    writeU8(out, YK_YKB_MAGIC_3);
    writeU16(out, mod.usesSuspend ? YK_CORO_YKB_MAJOR : YK_YKB_FORMAT_MAJOR);
    writeU16(out, mod.usesSuspend ? YK_CORO_YKB_MINOR : YK_YKB_FORMAT_MINOR);

    writeString(out, mod.moduleName);

    writeU32(out, static_cast<uint32_t>(files.size()));
    for (const auto& f : files) {
        writeString(out, f);
    }

    writeU32(out, static_cast<uint32_t>(allTypes.size()));
    for (const auto& ti : allTypes) {
        const auto& refVec = (ti.kind == TypeKind::Class) ? ti.heapRefOffsets : ti.refOffsets;
        uint32_t subCount = static_cast<uint32_t>(ti.subFields.size());
        uint32_t evCount = (ti.kind == TypeKind::Enum && ti.isPayloadEnum) ? static_cast<uint32_t>(ti.enumVariants.size()) : 0u;
        writeU64(out, ti.typeHash);
        writeString(out, mod.types.runtimeNameOf(ti.id));
        writeU8(out, static_cast<uint8_t>(toRuntimeTypeKind(mod.types, ti.id)));
        writeU32(out, ti.size);
        writeU32(out, ti.align);
        writeU32(out, ti.heapSize);
        writeU32(out, ti.heapAlign);
        writeU32(out, mod.types.isValid(ti.elemType) ? ti.elemType : 0u);
        writeU32(out, ti.arrayLen);
        writeU32(out, static_cast<uint32_t>(ti.fields.size()));
        writeU32(out, static_cast<uint32_t>(refVec.size()));
        writeU32(out, static_cast<uint32_t>(ti.interfaceTypeHashes.size()));
        writeU8(out, (ti.hasBaseVTable ? YK_YKB_TYPE_BASE_VTABLE : 0u) | (ti.equalityKey ? YK_YKB_TYPE_EQUALITY_KEY : 0u) | (ti.equalityParamMask ? YK_YKB_TYPE_EQUALITY_MASK : 0u));
        writeU32(out, static_cast<uint32_t>(ti.itable.size()));
        writeU32(out, ti.nullableHasOffset);
        writeU32(out, ti.elemStride);
        writeU32(out, subCount);
        writeU32(out, evCount);
        if (ti.equalityKey)
            writeU64(out, ti.equalityKey);
        if (ti.equalityParamMask)
            writeU64(out, ti.equalityParamMask);
        for (const auto& f : ti.fields) {
            writeU32(out, f.offset);
            writeU32(out, mod.types.isValid(f.type) ? f.type : 0u);
        }
        for (uint32_t ro : refVec) {
            writeU32(out, ro);
        }
        for (uint64_t iid : ti.interfaceTypeHashes) {
            writeU64(out, iid);
        }
        if (ti.hasBaseVTable) {
            for (uint32_t bi = 0; bi < 3u; ++bi) {
                writeU32(out, ti.baseVTable[bi]);
            }
        }
        for (const auto& iti : ti.itable) {
            writeU64(out, iti.ifaceTypeHash);
            writeU32(out, static_cast<uint32_t>(iti.methodFuncIds.size()));
            for (uint32_t fid : iti.methodFuncIds) {
                writeU32(out, fid);
            }
        }
        for (const auto& sf : ti.subFields) {
            writeU32(out, sf.offset);
            writeU32(out, sf.count);
            writeU32(out, sf.stride);
            writeU32(out, mod.types.isValid(sf.type) ? sf.type : 0u);
        }
        for (uint32_t vi = 0; vi < evCount; ++vi) {
            const auto& ev = ti.enumVariants[vi];
            writeU32(out, static_cast<uint32_t>(ev.refOffsets.size()));
            writeU32(out, static_cast<uint32_t>(ev.subFields.size()));
            for (uint32_t ro : ev.refOffsets) {
                writeU32(out, ro);
            }
            for (const auto& sf : ev.subFields) {
                writeU32(out, sf.offset);
                writeU32(out, sf.count);
                writeU32(out, sf.stride);
                writeU32(out, mod.types.isValid(sf.type) ? sf.type : 0u);
            }
        }
    }

    writeU32(out, static_cast<uint32_t>(constPool.size()));
    for (const auto& cp : constPool) {
        writeU8(out, cp.kind);
        if (cp.kind == 0u) {
            writeU64(out, cp.u64Val);
        } else {
            writeString(out, cp.strVal);
        }
    }

    writeU32(out, static_cast<uint32_t>(nativeReqs.size()));
    for (const auto& nr : nativeReqs) {
        writeString(out, nr.name);
        writeU8(out, nr.isVal ? 1u : 0u);
        writeU32(out, static_cast<uint32_t>(nr.paramTypeSigs.size()));
        for (const auto& ps : nr.paramTypeSigs) {
            writeString(out, ps);
        }
        writeString(out, nr.retTypeSig);
    }

    writeU32(out, static_cast<uint32_t>(externalImports.size()));
    for (const auto& ext : externalImports) {
        writeString(out, ext.dll);
        writeString(out, ext.symbol);
    }

    writeU32(out, static_cast<uint32_t>(mod.globals.size()));
    writeU32(out, static_cast<uint32_t>(emittedFuncs.size()));
    writeI32(out, mod.initFuncIndex);
    writeI32(out, mod.mainFuncIndex);

    for (const auto& g : mod.globals) {
        writeU32(out, mod.types.isValid(g.type) ? g.type : 0u);
        writeU32(out, g.explicitAlign);
        writeString(out, g.name);
        writeU8(out, g.isNative ? 1u : 0u);
        writeU8(out, mod.types.isNullable(g.type) ? 1u : 0u);
        writeString(out, g.isNative ? g.nativeName : "");
        writeString(out, mod.types.hostTypeSigOf(g.type));
    }

    writeU32(out, static_cast<uint32_t>(mod.singletons.size()));
    for (const auto& s : mod.singletons) {
        writeString(out, s.name);
        writeU32(out, s.initFuncId);
    }

    for (const auto& ef : emittedFuncs) {
        writeString(out, ef.name);
        writeString(out, ef.closureTypeSig);
        writeU32(out, ef.fileIndex);
        writeU32(out, ef.retTypeIdx);
        writeU8(out, ef.firstParamMutRef);
        writeU8(out, ef.isNative);
        writeU32(out, ef.nativeIndex);
        writeU8(out, ef.isExternal);
        writeU32(out, ef.externalIndex);
        writeU16(out, ef.paramCount);
        writeU16(out, ef.regCount);
        writeU32(out, static_cast<uint32_t>(ef.insns.size()));
        writeU32(out, static_cast<uint32_t>(ef.lines.size()));
        for (uint32_t tidx : ef.localTypeIndices) {
            writeU32(out, tidx);
        }
        if (ef.isExternal) {
            for (uint8_t pm : ef.externalParamModes) {
                writeU8(out, pm);
            }
        }
        for (uint64_t insn : ef.insns) {
            writeU64(out, insn);
        }
        for (const auto& le : ef.lines) {
            writeU32(out, le.pc);
            writeU32(out, le.line);
        }
    }

    // 为每个导入函数预注册其调用签名，确保导入函数表中的 call_sig_idx 有效
    std::vector<uint32_t> importCallSigIndices(mod.imports.size(), 0u);
    for (size_t ii = 0; ii < mod.imports.size(); ++ii) {
        const auto& impFn = mod.functions[mod.imports[ii].funcId];
        uint32_t retIdx = mod.types.isValid(impFn.returnType) ? impFn.returnType : 0u;
        std::vector<uint32_t> pTypes;
        pTypes.reserve(impFn.paramTypes.size());
        for (TypeId pt : impFn.paramTypes) {
            pTypes.push_back(mod.types.isValid(pt) ? pt : 0u);
        }
        importCallSigIndices[ii] = internCallSig(retIdx, pTypes, impFn.isSuspend);
    }

    writeU32(out, static_cast<uint32_t>(callSigs.size()));
    for (const auto& sig : callSigs) {
        writeU32(out, sig.retTypeIdx);
        if (mod.usesSuspend)
            writeU8(out, sig.isSuspend ? 1u : 0u);
        writeU16(out, static_cast<uint16_t>(sig.paramTypeIndices.size()));
        for (uint32_t pty : sig.paramTypeIndices) {
            writeU32(out, pty);
        }
    }

    // 跨模块依赖、导出函数契约、导入函数表、类型与体契约表
    writeU32(out, static_cast<uint32_t>(mod.requiredDepModules.size()));
    for (const auto& dep : mod.requiredDepModules) {
        writeString(out, dep);
    }

    struct YkbExportEntry {
        std::string key;
        uint64_t sigHash = 0;
        uint32_t funcIdx = 0;
    };
    std::vector<YkbExportEntry> ykbExports;
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (fn.isExported && !fn.isImported) {
            ykbExports.push_back(YkbExportEntry{fn.exportSymbolKey.empty() ? fn.name : fn.exportSymbolKey, fn.sigHash, static_cast<uint32_t>(fi)});
        }
    }
    writeU32(out, static_cast<uint32_t>(ykbExports.size()));
    for (const auto& ex : ykbExports) {
        writeString(out, ex.key);
        writeU64(out, ex.sigHash);
        writeU32(out, ex.funcIdx);
    }

    writeU32(out, static_cast<uint32_t>(mod.imports.size()));
    for (size_t ii = 0; ii < mod.imports.size(); ++ii) {
        const auto& imp = mod.imports[ii];
        const auto& impFn = mod.functions[imp.funcId];
        writeString(out, imp.moduleName);
        writeString(out, imp.symbolKey);
        writeU64(out, imp.sigHash);
        writeU32(out, importCallSigIndices[ii]);
        writeU8(out, impFn.firstParamIsMutatingRef ? 1u : 0u);
        uint32_t mutPtrMask = 0u;
        if (impFn.isExternal) {
            for (size_t pi = 0; pi < impFn.externalParamModes.size() && pi < 32u; ++pi) {
                if (impFn.externalParamModes[pi] == ExternalParamMode::MutPtr) {
                    mutPtrMask |= (1u << static_cast<uint32_t>(pi));
                }
            }
        }
        writeU32(out, mutPtrMask);
    }

    auto writeContractVec = [&](const std::vector<LirContractEntry>& vec) {
        writeU32(out, static_cast<uint32_t>(vec.size()));
        for (const auto& c : vec) {
            writeString(out, c.moduleName);
            writeString(out, c.key);
            writeU64(out, c.hash);
        }
    };
    writeContractVec(mod.exportedTypeContracts);
    writeContractVec(mod.importedTypeContracts);
    writeContractVec(mod.exportedBodyContracts);
    writeContractVec(mod.importedBodyContracts);

    // 写入只读宿主类型契约表（M6.2a）
    auto writeFieldContract = [&](const HostFieldContract& f) {
        writeString(out, f.name);
        writeString(out, f.typeSig);
        writeU32(out, f.offset);
        writeU32(out, f.size);
        writeU32(out, f.align);
        writeU8(out, f.isMutable ? 1u : 0u);
    };
    writeU32(out, static_cast<uint32_t>(mod.hostTypeContracts.size()));
    for (const auto& ht : mod.hostTypeContracts) {
        writeString(out, ht.qualifiedName);
        writeU8(out, static_cast<uint8_t>(ht.kind));
        writeU32(out, ht.flags);
        writeU64(out, ht.typeId);
        writeU32(out, ht.size);
        writeU32(out, ht.align);
        writeU64(out, ht.layoutHash);
        writeU32(out, static_cast<uint32_t>(ht.fields.size()));
        for (const auto& f : ht.fields) {
            writeFieldContract(f);
        }
        writeU32(out, ht.enumPayloadOffset);
        writeU32(out, static_cast<uint32_t>(ht.variants.size()));
        for (const auto& v : ht.variants) {
            writeString(out, v.name);
            writeU32(out, v.ordinal);
            writeU32(out, static_cast<uint32_t>(v.payloadFields.size()));
            for (const auto& vf : v.payloadFields) {
                writeFieldContract(vf);
            }
        }
        writeU32(out, static_cast<uint32_t>(ht.ctors.size()));
        for (const auto& c : ht.ctors) {
            writeU32(out, static_cast<uint32_t>(c.paramTypeSigs.size()));
            for (const auto& ps : c.paramTypeSigs) {
                writeString(out, ps);
            }
            writeString(out, c.exportSymbolKey);
            writeU8(out, c.hasHiddenContext ? 1u : 0u);
        }
        writeU32(out, static_cast<uint32_t>(ht.props.size()));
        for (const auto& p : ht.props) {
            writeString(out, p.name);
            writeString(out, p.typeSig);
            writeU8(out, p.hasPublicSetter ? 1u : 0u);
            writeString(out, p.getterSymbolKey);
            writeString(out, p.setterSymbolKey);
            writeU8(out, p.getterHasHiddenContext ? 1u : 0u);
            writeU8(out, p.setterHasHiddenContext ? 1u : 0u);
        }
        writeU32(out, static_cast<uint32_t>(ht.methods.size()));
        for (const auto& m : ht.methods) {
            writeString(out, m.name);
            writeU32(out, static_cast<uint32_t>(m.paramTypeSigs.size()));
            for (const auto& ps : m.paramTypeSigs) {
                writeString(out, ps);
            }
            writeString(out, m.retTypeSig);
            writeU8(out, m.isMutating ? 1u : 0u);
            writeString(out, m.exportSymbolKey);
            writeU8(out, m.hasHiddenContext ? 1u : 0u);
        }
        uint32_t valueGcTypeIdx = 0u;
        if ((ht.kind == HostContractTypeKind::Struct || ht.kind == HostContractTypeKind::Enum) && mod.types.isValid(ht.typeIdInModule) && mod.types.get(ht.typeIdInModule).hasRefs) {
            valueGcTypeIdx = static_cast<uint32_t>(mod.types.canonicalOf(ht.typeIdInModule));
        }
        uint32_t valueArrayTypeIdx = mod.types.isValid(ht.valueArrayTypeId) ? static_cast<uint32_t>(mod.types.canonicalOf(ht.valueArrayTypeId)) : 0u;
        writeU32(out, valueGcTypeIdx);
        writeU32(out, valueArrayTypeIdx);
    }

    writeU32(out, static_cast<uint32_t>(mod.valueArrayDescs.size()));
    for (const auto& vad : mod.valueArrayDescs) {
        writeString(out, vad.elemTypeSig);
        uint32_t arrIdx = mod.types.isValid(vad.arrayTypeId) ? static_cast<uint32_t>(mod.types.canonicalOf(vad.arrayTypeId)) : 0u;
        writeU32(out, arrIdx);
    }

    writeU32(out, static_cast<uint32_t>(callbackSigs.size()));
    for (const auto& cs : callbackSigs) {
        writeU8(out, static_cast<uint8_t>(cs.params.size()));
        writeU8(out, cs.retRuntimeKind);
        writeU8(out, cs.retHfaKind);
        writeU8(out, cs.retHfaCount);
        writeU8(out, cs.retAlign);
        writeU16(out, cs.retSize);
        writeU16(out, cs.argsFrameSize);
        writeU16(out, cs.argsFrameAlign);
        for (const auto& p : cs.params) {
            writeU8(out, p.runtimeKind);
            writeU8(out, p.hfaKind);
            writeU8(out, p.hfaCount);
            writeU8(out, p.align);
            writeU16(out, p.size);
            writeU16(out, p.frameOffset);
        }
    }

    // .ykb 2.0：顶层函数宿主解析契约表与专用单元测试入口表（B8-7）
    writeU32(out, static_cast<uint32_t>(mod.hostExportFuncs.size()));
    for (const auto& hf : mod.hostExportFuncs) {
        writeString(out, hf.qualifiedName);
        writeString(out, hf.shortName);
        writeU8(out, hf.isRootNs ? 1u : 0u);
        writeU8(out, hf.visibility);
        writeU8(out, hf.hasHiddenContext ? 1u : 0u);
        writeU32(out, static_cast<uint32_t>(hf.paramTypeSigs.size()));
        for (const auto& ps : hf.paramTypeSigs) {
            writeString(out, ps);
        }
        writeString(out, hf.retTypeSig);
        writeString(out, hf.exportSymbolKey);
        writeU64(out, hf.sigHash);
    }

    struct YkbTestEntry {
        std::string symbol;
        uint32_t funcIdx = 0;
    };
    std::vector<YkbTestEntry> ykbTestEntries;
    for (size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        if (fn.isTestEntry && !fn.isImported && fn.paramTypes.empty()) {
            ykbTestEntries.push_back(YkbTestEntry{fn.name, static_cast<uint32_t>(fi)});
        }
    }
    writeU32(out, static_cast<uint32_t>(ykbTestEntries.size()));
    for (const auto& te : ykbTestEntries) {
        writeString(out, te.symbol);
        writeU32(out, te.funcIdx);
    }

    // 热替换稳定迁移身份与结构布局指纹段
    for (size_t ti = 0; ti < mod.types.allTypes().size(); ++ti) {
        LirTypeMigrationMeta meta{};
        if (ti < mod.typeMigrationMetas.size()) {
            meta = mod.typeMigrationMetas[ti];
        }
        writeU8(out, meta.migKind);
        writeU8(out, meta.migFlags);
        writeString(out, meta.primaryKey);
        writeString(out, meta.fallbackKey);
        writeU64(out, meta.layoutHash);
        writeString(out, meta.declModule.empty() ? mod.moduleName : meta.declModule);
        writeString(out, mod.types.get(mod.types.canonicalOf(static_cast<TypeId>(ti))).projectionSig);
        writeU64(out, meta.repHash);
        writeU64(out, meta.instRepKeyHash);
        writeU64(out, meta.instRepHash);
        writeString(out, meta.instRepName);
        writeU64(out, meta.migSelfBodyHash);
        writeU64(out, meta.migOuterBodyHash);
    }

    for (const auto& g : mod.globals) {
        uint8_t gflags = 0u;
        if (g.isVal) {
            gflags |= YK_YKB_GFLAG_IS_VAL;
        }
        if (g.isLateinit) {
            gflags |= YK_YKB_GFLAG_IS_LATEINIT;
        }
        if (g.isNative) {
            gflags |= YK_YKB_GFLAG_IS_NATIVE_VAL;
        }
        if (g.isPrivate) {
            gflags |= YK_YKB_GFLAG_IS_PRIVATE;
        }
        if (g.migUnproven) {
            gflags |= YK_YKB_GFLAG_UNPROVEN_CONTRACT;
        }
        writeU8(out, gflags);
        writeString(out, g.migPrimaryKey);
        writeString(out, g.migFallbackKey);
        writeString(out, g.migTypeKey);
        writeU64(out, g.migLayoutHash);
    }

    for (const auto& s : mod.singletons) {
        uint32_t sTypeIdx = mod.types.isValid(s.type) ? static_cast<uint32_t>(mod.types.canonicalOf(s.type)) : 0u;
        writeU32(out, sTypeIdx);
        writeString(out, s.migPrimaryKey);
        writeString(out, s.migFallbackKey);
    }

    for (const auto& fn : mod.functions) {
        writeU8(out, fn.migClosureKind);
        uint8_t fflags = 0u;
        if (fn.isImported) {
            fflags |= YK_YKB_FFLAG_IS_IMPORTED;
        }
        if (fn.isPrelude) {
            fflags |= YK_YKB_FFLAG_IS_PRELUDE;
        }
        if (fn.migAmbigCapture) {
            fflags |= YK_YKB_FFLAG_AMBIG_CAPTURE;
        }
        if (fn.migUnproven) {
            fflags |= YK_YKB_FFLAG_UNPROVEN_CONTRACT;
        }
        if (fn.migUnprovenBody) {
            fflags |= YK_YKB_FFLAG_UNPROVEN_BODY;
        }
        writeU8(out, fflags);
        writeString(out, fn.migPrimaryKey);
        writeString(out, fn.migFallbackKey);
        writeU64(out, fn.migCallSigHash);
        writeU64(out, fn.migVSlotSigHash);
        uint32_t envTypeIdx = mod.types.isValid(fn.migClosureEnvType) ? static_cast<uint32_t>(mod.types.canonicalOf(fn.migClosureEnvType)) : 0xFFFFFFFFu;
        writeU32(out, envTypeIdx);
        writeU64(out, fn.migClosureEnvLayoutHash);
        uint32_t ownerTypeIdx = mod.types.isValid(fn.migOwnerType) ? static_cast<uint32_t>(mod.types.canonicalOf(fn.migOwnerType)) : 0xFFFFFFFFu;
        writeU32(out, ownerTypeIdx);
        writeU64(out, fn.migSelfBodyHash);
        writeU64(out, fn.migOuterBodyHash);
    }

    if (mod.usesSuspend) {
        // 从已验证的 LIR 只做块号到 PC 的翻译。值描述符取自对应函数寄存器的物理类型
        for (const auto& fn : mod.functions) {
            if (!fn.isSuspend || fn.isImported) {
                writeU8(out, YK_CORO_FN_ORDINARY);
                continue;
            }
            writeU8(out, fn.isCoroEntry ? YK_CORO_FN_ENTRY : YK_CORO_FN_SUSPEND);
            if (fn.isCoroEntry)
                writeU32(out, fn.coroArgsSize);
            writeU32(out, static_cast<uint32_t>(fn.coroStates.size()));
            const auto& pcs = emittedFuncs.at(fn.id).coroBlockPcs;
            for (const auto& state : fn.coroStates) {
                const auto& bb = fn.blocks.at(state.block);
                writeU32(out, pcs.at(bb.term.targetTrue));
                writeU32(out, pcs.at(bb.term.targetFalse));
                writeU32(out, bb.insts.back().dst);
                writeU32(out, state.payloadSize);
                writeU32(out, state.payloadAlign);
                writeU32(out, state.resultOffset);
                writeU32(out, static_cast<uint32_t>(state.slots.size()));
                for (const auto& slot : state.slots) {
                    writeU32(out, slot.local);
                    writeU32(out, slot.offset);
                }
                writeU32(out, static_cast<uint32_t>(state.dependencies.size()));
                for (const auto& name : state.dependencies)
                    writeString(out, name);
            }
        }
    }

    return out;
}

} // namespace yk
