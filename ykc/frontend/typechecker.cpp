#include "frontend/typechecker.hpp"

#include <limits>

namespace yk {

TypeChecker::TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag) : m_moduleName(std::move(moduleName)), m_sourceFile(std::move(sourceFile)), m_diag(diag) {}

TypeId TypeChecker::resolveTypeName(const AstTypeName& tn) {
    if (tn.name == "Int") {
        return m_types.intType();
    }
    if (tn.name == "Boolean") {
        return m_types.booleanType();
    }
    if (tn.name == "Unit") {
        return m_types.unitType();
    }
    if (tn.name == "Nothing") {
        return m_types.nothingType();
    }
    if (tn.name != "<invalid>") {
        m_diag.error(tn.loc, "unknown type '" + tn.name + "'");
    }
    return m_types.invalidType();
}

void TypeChecker::pushScope() {
    m_state.scopes.emplace_back();
}

void TypeChecker::popScope() {
    if (!m_state.scopes.empty()) {
        m_state.scopes.pop_back();
    }
}

bool TypeChecker::declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc) {
    if (m_state.scopes.empty() || name == "<invalid>") {
        return false;
    }
    auto& top = m_state.scopes.back();
    if (top.find(name) != top.end()) {
        m_diag.error(loc, "redeclaration of local variable '" + name + "' in the same scope");
        return false;
    }
    top.emplace(name, binding);
    return true;
}

const TypeChecker::LocalBinding* TypeChecker::lookupLocal(const std::string& name) const {
    for (auto it = m_state.scopes.rbegin(); it != m_state.scopes.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return &found->second;
        }
    }
    return nullptr;
}

const TypeChecker::GlobalInfo* TypeChecker::lookupGlobal(const std::string& name) const {
    auto it = m_globals.find(name);
    if (it == m_globals.end()) {
        return nullptr;
    }
    return &it->second;
}

void TypeChecker::collectDeclarations(const AstModule& ast, HirModule& mod) {
    m_ast = &ast;

    for (size_t i = 0; i < ast.globals.size(); ++i) {
        const auto& g = ast.globals[i];
        GlobalInfo info;
        info.id = static_cast<uint32_t>(mod.globals.size());
        info.isVal = g.isVal;
        info.loc = g.loc;
        if (g.hasTypeAnnot) {
            info.type = resolveTypeName(g.typeAnnot);
        } else {
            info.type = m_types.invalidType();
        }
        if (g.name != "<invalid>" && m_globals.find(g.name) != m_globals.end()) {
            m_diag.error(g.loc, "redeclaration of top-level variable '" + g.name + "'");
        } else if (g.name != "<invalid>") {
            m_globals.emplace(g.name, info);
        }
        HirGlobalVar hg;
        hg.id = info.id;
        hg.loc = g.loc;
        hg.isVal = g.isVal;
        hg.name = g.name;
        hg.type = info.type;
        mod.globals.push_back(std::move(hg));
    }

    for (size_t i = 0; i < ast.functions.size(); ++i) {
        const auto& f = ast.functions[i];
        FuncSig sig;
        sig.id = static_cast<uint32_t>(m_funcSigs.size());
        sig.name = f.name;
        sig.loc = f.loc;
        for (const auto& p : f.params) {
            sig.paramTypes.push_back(resolveTypeName(p.type));
        }
        if (f.hasReturnType) {
            sig.returnType = resolveTypeName(f.returnType);
            sig.returnTypeKnown = true;
        } else if (!f.isExprBody) {
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
        } else {
            sig.returnType = m_types.invalidType();
            sig.returnTypeKnown = false;
        }

        if (f.name == "println" && sig.paramTypes.size() == 1 && sig.paramTypes[0] == m_types.intType()) {
            m_diag.error(f.loc, "cannot redeclare built-in function 'println(Int)'");
        }

        // 检查同参数签名重载冲突
        if (f.name != "<invalid>") {
            auto& list = m_funcOverloads[f.name];
            for (uint32_t prevId : list) {
                if (m_funcSigs[prevId].paramTypes == sig.paramTypes) {
                    m_diag.error(f.loc, "conflicting overloads for function '" + f.name + "'");
                    break;
                }
            }
            list.push_back(sig.id);
        }

        if (f.name == "main") {
            if (!f.params.empty()) {
                m_diag.error(f.loc, "'main' must not take any parameters");
            }
            if (sig.returnTypeKnown && sig.returnType != m_types.unitType() && sig.returnType != m_types.intType() && m_types.isValid(sig.returnType)) {
                m_diag.error(f.loc, "'main' must return 'Unit' or 'Int'");
            }
        }

        m_funcSigs.push_back(std::move(sig));
        m_funcAstIndex.push_back(i);

        HirFunction hf;
        hf.id = static_cast<uint32_t>(mod.functions.size());
        hf.loc = f.loc;
        hf.name = f.name;
        for (size_t pi = 0; pi < f.params.size(); ++pi) {
            HirParam hp;
            hp.id = static_cast<uint32_t>(pi);
            hp.loc = f.params[pi].loc;
            hp.name = f.params[pi].name;
            hp.type = m_funcSigs.back().paramTypes[pi];
            hf.params.push_back(std::move(hp));
        }
        hf.returnType = m_funcSigs.back().returnType;
        hf.isExprBody = f.isExprBody;
        mod.functions.push_back(std::move(hf));
    }
}

void TypeChecker::checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, HirModule& mod) {
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    m_state.inGlobalInit = true;

    TypeId annotType = mod.globals[globalId].type;
    if (astGlobal.initExpr) {
        auto initHir = checkExpr(*astGlobal.initExpr, annotType, false);
        TypeId finalType = annotType;
        if (!m_types.isValid(annotType)) {
            finalType = initHir->type;
            if (finalType == m_types.nothingType()) {
                m_diag.error(astGlobal.loc, "cannot infer variable type from 'Nothing'");
                finalType = m_types.invalidType();
            }
        } else if (m_types.isValid(initHir->type) && initHir->type != annotType && initHir->type != m_types.nothingType()) {
            m_diag.error(astGlobal.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
        }
        mod.globals[globalId].type = finalType;
        mod.globals[globalId].initExpr = std::move(initHir);
        auto it = m_globals.find(astGlobal.name);
        if (it != m_globals.end()) {
            it->second.type = finalType;
            it->second.initialized = true;
        }
    }
    m_state = std::move(saved);
}

void TypeChecker::checkFunction(const AstFuncDecl& astFunc, uint32_t funcId, HirModule& mod) {
    if (m_funcChecked[funcId]) {
        return;
    }
    auto& sig = m_funcSigs[funcId];
    if (sig.checking) {
        return;
    }
    sig.checking = true;

    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    pushScope();

    for (size_t i = 0; i < astFunc.params.size(); ++i) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = sig.paramTypes[i];
        if (!declareLocal(astFunc.params[i].name, lb, astFunc.params[i].loc)) {
            // 已有诊断
        }
    }

    m_state.currentReturnType = sig.returnTypeKnown ? sig.returnType : m_types.invalidType();

    if (astFunc.isExprBody) {
        TypeId expected = sig.returnTypeKnown ? sig.returnType : m_types.invalidType();
        auto bodyHir = checkExpr(*astFunc.body, expected, false);
        if (!sig.returnTypeKnown) {
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                sig.returnType = bodyHir->type;
            } else if (bodyHir->type == m_types.nothingType()) {
                m_diag.error(astFunc.loc, "cannot infer return type of expression-body function from 'Nothing'");
                sig.returnType = m_types.invalidType();
            } else {
                sig.returnType = m_types.invalidType();
            }
            sig.returnTypeKnown = true;
            if (astFunc.name == "main" && sig.returnType != m_types.unitType() && sig.returnType != m_types.intType() && m_types.isValid(sig.returnType)) {
                m_diag.error(astFunc.loc, "'main' must return 'Unit' or 'Int'");
            }
        } else if (m_types.isValid(bodyHir->type) && m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType()) {
            if (bodyHir->type != sig.returnType && bodyHir->type != m_types.nothingType()) {
                m_diag.error(astFunc.body->loc, "return type mismatch: expected '" + m_types.nameOf(sig.returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            }
        }
        mod.functions[funcId].returnType = sig.returnType;
        mod.functions[funcId].body = std::move(bodyHir);
    } else if (astFunc.body) {
        auto bodyHir = checkBlock(*astFunc.body, m_types.unitType(), true);
        if (m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType() && sig.returnType != m_types.nothingType()) {
            if (!exprAlwaysDiverges(*bodyHir)) {
                m_diag.error(astFunc.loc, "not all code paths return a value in function '" + astFunc.name + "'");
            }
        }
        mod.functions[funcId].returnType = sig.returnType;
        mod.functions[funcId].body = std::move(bodyHir);
    }

    mod.functions[funcId].localCount = m_state.nextLocalId;
    popScope();
    m_state = std::move(saved);
    sig.checking = false;
    m_funcChecked[funcId] = true;
}

HirModule TypeChecker::check(const AstModule& ast) {
    HirModule mod;
    mod.moduleName = m_moduleName;
    mod.sourceFile = m_sourceFile;
    mod.types = m_types;
    m_hirMod = &mod;

    collectDeclarations(ast, mod);
    m_funcChecked.assign(ast.functions.size(), false);

    // 先检查顶层变量，保证后续函数引用全局时类型已确定
    for (size_t i = 0; i < ast.globals.size(); ++i) {
        checkGlobal(ast.globals[i], static_cast<uint32_t>(i), mod);
    }

    for (size_t i = 0; i < ast.functions.size(); ++i) {
        checkFunction(ast.functions[i], static_cast<uint32_t>(i), mod);
    }

    m_hirMod = nullptr;
    mod.types = m_types;
    return mod;
}

bool TypeChecker::exprAlwaysDiverges(const HirExpr& expr) {
    if (expr.type == INVALID_TYPE_ID) {
        return false;
    }
    switch (expr.kind) {
    case HirExpr::Kind::Return:
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
        return true;
    case HirExpr::Kind::If:
        return expr.thenBranch && expr.elseBranch && exprAlwaysDiverges(*expr.thenBranch) && exprAlwaysDiverges(*expr.elseBranch);
    case HirExpr::Kind::Block:
        for (const auto& s : expr.stmts) {
            if (stmtAlwaysDiverges(*s)) {
                return true;
            }
        }
        return expr.tailExpr && exprAlwaysDiverges(*expr.tailExpr);
    default:
        return false;
    }
}

bool TypeChecker::stmtAlwaysDiverges(const HirStmt& stmt) {
    if (stmt.kind == HirStmt::Kind::Expr && stmt.expr) {
        return exprAlwaysDiverges(*stmt.expr);
    }
    return false;
}

std::unique_ptr<HirStmt> TypeChecker::checkStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;

    switch (stmt.kind) {
    case AstStmt::Kind::VarDecl: {
        out->kind = HirStmt::Kind::VarDecl;
        out->isVal = stmt.isVal;
        out->varName = stmt.varName;
        TypeId annotType = stmt.hasTypeAnnot ? resolveTypeName(stmt.typeAnnot) : m_types.invalidType();
        TypeId finalType = annotType;

        if (stmt.initExpr) {
            auto initHir = checkExpr(*stmt.initExpr, annotType, false);
            if (!m_types.isValid(annotType)) {
                finalType = initHir->type;
                if (finalType == m_types.nothingType()) {
                    m_diag.error(stmt.loc, "cannot infer variable type from 'Nothing'");
                    finalType = m_types.invalidType();
                }
            } else if (m_types.isValid(initHir->type) && initHir->type != annotType && initHir->type != m_types.nothingType()) {
                m_diag.error(stmt.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
            }
            out->value = std::move(initHir);
        }

        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = false;
        lb.isVal = stmt.isVal;
        lb.type = finalType;
        declareLocal(stmt.varName, lb, stmt.loc);
        out->varId = lb.id;
        out->varType = finalType;
        return out;
    }
    case AstStmt::Kind::Assign: {
        out->assignOp = stmt.assignOp;
        if (!stmt.target || stmt.target->kind != AstExpr::Kind::Ident) {
            m_diag.error(stmt.loc, "invalid assignment target");
            if (stmt.value) {
                out->value = checkExpr(*stmt.value, m_types.invalidType(), false);
            }
            return out;
        }
        const std::string& name = stmt.target->name;
        TypeId targetType = m_types.invalidType();
        if (const LocalBinding* lb = lookupLocal(name)) {
            if (lb->isParam) {
                m_diag.error(stmt.target->loc, "cannot reassign function parameter '" + name + "'");
            } else if (lb->isVal) {
                m_diag.error(stmt.target->loc, "'val' variable '" + name + "' cannot be reassigned");
            }
            out->kind = HirStmt::Kind::AssignLocal;
            out->varId = lb->id;
            out->varType = lb->type;
            targetType = lb->type;
        } else if (const GlobalInfo* gb = lookupGlobal(name)) {
            if (gb->isVal) {
                m_diag.error(stmt.target->loc, "'val' variable '" + name + "' cannot be reassigned");
            }
            out->kind = HirStmt::Kind::AssignGlobal;
            out->varId = gb->id;
            out->varType = gb->type;
            targetType = gb->type;
        } else {
            if (name != "<invalid>") {
                m_diag.error(stmt.target->loc, "unresolved identifier '" + name + "'");
            }
            out->kind = HirStmt::Kind::AssignLocal;
        }

        auto rhsHir = checkExpr(*stmt.value, targetType, false);
        if (stmt.assignOp != AssignOp::Assign) {
            if (m_types.isValid(targetType) && targetType != m_types.intType()) {
                m_diag.error(stmt.loc, "compound assignment requires 'Int' operand");
            }
            if (m_types.isValid(rhsHir->type) && rhsHir->type != m_types.intType() && rhsHir->type != m_types.nothingType()) {
                m_diag.error(stmt.value->loc, "type mismatch: expected 'Int', got '" + m_types.nameOf(rhsHir->type) + "'");
            }
        } else {
            if (m_types.isValid(targetType) && m_types.isValid(rhsHir->type) && rhsHir->type != targetType && rhsHir->type != m_types.nothingType()) {
                m_diag.error(stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
            }
        }
        out->value = std::move(rhsHir);
        return out;
    }
    case AstStmt::Kind::While: {
        out->kind = HirStmt::Kind::While;
        out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false);
        if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
            m_diag.error(stmt.cond->loc, "while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
        }
        ++m_state.loopDepth;
        out->body = checkBlock(*stmt.body, m_types.unitType(), true);
        --m_state.loopDepth;
        return out;
    }
    case AstStmt::Kind::Expr:
    default: {
        out->kind = HirStmt::Kind::Expr;
        out->expr = checkExpr(*stmt.expr, m_types.unitType(), true);
        return out;
    }
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Block;
    out->loc = blockExpr.loc;
    pushScope();

    for (const auto& st : blockExpr.stmts) {
        out->stmts.push_back(checkStmt(*st));
    }

    if (blockExpr.tailExpr) {
        out->tailExpr = checkExpr(*blockExpr.tailExpr, expectedType, isStmtPosition);
        out->type = isStmtPosition ? m_types.unitType() : out->tailExpr->type;
    } else {
        out->type = m_types.unitType();
    }

    // 若块中语句必然跳转（如 return / break / continue），块自身类型也是 Nothing
    if (exprAlwaysDiverges(*out)) {
        out->type = m_types.nothingType();
    }

    popScope();
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::IntLit;
        out->loc = expr.loc;
        out->type = m_types.intType();

        if (expr.intSuffix != IntSuffix::None) {
            m_diag.error(expr.loc, "non-Int integer suffixes are not supported yet");
            return out;
        }
        if (expr.intOverflow) {
            m_diag.error(expr.loc, "integer literal out of range for 'Int'");
            return out;
        }

        if (expr.hasNegSign) {
            constexpr uint64_t minAbs = 2147483648ULL;
            if (expr.intMagnitude > minAbs) {
                m_diag.error(expr.loc, "integer literal out of range for 'Int'");
                return out;
            }
            if (expr.intMagnitude == minAbs) {
                out->intValue = std::numeric_limits<int32_t>::min();
            } else {
                out->intValue = -static_cast<int32_t>(expr.intMagnitude);
            }
        } else {
            constexpr uint64_t maxPos = 2147483647ULL;
            if (expr.intMagnitude > maxPos) {
                m_diag.error(expr.loc, "integer literal out of range for 'Int'");
                return out;
            }
            out->intValue = static_cast<int32_t>(expr.intMagnitude);
        }
        return out;
    }
    case AstExpr::Kind::BoolLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::BoolLit;
        out->loc = expr.loc;
        out->type = m_types.booleanType();
        out->boolValue = expr.boolValue;
        return out;
    }
    case AstExpr::Kind::Ident: {
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        if (const LocalBinding* lb = lookupLocal(expr.name)) {
            out->kind = lb->isParam ? HirExpr::Kind::ParamRef : HirExpr::Kind::LocalRef;
            out->symbolId = lb->id;
            out->type = lb->type;
            return out;
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            if (m_state.inGlobalInit && !gb->initialized) {
                m_diag.error(expr.loc, "top-level variable '" + expr.name + "' referenced before initialization");
            }
            out->kind = HirExpr::Kind::GlobalRef;
            out->symbolId = gb->id;
            out->type = gb->type;
            return out;
        }
        if (expr.name != "<invalid>") {
            m_diag.error(expr.loc, "unresolved identifier '" + expr.name + "'");
        }
        out->kind = HirExpr::Kind::LocalRef;
        out->type = m_types.invalidType();
        return out;
    }
    case AstExpr::Kind::Unary: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Unary;
        out->loc = expr.loc;
        out->unaryOp = expr.unaryOp;
        TypeId operandExpected = (expr.unaryOp == UnaryOp::Not) ? m_types.booleanType() : m_types.intType();
        out->operand = checkExpr(*expr.operand, operandExpected, false);
        TypeId opType = out->operand->type;
        if (expr.unaryOp == UnaryOp::Not) {
            if (m_types.isValid(opType) && opType != m_types.booleanType() && opType != m_types.nothingType()) {
                m_diag.error(expr.loc, "operator '!' cannot be applied to '" + m_types.nameOf(opType) + "'");
            }
            out->type = m_types.booleanType();
        } else {
            if (m_types.isValid(opType) && opType != m_types.intType() && opType != m_types.nothingType()) {
                m_diag.error(expr.loc, "unary arithmetic operator cannot be applied to '" + m_types.nameOf(opType) + "'");
            }
            out->type = m_types.intType();
        }
        return out;
    }
    case AstExpr::Kind::Binary: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Binary;
        out->loc = expr.loc;
        out->binaryOp = expr.binaryOp;

        out->lhs = checkExpr(*expr.lhs, m_types.invalidType(), false);
        out->rhs = checkExpr(*expr.rhs, m_types.invalidType(), false);
        TypeId lt = out->lhs->type;
        TypeId rt = out->rhs->type;

        switch (expr.binaryOp) {
        case BinaryOp::Add:
        case BinaryOp::Sub:
        case BinaryOp::Mul:
        case BinaryOp::Div:
        case BinaryOp::Rem:
            if (m_types.isValid(lt) && lt != m_types.intType() && lt != m_types.nothingType()) {
                m_diag.error(expr.lhs->loc, "arithmetic operator requires 'Int', got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(rt) && rt != m_types.intType() && rt != m_types.nothingType()) {
                m_diag.error(expr.rhs->loc, "arithmetic operator requires 'Int', got '" + m_types.nameOf(rt) + "'");
            }
            out->type = m_types.intType();
            break;
        case BinaryOp::Lt:
        case BinaryOp::Le:
        case BinaryOp::Gt:
        case BinaryOp::Ge:
            if (m_types.isValid(lt) && lt != m_types.intType() && lt != m_types.nothingType()) {
                m_diag.error(expr.lhs->loc, "comparison operator requires 'Int', got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(rt) && rt != m_types.intType() && rt != m_types.nothingType()) {
                m_diag.error(expr.rhs->loc, "comparison operator requires 'Int', got '" + m_types.nameOf(rt) + "'");
            }
            out->type = m_types.booleanType();
            break;
        case BinaryOp::Eq:
        case BinaryOp::Neq:
            if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                m_diag.error(expr.loc, "cannot compare '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            out->type = m_types.booleanType();
            break;
        case BinaryOp::And:
        case BinaryOp::Or:
            if (m_types.isValid(lt) && lt != m_types.booleanType() && lt != m_types.nothingType()) {
                m_diag.error(expr.lhs->loc, "logical operator requires 'Boolean', got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(rt) && rt != m_types.booleanType() && rt != m_types.nothingType()) {
                m_diag.error(expr.rhs->loc, "logical operator requires 'Boolean', got '" + m_types.nameOf(rt) + "'");
            }
            out->type = m_types.booleanType();
            break;
        }
        return out;
    }
    case AstExpr::Kind::Call: {
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;

        std::vector<TypeId> argTypes;
        argTypes.reserve(expr.args.size());
        for (const auto& a : expr.args) {
            auto argHir = checkExpr(*a, m_types.invalidType(), false);
            argTypes.push_back(argHir->type);
            out->args.push_back(std::move(argHir));
        }

        // 一二期临时内建 println(Int)
        if (expr.name == "println") {
            if (argTypes.size() != 1) {
                m_diag.error(expr.loc, "'println' expects 1 argument");
            } else if (m_types.isValid(argTypes[0]) && argTypes[0] != m_types.intType() && argTypes[0] != m_types.nothingType()) {
                m_diag.error(expr.args[0]->loc, "'println' currently expects 'Int', got '" + m_types.nameOf(argTypes[0]) + "'");
            }
            out->kind = HirExpr::Kind::BuiltinPrintlnInt;
            out->type = m_types.unitType();
            return out;
        }

        out->kind = HirExpr::Kind::Call;
        auto overIt = m_funcOverloads.find(expr.name);
        if (overIt == m_funcOverloads.end()) {
            if (!expr.name.empty() && expr.name != "<invalid>") {
                m_diag.error(expr.loc, "unresolved function '" + expr.name + "'");
            }
            out->type = m_types.invalidType();
            return out;
        }

        int matchedId = -1;
        bool hasArityMatch = false;
        for (uint32_t candidateId : overIt->second) {
            const auto& sig = m_funcSigs[candidateId];
            if (sig.paramTypes.size() != argTypes.size()) {
                continue;
            }
            hasArityMatch = true;
            bool ok = true;
            for (size_t i = 0; i < argTypes.size(); ++i) {
                if (m_types.isValid(argTypes[i]) && m_types.isValid(sig.paramTypes[i]) && argTypes[i] != sig.paramTypes[i] && argTypes[i] != m_types.nothingType()) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                matchedId = static_cast<int>(candidateId);
                break;
            }
        }

        if (matchedId < 0) {
            if (!hasArityMatch) {
                m_diag.error(expr.loc, "no overload of '" + expr.name + "' takes " + std::to_string(argTypes.size()) + " argument(s)");
            } else {
                m_diag.error(expr.loc, "argument type mismatch in call to '" + expr.name + "'");
            }
            out->type = m_types.invalidType();
            return out;
        }

        auto& matchedSig = m_funcSigs[static_cast<size_t>(matchedId)];
        if (!matchedSig.returnTypeKnown) {
            if (matchedSig.checking) {
                m_diag.error(expr.loc, "recursive call to '" + expr.name + "' requires explicit return type");
                out->type = m_types.invalidType();
            } else {
                checkFunction(m_ast->functions[m_funcAstIndex[static_cast<size_t>(matchedId)]], static_cast<uint32_t>(matchedId), *m_hirMod);
                out->type = matchedSig.returnType;
            }
        } else {
            out->type = matchedSig.returnType;
        }
        out->symbolId = static_cast<uint32_t>(matchedId);
        return out;
    }
    case AstExpr::Kind::If: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::If;
        out->loc = expr.loc;
        out->cond = checkExpr(*expr.cond, m_types.booleanType(), false);
        if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
            m_diag.error(expr.cond->loc, "if condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
        }

        if (!expr.elseBranch) {
            if (!isStmtPosition) {
                m_diag.error(expr.loc, "'if' used as an expression must have an 'else' branch");
            }
            out->thenBranch = checkExpr(*expr.thenBranch, m_types.unitType(), true);
            out->type = m_types.unitType();
            return out;
        }

        out->thenBranch = checkExpr(*expr.thenBranch, expectedType, isStmtPosition);
        out->elseBranch = checkExpr(*expr.elseBranch, expectedType, isStmtPosition);

        if (isStmtPosition) {
            out->type = (exprAlwaysDiverges(*out->thenBranch) && exprAlwaysDiverges(*out->elseBranch)) ? m_types.nothingType() : m_types.unitType();
            return out;
        }

        TypeId tt = out->thenBranch->type;
        TypeId et = out->elseBranch->type;
        if (!m_types.isValid(tt) || !m_types.isValid(et)) {
            out->type = m_types.invalidType();
        } else if (tt == m_types.nothingType()) {
            out->type = et;
        } else if (et == m_types.nothingType()) {
            out->type = tt;
        } else if (tt == et) {
            out->type = tt;
        } else {
            m_diag.error(expr.loc, "incompatible 'if' branch types: '" + m_types.nameOf(tt) + "' and '" + m_types.nameOf(et) + "'");
            out->type = m_types.invalidType();
        }
        return out;
    }
    case AstExpr::Kind::Block:
        return checkBlock(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::Return: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Return;
        out->loc = expr.loc;
        out->type = m_types.nothingType();
        if (m_state.inGlobalInit || (!m_types.isValid(m_state.currentReturnType) && m_state.scopes.empty())) {
            m_diag.error(expr.loc, "'return' is not allowed outside a function");
            return out;
        }
        if (expr.returnValue) {
            out->returnValue = checkExpr(*expr.returnValue, m_state.currentReturnType, false);
            if (m_types.isValid(m_state.currentReturnType)) {
                if (m_state.currentReturnType == m_types.unitType() && out->returnValue->type != m_types.unitType() && out->returnValue->type != m_types.nothingType()) {
                    m_diag.error(expr.loc, "cannot return a value from a 'Unit' function");
                } else if (m_types.isValid(out->returnValue->type) && out->returnValue->type != m_state.currentReturnType && out->returnValue->type != m_types.nothingType()) {
                    m_diag.error(expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(m_state.currentReturnType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
                }
            }
        } else if (m_types.isValid(m_state.currentReturnType) && m_state.currentReturnType != m_types.unitType()) {
            m_diag.error(expr.loc, "missing return value of type '" + m_types.nameOf(m_state.currentReturnType) + "'");
        }
        return out;
    }
    case AstExpr::Kind::Break: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Break;
        out->loc = expr.loc;
        out->type = m_types.nothingType();
        if (m_state.loopDepth <= 0) {
            m_diag.error(expr.loc, "'break' is only allowed inside a loop");
        }
        return out;
    }
    case AstExpr::Kind::Continue: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Continue;
        out->loc = expr.loc;
        out->type = m_types.nothingType();
        if (m_state.loopDepth <= 0) {
            m_diag.error(expr.loc, "'continue' is only allowed inside a loop");
        }
        return out;
    }
    }
    return nullptr;
}

} // namespace yk
