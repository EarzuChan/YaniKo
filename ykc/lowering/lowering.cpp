#include "lowering/lowering.hpp"

#include <sstream>

namespace yk {

namespace {

const char* opName(LirOp op) {
    switch (op) {
    case LirOp::ConstInt:
        return "const.i32";
    case LirOp::ConstBool:
        return "const.bool";
    case LirOp::Copy:
        return "copy";
    case LirOp::LoadGlobal:
        return "load.global";
    case LirOp::StoreGlobal:
        return "store.global";
    case LirOp::NegI32:
        return "neg.i32";
    case LirOp::NotBool:
        return "not.bool";
    case LirOp::AddI32:
        return "add.i32";
    case LirOp::SubI32:
        return "sub.i32";
    case LirOp::MulI32:
        return "mul.i32";
    case LirOp::DivI32:
        return "div.i32";
    case LirOp::RemI32:
        return "rem.i32";
    case LirOp::EqI32:
        return "eq.i32";
    case LirOp::NeI32:
        return "ne.i32";
    case LirOp::LtI32:
        return "lt.i32";
    case LirOp::LeI32:
        return "le.i32";
    case LirOp::GtI32:
        return "gt.i32";
    case LirOp::GeI32:
        return "ge.i32";
    case LirOp::EqBool:
        return "eq.bool";
    case LirOp::NeBool:
        return "ne.bool";
    case LirOp::Call:
        return "call";
    case LirOp::BuiltinPrintlnInt:
        return "builtin.println.i32";
    }
    return "?";
}

} // namespace

uint32_t Lowering::newTemp(TypeId type, const std::string& hint) {
    uint32_t id = static_cast<uint32_t>(m_fn->locals.size());
    std::string name = hint.empty() ? ("_t" + std::to_string(m_tempCounter++)) : hint;
    m_fn->locals.push_back(LirLocal{id, type, std::move(name), false});
    return id;
}

uint32_t Lowering::newBlock(const std::string& label) {
    uint32_t id = static_cast<uint32_t>(m_fn->blocks.size());
    LirBlock bb;
    bb.id = id;
    bb.label = label + "_" + std::to_string(id);
    m_fn->blocks.push_back(std::move(bb));
    return id;
}

void Lowering::switchToBlock(uint32_t blockId) {
    m_curBlock = blockId;
}

bool Lowering::isCurrentOpen() const {
    return m_curBlock != INVALID_LIR_ID;
}

void Lowering::emit(LirInst inst) {
    if (!isCurrentOpen()) {
        return;
    }
    m_fn->blocks[m_curBlock].insts.push_back(std::move(inst));
}

void Lowering::terminateJump(uint32_t target, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Jump;
    t.loc = loc;
    t.targetTrue = target;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::terminateBranch(uint32_t condLocal, uint32_t trueTarget, uint32_t falseTarget, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Branch;
    t.loc = loc;
    t.valueLocal = condLocal;
    t.targetTrue = trueTarget;
    t.targetFalse = falseTarget;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::terminateReturn(bool hasValue, uint32_t valueLocal, const SourceLoc& loc) {
    if (!isCurrentOpen()) {
        return;
    }
    LirTerm& t = m_fn->blocks[m_curBlock].term;
    t.kind = LirTerm::Kind::Return;
    t.loc = loc;
    t.hasReturnValue = hasValue;
    t.valueLocal = valueLocal;
    m_curBlock = INVALID_LIR_ID;
}

void Lowering::lowerStmt(const HirStmt& stmt) {
    if (!isCurrentOpen()) {
        return;
    }
    switch (stmt.kind) {
    case HirStmt::Kind::VarDecl: {
        uint32_t localId = newTemp(stmt.varType, stmt.varName);
        if (stmt.varId >= m_hirLocalMap.size()) {
            m_hirLocalMap.resize(stmt.varId + 1, INVALID_LIR_ID);
        }
        m_hirLocalMap[stmt.varId] = localId;
        if (stmt.value) {
            uint32_t val = lowerExpr(*stmt.value);
            if (!isCurrentOpen() || val == INVALID_LIR_ID) {
                return;
            }
            if (stmt.varType != m_hir->types.unitType()) {
                LirInst inst;
                inst.op = LirOp::Copy;
                inst.loc = stmt.loc;
                inst.dst = localId;
                inst.lhs = val;
                emit(std::move(inst));
            }
        }
        break;
    }
    case HirStmt::Kind::AssignLocal: {
        uint32_t targetId = (stmt.varId < m_hirLocalMap.size()) ? m_hirLocalMap[stmt.varId] : INVALID_LIR_ID;
        if (stmt.assignOp == AssignOp::Assign) {
            uint32_t rhsVal = lowerExpr(*stmt.value);
            if (!isCurrentOpen() || rhsVal == INVALID_LIR_ID || targetId == INVALID_LIR_ID) {
                return;
            }
            if (stmt.varType != m_hir->types.unitType()) {
                LirInst inst;
                inst.op = LirOp::Copy;
                inst.loc = stmt.loc;
                inst.dst = targetId;
                inst.lhs = rhsVal;
                emit(std::move(inst));
            }
        } else {
            uint32_t lhsCopy = newTemp(stmt.varType, "");
            LirInst load;
            load.op = LirOp::Copy;
            load.loc = stmt.loc;
            load.dst = lhsCopy;
            load.lhs = targetId;
            emit(std::move(load));

            uint32_t rhsVal = lowerExpr(*stmt.value);
            if (!isCurrentOpen() || rhsVal == INVALID_LIR_ID || targetId == INVALID_LIR_ID) {
                return;
            }
            LirInst arith;
            arith.loc = stmt.loc;
            arith.dst = targetId;
            arith.lhs = lhsCopy;
            arith.rhs = rhsVal;
            switch (stmt.assignOp) {
            case AssignOp::AddAssign:
                arith.op = LirOp::AddI32;
                break;
            case AssignOp::SubAssign:
                arith.op = LirOp::SubI32;
                break;
            case AssignOp::MulAssign:
                arith.op = LirOp::MulI32;
                break;
            case AssignOp::DivAssign:
                arith.op = LirOp::DivI32;
                break;
            case AssignOp::RemAssign:
                arith.op = LirOp::RemI32;
                break;
            default:
                arith.op = LirOp::Copy;
                break;
            }
            emit(std::move(arith));
        }
        break;
    }
    case HirStmt::Kind::AssignGlobal: {
        if (stmt.assignOp == AssignOp::Assign) {
            uint32_t rhsVal = lowerExpr(*stmt.value);
            if (!isCurrentOpen() || rhsVal == INVALID_LIR_ID) {
                return;
            }
            LirInst st;
            st.op = LirOp::StoreGlobal;
            st.loc = stmt.loc;
            st.targetId = stmt.varId;
            st.lhs = rhsVal;
            emit(std::move(st));
        } else {
            uint32_t lhsVal = newTemp(stmt.varType, "");
            LirInst ld;
            ld.op = LirOp::LoadGlobal;
            ld.loc = stmt.loc;
            ld.dst = lhsVal;
            ld.targetId = stmt.varId;
            emit(std::move(ld));

            uint32_t rhsVal = lowerExpr(*stmt.value);
            if (!isCurrentOpen() || rhsVal == INVALID_LIR_ID) {
                return;
            }

            uint32_t resVal = newTemp(stmt.varType, "");
            LirInst arith;
            arith.loc = stmt.loc;
            arith.dst = resVal;
            arith.lhs = lhsVal;
            arith.rhs = rhsVal;
            switch (stmt.assignOp) {
            case AssignOp::AddAssign:
                arith.op = LirOp::AddI32;
                break;
            case AssignOp::SubAssign:
                arith.op = LirOp::SubI32;
                break;
            case AssignOp::MulAssign:
                arith.op = LirOp::MulI32;
                break;
            case AssignOp::DivAssign:
                arith.op = LirOp::DivI32;
                break;
            case AssignOp::RemAssign:
                arith.op = LirOp::RemI32;
                break;
            default:
                arith.op = LirOp::Copy;
                break;
            }
            emit(std::move(arith));

            LirInst st;
            st.op = LirOp::StoreGlobal;
            st.loc = stmt.loc;
            st.targetId = stmt.varId;
            st.lhs = resVal;
            emit(std::move(st));
        }
        break;
    }
    case HirStmt::Kind::While: {
        uint32_t condBB = newBlock("while_cond");
        uint32_t bodyBB = newBlock("while_body");
        uint32_t exitBB = newBlock("while_exit");

        terminateJump(condBB, stmt.loc);
        switchToBlock(condBB);
        uint32_t condVal = lowerExpr(*stmt.cond);
        if (isCurrentOpen() && condVal != INVALID_LIR_ID) {
            terminateBranch(condVal, bodyBB, exitBB, stmt.cond->loc);
        }

        m_loopStack.push_back(LoopTargets{condBB, exitBB});
        switchToBlock(bodyBB);
        lowerExpr(*stmt.body);
        if (isCurrentOpen()) {
            terminateJump(condBB, stmt.loc);
        }
        m_loopStack.pop_back();

        switchToBlock(exitBB);
        break;
    }
    case HirStmt::Kind::Expr:
        if (stmt.expr) {
            lowerExpr(*stmt.expr);
        }
        break;
    }
}

uint32_t Lowering::lowerShortCircuit(const HirExpr& expr) {
    uint32_t res = newTemp(m_hir->types.booleanType(), "");
    uint32_t lhsVal = lowerExpr(*expr.lhs);
    if (!isCurrentOpen() || lhsVal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }

    uint32_t rhsBB = newBlock(expr.binaryOp == BinaryOp::And ? "and_rhs" : "or_rhs");
    uint32_t shortBB = newBlock(expr.binaryOp == BinaryOp::And ? "and_false" : "or_true");
    uint32_t mergeBB = newBlock("sc_merge");

    if (expr.binaryOp == BinaryOp::And) {
        terminateBranch(lhsVal, rhsBB, shortBB, expr.loc);
    } else {
        terminateBranch(lhsVal, shortBB, rhsBB, expr.loc);
    }

    switchToBlock(shortBB);
    LirInst shortConst;
    shortConst.op = LirOp::ConstBool;
    shortConst.loc = expr.loc;
    shortConst.dst = res;
    shortConst.immBool = (expr.binaryOp == BinaryOp::Or);
    emit(std::move(shortConst));
    terminateJump(mergeBB, expr.loc);

    switchToBlock(rhsBB);
    uint32_t rhsVal = lowerExpr(*expr.rhs);
    if (isCurrentOpen() && rhsVal != INVALID_LIR_ID) {
        LirInst cp;
        cp.op = LirOp::Copy;
        cp.loc = expr.loc;
        cp.dst = res;
        cp.lhs = rhsVal;
        emit(std::move(cp));
        terminateJump(mergeBB, expr.loc);
    }

    switchToBlock(mergeBB);
    return res;
}

uint32_t Lowering::lowerIf(const HirExpr& expr) {
    uint32_t condVal = lowerExpr(*expr.cond);
    if (!isCurrentOpen() || condVal == INVALID_LIR_ID) {
        return INVALID_LIR_ID;
    }

    bool producesValue = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
    uint32_t res = producesValue ? newTemp(expr.type, "") : INVALID_LIR_ID;

    uint32_t thenBB = newBlock("if_then");
    if (!expr.elseBranch) {
        uint32_t endBB = newBlock("if_end");
        terminateBranch(condVal, thenBB, endBB, expr.loc);
        switchToBlock(thenBB);
        lowerExpr(*expr.thenBranch);
        if (isCurrentOpen()) {
            terminateJump(endBB, expr.loc);
        }
        switchToBlock(endBB);
        return INVALID_LIR_ID;
    }

    uint32_t elseBB = newBlock("if_else");
    uint32_t mergeBB = newBlock("if_merge");
    terminateBranch(condVal, thenBB, elseBB, expr.loc);

    bool reachesMerge = false;
    switchToBlock(thenBB);
    uint32_t thenVal = lowerExpr(*expr.thenBranch);
    if (isCurrentOpen()) {
        if (producesValue && thenVal != INVALID_LIR_ID) {
            LirInst cp;
            cp.op = LirOp::Copy;
            cp.loc = expr.thenBranch->loc;
            cp.dst = res;
            cp.lhs = thenVal;
            emit(std::move(cp));
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }

    switchToBlock(elseBB);
    uint32_t elseVal = lowerExpr(*expr.elseBranch);
    if (isCurrentOpen()) {
        if (producesValue && elseVal != INVALID_LIR_ID) {
            LirInst cp;
            cp.op = LirOp::Copy;
            cp.loc = expr.elseBranch->loc;
            cp.dst = res;
            cp.lhs = elseVal;
            emit(std::move(cp));
        }
        terminateJump(mergeBB, expr.loc);
        reachesMerge = true;
    }

    if (reachesMerge) {
        switchToBlock(mergeBB);
        return res;
    }
    m_curBlock = INVALID_LIR_ID;
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerBlock(const HirExpr& expr) {
    for (const auto& s : expr.stmts) {
        if (!isCurrentOpen()) {
            break;
        }
        lowerStmt(*s);
    }
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    if (expr.tailExpr) {
        return lowerExpr(*expr.tailExpr);
    }
    return INVALID_LIR_ID;
}

uint32_t Lowering::lowerExpr(const HirExpr& expr) {
    if (!isCurrentOpen()) {
        return INVALID_LIR_ID;
    }
    switch (expr.kind) {
    case HirExpr::Kind::IntLit: {
        uint32_t dst = newTemp(m_hir->types.intType(), "");
        LirInst inst;
        inst.op = LirOp::ConstInt;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.immInt = expr.intValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::BoolLit: {
        uint32_t dst = newTemp(m_hir->types.booleanType(), "");
        LirInst inst;
        inst.op = LirOp::ConstBool;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.immBool = expr.boolValue;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::ParamRef:
    case HirExpr::Kind::LocalRef:
        if (expr.symbolId < m_hirLocalMap.size()) {
            return m_hirLocalMap[expr.symbolId];
        }
        return INVALID_LIR_ID;
    case HirExpr::Kind::GlobalRef: {
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst;
        inst.op = LirOp::LoadGlobal;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.targetId = expr.symbolId;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::Unary: {
        uint32_t val = lowerExpr(*expr.operand);
        if (!isCurrentOpen() || val == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        if (expr.unaryOp == UnaryOp::Plus) {
            return val;
        }
        uint32_t dst = newTemp(expr.type, "");
        LirInst inst;
        inst.op = (expr.unaryOp == UnaryOp::Minus) ? LirOp::NegI32 : LirOp::NotBool;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.lhs = val;
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::Binary: {
        if (expr.binaryOp == BinaryOp::And || expr.binaryOp == BinaryOp::Or) {
            return lowerShortCircuit(expr);
        }
        // 严格从左到右求值
        uint32_t l = lowerExpr(*expr.lhs);
        if (!isCurrentOpen() || l == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        uint32_t r = lowerExpr(*expr.rhs);
        if (!isCurrentOpen() || r == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }

        uint32_t dst = newTemp(expr.type, "");
        LirInst inst;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.lhs = l;
        inst.rhs = r;
        switch (expr.binaryOp) {
        case BinaryOp::Add:
            inst.op = LirOp::AddI32;
            break;
        case BinaryOp::Sub:
            inst.op = LirOp::SubI32;
            break;
        case BinaryOp::Mul:
            inst.op = LirOp::MulI32;
            break;
        case BinaryOp::Div:
            inst.op = LirOp::DivI32;
            break;
        case BinaryOp::Rem:
            inst.op = LirOp::RemI32;
            break;
        case BinaryOp::Lt:
            inst.op = LirOp::LtI32;
            break;
        case BinaryOp::Le:
            inst.op = LirOp::LeI32;
            break;
        case BinaryOp::Gt:
            inst.op = LirOp::GtI32;
            break;
        case BinaryOp::Ge:
            inst.op = LirOp::GeI32;
            break;
        case BinaryOp::Eq:
            inst.op = (expr.lhs->type == m_hir->types.booleanType()) ? LirOp::EqBool : LirOp::EqI32;
            break;
        case BinaryOp::Neq:
            inst.op = (expr.lhs->type == m_hir->types.booleanType()) ? LirOp::NeBool : LirOp::NeI32;
            break;
        default:
            break;
        }
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::Call: {
        std::vector<uint32_t> argLocals;
        argLocals.reserve(expr.args.size());
        for (const auto& arg : expr.args) {
            uint32_t v = lowerExpr(*arg);
            if (!isCurrentOpen()) {
                return INVALID_LIR_ID;
            }
            argLocals.push_back(v);
        }
        bool hasResult = expr.type != m_hir->types.unitType() && expr.type != m_hir->types.nothingType();
        uint32_t dst = hasResult ? newTemp(expr.type, "") : INVALID_LIR_ID;
        LirInst inst;
        inst.op = LirOp::Call;
        inst.loc = expr.loc;
        inst.dst = dst;
        inst.targetId = expr.symbolId;
        inst.args = std::move(argLocals);
        emit(std::move(inst));
        return dst;
    }
    case HirExpr::Kind::BuiltinPrintlnInt: {
        uint32_t argLocal = lowerExpr(*expr.args[0]);
        if (!isCurrentOpen() || argLocal == INVALID_LIR_ID) {
            return INVALID_LIR_ID;
        }
        LirInst inst;
        inst.op = LirOp::BuiltinPrintlnInt;
        inst.loc = expr.loc;
        inst.lhs = argLocal;
        emit(std::move(inst));
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::If:
        return lowerIf(expr);
    case HirExpr::Kind::Block:
        return lowerBlock(expr);
    case HirExpr::Kind::Return: {
        if (expr.returnValue) {
            uint32_t v = lowerExpr(*expr.returnValue);
            if (!isCurrentOpen()) {
                return INVALID_LIR_ID;
            }
            bool hasVal = expr.returnValue->type != m_hir->types.unitType() && v != INVALID_LIR_ID;
            terminateReturn(hasVal, v, expr.loc);
        } else {
            terminateReturn(false, INVALID_LIR_ID, expr.loc);
        }
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::Break: {
        if (!m_loopStack.empty()) {
            terminateJump(m_loopStack.back().breakBlock, expr.loc);
        }
        return INVALID_LIR_ID;
    }
    case HirExpr::Kind::Continue: {
        if (!m_loopStack.empty()) {
            terminateJump(m_loopStack.back().continueBlock, expr.loc);
        }
        return INVALID_LIR_ID;
    }
    }
    return INVALID_LIR_ID;
}

LirModule Lowering::lower(const HirModule& hir) {
    m_hir = &hir;
    LirModule mod;
    mod.moduleName = hir.moduleName;
    mod.sourceFile = hir.sourceFile;
    mod.types = hir.types;

    for (const auto& g : hir.globals) {
        mod.globals.push_back(LirGlobal{g.id, g.type, g.name});
    }

    for (size_t fi = 0; fi < hir.functions.size(); ++fi) {
        const auto& hf = hir.functions[fi];
        LirFunction lf;
        lf.id = hf.id;
        lf.name = hf.name;
        lf.returnType = hf.returnType;
        lf.declLine = hf.loc.line;
        if (hf.name == "main" && hf.params.empty()) {
            mod.mainFuncIndex = static_cast<int32_t>(fi);
        }

        m_fn = &lf;
        m_tempCounter = 0;
        m_hirLocalMap.assign(hf.localCount + 1, INVALID_LIR_ID);
        m_loopStack.clear();

        for (size_t pi = 0; pi < hf.params.size(); ++pi) {
            lf.paramTypes.push_back(hf.params[pi].type);
            uint32_t lid = static_cast<uint32_t>(lf.locals.size());
            lf.locals.push_back(LirLocal{lid, hf.params[pi].type, hf.params[pi].name, true});
            if (hf.params[pi].id >= m_hirLocalMap.size()) {
                m_hirLocalMap.resize(hf.params[pi].id + 1, INVALID_LIR_ID);
            }
            m_hirLocalMap[hf.params[pi].id] = lid;
        }

        uint32_t entryBB = newBlock("entry");
        switchToBlock(entryBB);

        if (hf.isExprBody) {
            uint32_t val = lowerExpr(*hf.body);
            if (isCurrentOpen()) {
                bool hasVal = hf.returnType != hir.types.unitType() && hf.returnType != hir.types.nothingType() && val != INVALID_LIR_ID;
                terminateReturn(hasVal, val, hf.loc);
            }
        } else if (hf.body) {
            lowerExpr(*hf.body);
            if (isCurrentOpen()) {
                terminateReturn(false, INVALID_LIR_ID, hf.loc);
            }
        }

        mod.functions.push_back(std::move(lf));
    }

    // 合成顶层变量初始化函数 <init>
    if (!hir.globals.empty()) {
        LirFunction initFn;
        initFn.id = static_cast<uint32_t>(mod.functions.size());
        initFn.name = "<init>";
        initFn.returnType = hir.types.unitType();
        initFn.isInit = true;
        initFn.declLine = 1;

        m_fn = &initFn;
        m_tempCounter = 0;
        m_hirLocalMap.clear();
        m_loopStack.clear();

        uint32_t entryBB = newBlock("entry");
        switchToBlock(entryBB);
        for (const auto& g : hir.globals) {
            if (g.initExpr) {
                uint32_t val = lowerExpr(*g.initExpr);
                if (isCurrentOpen() && val != INVALID_LIR_ID) {
                    LirInst st;
                    st.op = LirOp::StoreGlobal;
                    st.loc = g.loc;
                    st.targetId = g.id;
                    st.lhs = val;
                    emit(std::move(st));
                }
            }
        }
        if (isCurrentOpen()) {
            terminateReturn(false, INVALID_LIR_ID, SourceLoc{1, 1, 0, 0});
        }
        mod.initFuncIndex = static_cast<int32_t>(initFn.id);
        mod.functions.push_back(std::move(initFn));
    }

    m_fn = nullptr;
    m_hir = nullptr;
    return mod;
}

std::string dumpLir(const LirModule& mod) {
    std::ostringstream out;
    out << "module " << mod.moduleName << "\n";
    for (const auto& g : mod.globals) {
        out << "global #" << g.id << " " << g.name << ": " << mod.types.nameOf(g.type) << "\n";
    }
    for (const auto& fn : mod.functions) {
        out << "fn #" << fn.id << " " << fn.name << "(";
        for (size_t i = 0; i < fn.paramTypes.size(); ++i) {
            if (i > 0) {
                out << ", ";
            }
            out << mod.types.nameOf(fn.paramTypes[i]);
        }
        out << "): " << mod.types.nameOf(fn.returnType) << "\n";
        for (const auto& bb : fn.blocks) {
            out << "  " << bb.label << ":\n";
            for (const auto& inst : bb.insts) {
                out << "    ";
                if (inst.dst != INVALID_LIR_ID) {
                    out << "%" << inst.dst << " = ";
                }
                out << opName(inst.op);
                switch (inst.op) {
                case LirOp::ConstInt:
                    out << " " << inst.immInt;
                    break;
                case LirOp::ConstBool:
                    out << " " << (inst.immBool ? "true" : "false");
                    break;
                case LirOp::Copy:
                case LirOp::NegI32:
                case LirOp::NotBool:
                case LirOp::BuiltinPrintlnInt:
                    out << " %" << inst.lhs;
                    break;
                case LirOp::LoadGlobal:
                    out << " @" << inst.targetId;
                    break;
                case LirOp::StoreGlobal:
                    out << " @" << inst.targetId << ", %" << inst.lhs;
                    break;
                case LirOp::Call:
                    out << " fn#" << inst.targetId << "(";
                    for (size_t ai = 0; ai < inst.args.size(); ++ai) {
                        if (ai > 0) {
                            out << ", ";
                        }
                        out << "%" << inst.args[ai];
                    }
                    out << ")";
                    break;
                default:
                    out << " %" << inst.lhs << ", %" << inst.rhs;
                    break;
                }
                out << "\n";
            }
            out << "    ";
            switch (bb.term.kind) {
            case LirTerm::Kind::Jump:
                out << "jmp " << fn.blocks[bb.term.targetTrue].label;
                break;
            case LirTerm::Kind::Branch:
                out << "br %" << bb.term.valueLocal << ", " << fn.blocks[bb.term.targetTrue].label << ", " << fn.blocks[bb.term.targetFalse].label;
                break;
            case LirTerm::Kind::Return:
                out << "ret";
                if (bb.term.hasReturnValue) {
                    out << " %" << bb.term.valueLocal;
                }
                break;
            case LirTerm::Kind::Unreachable:
                out << "unreachable";
                break;
            }
            out << "\n";
        }
    }
    return out.str();
}

} // namespace yk
