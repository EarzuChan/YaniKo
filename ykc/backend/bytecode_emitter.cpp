#include "backend/bytecode_emitter.hpp"
#include "vm/ykb_format.h"

#include <algorithm>
#include <cstring>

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

YkValueKind toValueKind(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Int:
        return YK_VAL_INT;
    case TypeKind::Boolean:
        return YK_VAL_BOOL;
    case TypeKind::Unit:
    case TypeKind::Nothing:
    case TypeKind::Invalid:
        return YK_VAL_UNIT;
    }
    return YK_VAL_UNIT;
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

} // namespace

std::vector<uint8_t> emitBytecode(const LirModule& mod) {
    std::vector<uint8_t> out;

    // 魔数 0D 00 07 21 与版本号 0.1
    writeU8(out, YK_YKB_MAGIC_0);
    writeU8(out, YK_YKB_MAGIC_1);
    writeU8(out, YK_YKB_MAGIC_2);
    writeU8(out, YK_YKB_MAGIC_3);
    writeU16(out, YK_YKB_FORMAT_MAJOR);
    writeU16(out, YK_YKB_FORMAT_MINOR);

    writeString(out, mod.moduleName);
    writeString(out, mod.sourceFile);
    writeU32(out, static_cast<uint32_t>(mod.globals.size()));
    writeU32(out, static_cast<uint32_t>(mod.functions.size()));
    writeI32(out, mod.initFuncIndex);
    writeI32(out, mod.mainFuncIndex);

    for (const auto& g : mod.globals) {
        writeU8(out, static_cast<uint8_t>(toValueKind(mod.types, g.type)));
    }

    for (const auto& fn : mod.functions) {
        uint16_t maxCallArgs = 0;
        for (const auto& bb : fn.blocks) {
            for (const auto& inst : bb.insts) {
                if (inst.op == LirOp::Call) {
                    maxCallArgs = std::max(maxCallArgs, static_cast<uint16_t>(inst.args.size()));
                }
            }
        }
        uint16_t argWindowBase = static_cast<uint16_t>(fn.locals.size());
        uint16_t regCount = static_cast<uint16_t>(argWindowBase + maxCallArgs);

        std::vector<uint64_t> insns;
        std::vector<LineEntry> lines;
        std::vector<uint32_t> blockStartPc(fn.blocks.size(), 0);
        std::vector<JumpPatch> patches;

        auto emitWithLine = [&](uint64_t insn, uint32_t line) {
            uint32_t pc = static_cast<uint32_t>(insns.size());
            uint32_t useLine = line > 0 ? line : fn.declLine;
            if (lines.empty() || lines.back().line != useLine) {
                lines.push_back(LineEntry{pc, useLine});
            }
            insns.push_back(insn);
        };

        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            const auto& bb = fn.blocks[bi];
            blockStartPc[bi] = static_cast<uint32_t>(insns.size());

            for (const auto& inst : bb.insts) {
                uint32_t line = inst.loc.line;
                switch (inst.op) {
                case LirOp::ConstInt:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_I32, static_cast<uint16_t>(inst.dst), inst.immInt), line);
                    break;
                case LirOp::ConstBool:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_CONST_BOOL, static_cast<uint16_t>(inst.dst), inst.immBool ? 1 : 0), line);
                    break;
                case LirOp::Copy:
                    emitWithLine(yk_encode_insn_abc(YK_OP_MOV, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0), line);
                    break;
                case LirOp::LoadGlobal:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_LOAD_GLOBAL, static_cast<uint16_t>(inst.dst), static_cast<int32_t>(inst.targetId)), line);
                    break;
                case LirOp::StoreGlobal:
                    emitWithLine(yk_encode_insn_aimm(YK_OP_STORE_GLOBAL, static_cast<uint16_t>(inst.lhs), static_cast<int32_t>(inst.targetId)), line);
                    break;
                case LirOp::NegI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NEG_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0), line);
                    break;
                case LirOp::NotBool:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NOT_BOOL, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), 0), line);
                    break;
                case LirOp::AddI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_ADD_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::SubI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_SUB_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::MulI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_MUL_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::DivI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_DIV_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::RemI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_REM_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::EqI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_EQ_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::NeI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NE_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::LtI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_LT_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::LeI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_LE_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::GtI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_GT_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::GeI32:
                    emitWithLine(yk_encode_insn_abc(YK_OP_GE_I32, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::EqBool:
                    emitWithLine(yk_encode_insn_abc(YK_OP_EQ_BOOL, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::NeBool:
                    emitWithLine(yk_encode_insn_abc(YK_OP_NE_BOOL, static_cast<uint16_t>(inst.dst), static_cast<uint16_t>(inst.lhs), static_cast<uint16_t>(inst.rhs)), line);
                    break;
                case LirOp::Call: {
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        uint16_t dstReg = static_cast<uint16_t>(argWindowBase + ai);
                        uint16_t srcReg = static_cast<uint16_t>(inst.args[ai]);
                        emitWithLine(yk_encode_insn_abc(YK_OP_MOV, dstReg, srcReg, 0), line);
                    }
                    uint16_t dstReg = (inst.dst != INVALID_LIR_ID) ? static_cast<uint16_t>(inst.dst) : argWindowBase;
                    if (regCount <= dstReg) {
                        regCount = static_cast<uint16_t>(dstReg + 1);
                    }
                    emitWithLine(yk_encode_insn_abc(YK_OP_CALL, dstReg, argWindowBase, static_cast<uint16_t>(inst.targetId)), line);
                    break;
                }
                case LirOp::BuiltinPrintlnInt:
                    emitWithLine(yk_encode_insn_abc(YK_OP_PRINTLN_I32, static_cast<uint16_t>(inst.lhs), 0, 0), line);
                    break;
                }
            }

            uint32_t tline = bb.term.loc.line;
            switch (bb.term.kind) {
            case LirTerm::Kind::Jump:
                if (bb.term.targetTrue != bi + 1) {
                    uint32_t idx = static_cast<uint32_t>(insns.size());
                    emitWithLine(yk_encode_insn_aimm(YK_OP_JMP, 0, 0), tline);
                    patches.push_back(JumpPatch{idx, bb.term.targetTrue, YK_OP_JMP, 0});
                }
                break;
            case LirTerm::Kind::Branch: {
                uint32_t brIdx = static_cast<uint32_t>(insns.size());
                emitWithLine(yk_encode_insn_aimm(YK_OP_BR_FALSE, static_cast<uint16_t>(bb.term.valueLocal), 0), tline);
                patches.push_back(JumpPatch{brIdx, bb.term.targetFalse, YK_OP_BR_FALSE, static_cast<uint16_t>(bb.term.valueLocal)});
                if (bb.term.targetTrue != bi + 1) {
                    uint32_t jIdx = static_cast<uint32_t>(insns.size());
                    emitWithLine(yk_encode_insn_aimm(YK_OP_JMP, 0, 0), tline);
                    patches.push_back(JumpPatch{jIdx, bb.term.targetTrue, YK_OP_JMP, 0});
                }
                break;
            }
            case LirTerm::Kind::Return:
                if (bb.term.hasReturnValue) {
                    emitWithLine(yk_encode_insn_abc(YK_OP_RET, static_cast<uint16_t>(bb.term.valueLocal), 0, 0), tline);
                } else {
                    emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0, 0, 0), tline);
                }
                break;
            case LirTerm::Kind::Unreachable:
                emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0, 0, 0), tline);
                break;
            }
        }

        if (insns.empty()) {
            emitWithLine(yk_encode_insn_abc(YK_OP_RET_VOID, 0, 0, 0), fn.declLine);
        }

        for (const auto& p : patches) {
            uint32_t targetPc = (p.targetBlock < blockStartPc.size()) ? blockStartPc[p.targetBlock] : 0;
            if (targetPc >= insns.size()) {
                targetPc = static_cast<uint32_t>(insns.size() - 1);
            }
            insns[p.insnIndex] = yk_encode_insn_aimm(p.op, p.regA, static_cast<int32_t>(targetPc));
        }

        // 若有空函数含调用返回丢弃位且未产生局部，regCount 至少为 1 便于无参 CALL 接收临时结果
        if (regCount == 0 && !insns.empty()) {
            regCount = 1;
        }

        writeString(out, fn.name);
        writeU8(out, static_cast<uint8_t>(toValueKind(mod.types, fn.returnType)));
        writeU16(out, static_cast<uint16_t>(fn.paramTypes.size()));
        writeU16(out, regCount);
        writeU32(out, static_cast<uint32_t>(insns.size()));
        writeU32(out, static_cast<uint32_t>(lines.size()));
        for (uint64_t insn : insns) {
            writeU64(out, insn);
        }
        for (const auto& le : lines) {
            writeU32(out, le.pc);
            writeU32(out, le.line);
        }
    }

    return out;
}

} // namespace yk
