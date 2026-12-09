#include "frontend/typechecker.hpp"

#include <limits>

namespace yk {

bool TypeChecker::exprAlwaysDiverges(const HirExpr& expr) const {
    if (expr.type == INVALID_TYPE_ID) {
        return false;
    }
    if (expr.kind == HirExpr::Kind::IntrinsicPanicStr) {
        return true;
    }
    switch (expr.kind) {
    case HirExpr::Kind::Return:
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
        return true;
    case HirExpr::Kind::If:
        return expr.thenBranch && expr.elseBranch && exprAlwaysDiverges(*expr.thenBranch) && exprAlwaysDiverges(*expr.elseBranch);
    case HirExpr::Kind::When: {
        bool hasElse = false;
        for (const auto& e : expr.whenEntries) {
            if (e.isElse) {
                hasElse = true;
            }
            if (!e.body || !exprAlwaysDiverges(*e.body)) {
                return false;
            }
        }
        return hasElse;
    }
    case HirExpr::Kind::Block:
        for (const auto& s : expr.stmts) {
            if (stmtAlwaysDiverges(*s)) {
                return true;
            }
        }
        return expr.tailExpr && exprAlwaysDiverges(*expr.tailExpr);
    case HirExpr::Kind::Call:
        return expr.type != INVALID_TYPE_ID && expr.symbolId < m_funcSigs.size() && m_funcSigs[expr.symbolId].returnType == m_types.nothingType();
    default:
        return false;
    }
}

bool TypeChecker::stmtAlwaysDiverges(const HirStmt& stmt) const {
    if (stmt.kind == HirStmt::Kind::Expr && stmt.expr) {
        return exprAlwaysDiverges(*stmt.expr);
    }
    return false;
}

bool TypeChecker::isWritableLValue(const AstExpr& expr, std::string& outErrReason) {
    HirLValue dummy;
    // 用浅检查避免对索引表达式重复 typecheck 产生副作用/重复诊断：只检查形态与绑定可变性
    switch (expr.kind) {
    case AstExpr::Kind::This:
        if (!m_types.isValid(m_state.currentStructType)) {
            outErrReason = "'this' is not in scope";
            return false;
        }
        if (!m_state.inStructMutating && !m_state.inStructCtorOrInit) {
            outErrReason = "cannot mutate 'this' in non-mutating method";
            return false;
        }
        return true;
    case AstExpr::Kind::Ident: {
        if (m_state.inStructCtorOrInit && m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                const auto& fInfo = m_types.get(m_state.currentStructType).fields[fit->second];
                if (fInfo.isVal) {
                    outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                return true;
            }
        }
        bool crossed = false;
        uint32_t capId = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossed, &capId)) {
            if (crossed) {
                outErrReason = "local function cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 closures)";
                return false;
            }
            if (lb->isParam && !(expr.name == "this" && m_state.inStructMutating)) {
                outErrReason = "cannot reassign function parameter '" + expr.name + "'";
                return false;
            }
            if (lb->isVal) {
                outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                return false;
            }
            return true;
        }
        if (m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                if (!m_state.inStructMutating && !m_state.inStructCtorOrInit) {
                    outErrReason = "cannot mutate field '" + expr.name + "' in non-mutating method";
                    return false;
                }
                const auto& fInfo = m_types.get(m_state.currentStructType).fields[fit->second];
                if (fInfo.isVal) {
                    outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                return true;
            }
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            if (gb->isVal || gb->isConst) {
                outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                return false;
            }
            return true;
        }
        outErrReason = "unresolved assignment target '" + expr.name + "'";
        return false;
    }
    case AstExpr::Kind::MemberAccess: {
        if (!expr.object || !isWritableLValue(*expr.object, outErrReason)) {
            return false;
        }
        // 字段类型检查时再精确确认 isVal；这里先返回 true，实际由 checkLValue 校验字段存在与 !isVal
        return true;
    }
    case AstExpr::Kind::IndexAccess: {
        if (!expr.object || !isWritableLValue(*expr.object, outErrReason)) {
            return false;
        }
        return true;
    }
    default:
        outErrReason = "cannot mutate temporary or non-lvalue expression";
        return false;
    }
    (void)dummy;
}

bool TypeChecker::checkLValue(const AstExpr& expr, HirLValue& out, bool requireWritable, std::string& outErrReason) {
    out.loc = expr.loc;
    switch (expr.kind) {
    case AstExpr::Kind::This: {
        if (!m_types.isValid(m_state.currentStructType)) {
            outErrReason = "'this' cannot be used outside a struct";
            return false;
        }
        if (requireWritable && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
            outErrReason = "cannot mutate 'this' in non-mutating method";
            return false;
        }
        if (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) {
            out.rootKind = HirLValue::RootKind::Local;
            out.rootId = m_state.ctorSelfLocalId;
        } else {
            out.rootKind = HirLValue::RootKind::This;
            out.rootId = 0;
        }
        out.rootType = m_state.currentStructType;
        return true;
    }
    case AstExpr::Kind::Ident: {
        if (m_state.inStructCtorOrInit && m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                const auto& fInfo = m_types.get(m_state.currentStructType).fields[fit->second];
                if (requireWritable && fInfo.isVal) {
                    outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                out.rootKind = HirLValue::RootKind::Local;
                out.rootId = m_state.ctorSelfLocalId;
                out.rootType = m_state.currentStructType;
                HirLValueStep st;
                st.kind = HirLValueStep::Kind::Field;
                st.loc = expr.loc;
                st.fieldIndex = fit->second;
                st.resultType = fInfo.type;
                out.steps.push_back(std::move(st));
                return true;
            }
        }
        bool crossed = false;
        uint32_t capId = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossed, &capId)) {
            if (crossed) {
                outErrReason = "local function cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 closures)";
                return false;
            }
            if (requireWritable) {
                if (lb->isParam && !(expr.name == "this" && m_state.inStructMutating)) {
                    outErrReason = "cannot reassign function parameter '" + expr.name + "'";
                    return false;
                }
                if (lb->isVal) {
                    outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                    return false;
                }
            }
            out.rootKind = (expr.name == "this" && m_types.isValid(m_state.currentStructType)) ? HirLValue::RootKind::This : HirLValue::RootKind::Local;
            out.rootId = lb->id;
            out.rootType = lb->type;
            return true;
        }
        if (m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                const auto& fInfo = m_types.get(m_state.currentStructType).fields[fit->second];
                if (requireWritable) {
                    if (!m_state.inStructMutating && !m_state.inStructCtorOrInit) {
                        outErrReason = "cannot mutate field '" + expr.name + "' in non-mutating method";
                        return false;
                    }
                    if (fInfo.isVal) {
                        outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                        return false;
                    }
                }
                out.rootKind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
                out.rootId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
                out.rootType = m_state.currentStructType;
                HirLValueStep st;
                st.kind = HirLValueStep::Kind::Field;
                st.loc = expr.loc;
                st.fieldIndex = fit->second;
                st.resultType = fInfo.type;
                out.steps.push_back(std::move(st));
                return true;
            }
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            if (requireWritable && (gb->isVal || gb->isConst)) {
                outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                return false;
            }
            out.rootKind = HirLValue::RootKind::Global;
            out.rootId = gb->id;
            out.rootType = gb->type;
            return true;
        }
        outErrReason = "unresolved identifier '" + expr.name + "'";
        return false;
    }
    case AstExpr::Kind::MemberAccess: {
        if (!expr.object || !checkLValue(*expr.object, out, requireWritable, outErrReason)) {
            return false;
        }
        TypeId baseType = out.steps.empty() ? out.rootType : out.steps.back().resultType;
        if (m_types.get(baseType).kind != TypeKind::Struct) {
            outErrReason = "cannot mutate member '" + expr.name + "' on type '" + m_types.nameOf(baseType) + "'";
            return false;
        }
        const auto& meta = m_structs[baseType];
        auto fit = meta.fieldIndexByName.find(expr.name);
        if (fit == meta.fieldIndexByName.end()) {
            outErrReason = "struct '" + m_types.nameOf(baseType) + "' has no field '" + expr.name + "'";
            return false;
        }
        const auto& fInfo = m_types.get(baseType).fields[fit->second];
        if (requireWritable && fInfo.isVal) {
            outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
            return false;
        }
        HirLValueStep st;
        st.kind = HirLValueStep::Kind::Field;
        st.loc = expr.loc;
        st.fieldIndex = fit->second;
        st.resultType = fInfo.type;
        out.steps.push_back(std::move(st));
        return true;
    }
    case AstExpr::Kind::IndexAccess: {
        if (!expr.object || !checkLValue(*expr.object, out, requireWritable, outErrReason)) {
            return false;
        }
        TypeId baseType = out.steps.empty() ? out.rootType : out.steps.back().resultType;
        if (m_types.get(baseType).kind != TypeKind::InlineArray) {
            outErrReason = "indexing is only supported on InlineArray";
            return false;
        }
        auto idxHir = checkExpr(*expr.indexExpr, m_types.intType(), false);
        if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
            diagError(m_currentFile, expr.indexExpr->loc, "array index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
        }
        HirLValueStep st;
        st.kind = HirLValueStep::Kind::Index;
        st.loc = expr.loc;
        st.indexExpr = std::move(idxHir);
        st.resultType = m_types.get(baseType).elemType;
        out.steps.push_back(std::move(st));
        return true;
    }
    default:
        outErrReason = "invalid assignment target";
        return false;
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx) {
    // 为默认参数提供极简参数上下文：允许引用前面声明的参数及全局常量/函数
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    pushScope();
    for (size_t i = 0; i < maxParamIdx && i < paramNames.size(); ++i) {
        LocalBinding lb;
        lb.id = static_cast<uint32_t>(i);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = paramTypes[i];
        declareLocal(paramNames[i], lb, expr.loc);
    }
    auto res = checkExpr(expr, expectedType, false);
    // 把 ParamRef 转为 CallArgParamRef 供调用点读取对应参数槽
    auto rewrite = [&](auto& self, HirExpr* node) -> void {
        if (node == nullptr) {
            return;
        }
        if (node->kind == HirExpr::Kind::ParamRef) {
            node->kind = HirExpr::Kind::CallArgParamRef;
        }
        self(self, node->object.get());
        self(self, node->indexExpr.get());
        self(self, node->operand.get());
        self(self, node->lhs.get());
        self(self, node->rhs.get());
        self(self, node->cond.get());
        self(self, node->thenBranch.get());
        self(self, node->elseBranch.get());
        self(self, node->returnValue.get());
        for (auto& a : node->callArgs) {
            self(self, a.value.get());
        }
        for (auto& e : node->templateExprs) {
            self(self, e.get());
        }
        for (auto& e : node->arrayElems) {
            self(self, e.get());
        }
    };
    rewrite(rewrite, res.get());
    popScope();
    m_state = std::move(saved);
    return res;
}

std::unique_ptr<HirExpr> TypeChecker::cloneWithParamSubstitution(const AstExpr& defaultAst, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames) {
    return checkDefaultExprImpl(defaultAst, expectedType, paramTypes, paramNames, paramTypes.size());
}

int TypeChecker::matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArg>& callArgs, const std::vector<TypeId>* precheckedArgTypes, uint32_t& outMatchedId, std::vector<uint32_t>& outEvalOrderParamIdx,
                               const SourceLoc& callLoc, const std::string& funcDisplayName) {
    struct CandFit {
        uint32_t id = 0;
        int score = 0;
        int defaultsUsed = 0;
        std::vector<uint32_t> paramMap;
    };

    std::vector<CandFit> shapeMatches;
    for (uint32_t cid : candidates) {
        const auto& sig = m_funcSigs[cid];
        size_t paramOffset = sig.isStructMethod ? 1u : 0u;
        size_t userParamCount = sig.paramTypes.size() - paramOffset;
        std::vector<bool> assigned(userParamCount, false);
        std::vector<uint32_t> pmap;
        pmap.reserve(callArgs.size());

        bool ok = true;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            const auto& ca = callArgs[ai];
            if (ca.name.empty()) {
                if (ai >= userParamCount || assigned[ai]) {
                    ok = false;
                    break;
                }
                assigned[ai] = true;
                pmap.push_back(static_cast<uint32_t>(paramOffset + ai));
            } else {
                size_t found = userParamCount;
                for (size_t pi = 0; pi < userParamCount; ++pi) {
                    if (sig.paramNames[paramOffset + pi] == ca.name) {
                        found = pi;
                        break;
                    }
                }
                if (found >= userParamCount || assigned[found]) {
                    ok = false;
                    break;
                }
                assigned[found] = true;
                pmap.push_back(static_cast<uint32_t>(paramOffset + found));
            }
        }
        if (!ok) {
            continue;
        }
        int defaultsUsed = 0;
        for (size_t pi = 0; pi < userParamCount; ++pi) {
            if (!assigned[pi]) {
                if (sig.paramDefaults[paramOffset + pi] == nullptr) {
                    ok = false;
                    break;
                }
                ++defaultsUsed;
            }
        }
        if (ok) {
            shapeMatches.push_back(CandFit{cid, 0, defaultsUsed, std::move(pmap)});
        }
    }

    if (shapeMatches.empty()) {
        diagError(m_currentFile, callLoc, "no overload of '" + funcDisplayName + "' matches the provided arguments");
        return -1;
    }

    if (shapeMatches.size() == 1 && precheckedArgTypes == nullptr) {
        outMatchedId = shapeMatches[0].id;
        outEvalOrderParamIdx = std::move(shapeMatches[0].paramMap);
        return 0;
    }

    // 多个候选或已预检：对实参做类型适配打分
    std::vector<TypeId> localPrechecked;
    if (precheckedArgTypes == nullptr) {
        localPrechecked.resize(callArgs.size(), INVALID_TYPE_ID);
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            const auto& v = callArgs[ai].value;
            if (v && v->kind != AstExpr::Kind::IntLit && v->kind != AstExpr::Kind::FloatLit) {
                auto tmpHir = checkExpr(*v, INVALID_TYPE_ID, false);
                localPrechecked[ai] = tmpHir->type;
            }
        }
        precheckedArgTypes = &localPrechecked;
    }

    std::vector<CandFit> typeMatches;
    for (auto& cand : shapeMatches) {
        const auto& sig = m_funcSigs[cand.id];
        bool ok = true;
        int totalScore = 0;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            TypeId expected = sig.paramTypes[cand.paramMap[ai]];
            const AstExpr& argAst = *callArgs[ai].value;
            if (argAst.kind == AstExpr::Kind::IntLit || argAst.kind == AstExpr::Kind::FloatLit) {
                uint64_t dummyBits = 0;
                std::string dummyErr;
                if (!checkLiteralFitsType(argAst, expected, dummyBits, dummyErr)) {
                    ok = false;
                    break;
                }
                totalScore += scoreLiteralSpecificity(argAst, expected);
            } else {
                TypeId at = (*precheckedArgTypes)[ai];
                if (m_types.isValid(at) && m_types.isValid(expected) && at != expected && at != m_types.nothingType()) {
                    ok = false;
                    break;
                }
                totalScore += 10;
            }
        }
        if (ok) {
            cand.score = totalScore - cand.defaultsUsed;
            typeMatches.push_back(cand);
        }
    }

    if (typeMatches.empty()) {
        diagError(m_currentFile, callLoc, "argument type mismatch in call to '" + funcDisplayName + "'");
        return -1;
    }

    int bestScore = typeMatches[0].score;
    for (size_t i = 1; i < typeMatches.size(); ++i) {
        if (typeMatches[i].score > bestScore) {
            bestScore = typeMatches[i].score;
        }
    }
    std::vector<CandFit> bests;
    for (const auto& c : typeMatches) {
        if (c.score == bestScore) {
            bests.push_back(c);
        }
    }
    if (bests.size() > 1) {
        diagError(m_currentFile, callLoc, "overload resolution ambiguity for '" + funcDisplayName + "'");
        return -1;
    }

    outMatchedId = bests[0].id;
    outEvalOrderParamIdx = std::move(bests[0].paramMap);
    return 0;
}

std::vector<HirCallArgInit> TypeChecker::checkAndOrderCallArgs(const std::vector<AstCallArg>& callArgs, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, const std::vector<const AstExpr*>& paramDefaults,
                                                               bool isMethod) {
    size_t paramOffset = isMethod ? 1u : 0u;
    size_t userCount = paramTypes.size() - paramOffset;
    std::vector<bool> provided(userCount, false);
    std::vector<HirCallArgInit> result;
    result.reserve(userCount);

    for (size_t ai = 0; ai < callArgs.size(); ++ai) {
        const auto& ca = callArgs[ai];
        size_t targetPi = ai;
        if (!ca.name.empty()) {
            targetPi = userCount;
            for (size_t pi = 0; pi < userCount; ++pi) {
                if (paramNames[paramOffset + pi] == ca.name) {
                    targetPi = pi;
                    break;
                }
            }
        }
        if (targetPi >= userCount) {
            continue;
        }
        provided[targetPi] = true;
        TypeId expected = paramTypes[paramOffset + targetPi];
        auto valHir = checkExpr(*ca.value, expected, false);
        if (m_types.isValid(expected) && m_types.isValid(valHir->type) && valHir->type != expected && valHir->type != m_types.nothingType()) {
            diagError(m_currentFile, ca.loc, "argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(valHir->type) + "'");
        }
        result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + targetPi), std::move(valHir)});
    }

    for (size_t pi = 0; pi < userCount; ++pi) {
        if (!provided[pi] && paramDefaults[paramOffset + pi] != nullptr) {
            TypeId expected = paramTypes[paramOffset + pi];
            auto defHir = checkDefaultExprImpl(*paramDefaults[paramOffset + pi], expected, paramTypes, paramNames, paramOffset + pi);
            if (m_types.isValid(expected) && m_types.isValid(defHir->type) && defHir->type != expected && defHir->type != m_types.nothingType()) {
                diagError(m_currentFile, paramDefaults[paramOffset + pi]->loc, "default argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(defHir->type) + "'");
            }
            result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + pi), std::move(defHir), true});
        }
    }
    return result;
}

std::unique_ptr<HirStmt> TypeChecker::checkLocalFuncStmt(const AstFuncDecl& decl) {
    auto out = std::make_unique<HirStmt>();
    out->kind = HirStmt::Kind::LocalFunc;
    out->loc = decl.loc;

    if (decl.isMutating || decl.isInfix) {
        diagError(m_currentFile, decl.loc, "local function cannot be marked 'mutating' or 'infix'");
    }

    uint32_t lfId = m_nextLocalFuncId++;
    auto lf = std::make_unique<LocalFuncInfo>();
    lf->id = lfId;
    lf->name = decl.name;
    lf->barrierScopeDepth = m_state.scopes.size();

    auto hirFn = std::make_unique<HirFunction>();
    hirFn->id = lfId;
    hirFn->loc = decl.loc;
    hirFn->sourceFile = m_currentFile;
    hirFn->name = decl.name;
    hirFn->isExprBody = decl.isExprBody;

    for (size_t pi = 0; pi < decl.params.size(); ++pi) {
        TypeId pt = resolveTypeName(decl.params[pi].type, m_currentFile);
        lf->paramNames.push_back(decl.params[pi].name);
        lf->paramTypes.push_back(pt);
        lf->paramDefaults.push_back(decl.params[pi].defaultValue.get());
        hirFn->params.push_back(HirParam{static_cast<uint32_t>(pi), decl.params[pi].loc, decl.params[pi].name, pt});
    }
    lf->nextLocalId = static_cast<uint32_t>(decl.params.size());

    if (decl.hasReturnType) {
        lf->returnType = resolveTypeName(decl.returnType, m_currentFile);
        lf->returnTypeKnown = true;
    } else if (!decl.isExprBody) {
        lf->returnType = m_types.unitType();
        lf->returnTypeKnown = true;
    }
    hirFn->returnType = lf->returnType;
    lf->hirFunc = hirFn.get();

    // 注册进当前词法局部函数表（支持自我递归调用）
    if (!m_state.localFuncScopes.empty() && decl.name != "<invalid>") {
        auto& scopeMap = m_state.localFuncScopes.back();
        auto& list = scopeMap[decl.name];
        for (uint32_t prevId : list) {
            if (m_localFuncs[prevId]->paramTypes == lf->paramTypes) {
                diagError(m_currentFile, decl.loc, "conflicting overloads for local function '" + decl.name + "'");
                break;
            }
        }
        list.push_back(lfId);
    }

    // 推入局部函数栈帧并检查函数体
    LocalFuncInfo* lfPtr = lf.get();
    if (lfId >= m_localFuncs.size()) {
        m_localFuncs.resize(lfId + 1);
    }
    m_localFuncs[lfId] = std::move(lf);

    TypeId savedRet = m_state.currentReturnType;
    auto savedLoops = std::move(m_state.loops);
    int savedDefer = m_state.deferDepth;
    auto savedDeferBases = std::move(m_state.deferLoopBases);
    bool savedInCtor = m_state.inStructCtorOrInit;
    bool savedMut = m_state.inStructMutating;
    TypeId savedStruct = m_state.currentStructType;

    m_state.loops.clear();
    m_state.deferDepth = 0;
    m_state.deferLoopBases.clear();
    m_state.inStructCtorOrInit = false;
    m_state.inStructMutating = false;
    m_state.currentStructType = INVALID_TYPE_ID;
    m_state.activeLocalFuncs.push_back(ActiveLocalFuncCtx{lfId, lfPtr->barrierScopeDepth});
    m_state.currentReturnType = lfPtr->returnTypeKnown ? lfPtr->returnType : m_types.invalidType();

    pushScope();
    for (size_t pi = 0; pi < decl.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = static_cast<uint32_t>(pi);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = lfPtr->paramTypes[pi];
        declareLocal(decl.params[pi].name, lb, decl.params[pi].loc);
    }

    if (decl.isExprBody && decl.body) {
        TypeId expected = lfPtr->returnTypeKnown ? lfPtr->returnType : INVALID_TYPE_ID;
        auto bodyHir = checkExpr(*decl.body, expected, false);
        if (!lfPtr->returnTypeKnown) {
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                lfPtr->returnType = bodyHir->type;
            } else if (bodyHir->type == m_types.nothingType()) {
                diagError(m_currentFile, decl.loc, "cannot infer return type of local function from 'Nothing'");
            }
            lfPtr->returnTypeKnown = true;
        } else if (m_types.isValid(bodyHir->type) && m_types.isValid(lfPtr->returnType) && lfPtr->returnType != m_types.unitType()) {
            if (bodyHir->type != lfPtr->returnType && bodyHir->type != m_types.nothingType()) {
                diagError(m_currentFile, decl.body->loc, "return type mismatch: expected '" + m_types.nameOf(lfPtr->returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            }
        }
        hirFn->returnType = lfPtr->returnType;
        hirFn->body = std::move(bodyHir);
    } else if (decl.body) {
        auto bodyHir = checkBlock(*decl.body, m_types.unitType(), true);
        if (m_types.isValid(lfPtr->returnType) && lfPtr->returnType != m_types.unitType() && lfPtr->returnType != m_types.nothingType()) {
            if (!exprAlwaysDiverges(*bodyHir)) {
                diagError(m_currentFile, decl.loc, "not all code paths return a value in local function '" + decl.name + "'");
            }
        }
        hirFn->returnType = lfPtr->returnType;
        hirFn->body = std::move(bodyHir);
    }

    popScope();
    m_state.activeLocalFuncs.pop_back();
    m_state.currentReturnType = savedRet;
    m_state.loops = std::move(savedLoops);
    m_state.deferDepth = savedDefer;
    m_state.deferLoopBases = std::move(savedDeferBases);
    m_state.inStructCtorOrInit = savedInCtor;
    m_state.inStructMutating = savedMut;
    m_state.currentStructType = savedStruct;

    hirFn->localCount = lfPtr->nextLocalId;
    lfPtr->hirFunc = nullptr;
    out->localFunc = std::move(hirFn);
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;

    switch (stmt.kind) {
    case AstStmt::Kind::VarDecl: {
        out->kind = HirStmt::Kind::VarDecl;
        out->isVal = stmt.isVal;
        out->varName = stmt.varName;
        TypeId annotType = stmt.hasTypeAnnot ? resolveTypeName(stmt.typeAnnot, m_currentFile) : m_types.invalidType();
        TypeId finalType = annotType;

        if (stmt.initExpr) {
            auto initHir = checkExpr(*stmt.initExpr, annotType, false);
            if (!m_types.isValid(annotType)) {
                finalType = initHir->type;
                if (finalType == m_types.nothingType()) {
                    diagError(m_currentFile, stmt.loc, "cannot infer variable type from 'Nothing'");
                    finalType = m_types.invalidType();
                }
            } else if (m_types.isValid(initHir->type) && initHir->type != annotType && initHir->type != m_types.nothingType()) {
                diagError(m_currentFile, stmt.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
            }
            out->value = std::move(initHir);
        }

        LocalBinding lb;
        lb.id = allocLocalId();
        lb.isParam = false;
        lb.isVal = stmt.isVal;
        lb.type = finalType;
        declareLocal(stmt.varName, lb, stmt.loc);
        out->varId = lb.id;
        out->varType = finalType;
        return out;
    }
    case AstStmt::Kind::DestructureDecl: {
        out->kind = HirStmt::Kind::DestructureDecl;
        out->isVal = stmt.isVal;
        out->value = checkExpr(*stmt.initExpr, INVALID_TYPE_ID, false);
        TypeId srcType = out->value->type;

        for (size_t i = 0; i < stmt.destructureItems.size(); ++i) {
            const auto& item = stmt.destructureItems[i];
            HirDestructureBinding hb;
            hb.loc = item.loc;
            hb.varName = item.name;
            hb.isWildcard = item.isWildcard;
            TypeId annot = item.hasTypeAnnot ? resolveTypeName(item.typeAnnot, m_currentFile) : INVALID_TYPE_ID;

            if (m_types.isValid(srcType) && m_types.get(srcType).kind == TypeKind::Struct) {
                std::string compName = "component" + std::to_string(i + 1);
                const auto& meta = m_structs[srcType];
                auto mit = meta.methodOverloads.find(compName);
                uint32_t matchedComp = INVALID_LIR_ID;
                if (mit != meta.methodOverloads.end()) {
                    for (uint32_t mid : mit->second) {
                        if (m_funcSigs[mid].paramTypes.size() == 1) {
                            matchedComp = mid;
                            break;
                        }
                    }
                }
                if (matchedComp == INVALID_LIR_ID) {
                    diagError(m_currentFile, item.loc, "type '" + m_types.nameOf(srcType) + "' has no '" + compName + "()' for destructuring");
                } else {
                    if (!m_funcChecked[matchedComp] && m_funcSigs[matchedComp].astDecl != nullptr) {
                        checkFunction(matchedComp, *m_hirMod);
                    }
                    hb.componentFuncId = matchedComp;
                    hb.varType = m_funcSigs[matchedComp].returnType;
                }
            } else if (m_types.isValid(srcType)) {
                diagError(m_currentFile, stmt.loc, "destructuring requires a struct providing 'componentN()' (got '" + m_types.nameOf(srcType) + "')");
            }

            if (m_types.isValid(annot) && m_types.isValid(hb.varType) && annot != hb.varType) {
                diagError(m_currentFile, item.loc, "destructuring type mismatch: expected '" + m_types.nameOf(annot) + "', got '" + m_types.nameOf(hb.varType) + "'");
            }
            if (!item.isWildcard) {
                LocalBinding lb;
                lb.id = allocLocalId();
                lb.isParam = false;
                lb.isVal = stmt.isVal;
                lb.type = m_types.isValid(annot) ? annot : hb.varType;
                declareLocal(item.name, lb, item.loc);
                hb.varId = lb.id;
            }
            out->destructureItems.push_back(std::move(hb));
        }
        return out;
    }
    case AstStmt::Kind::Assign: {
        out->kind = HirStmt::Kind::Assign;
        out->assignOp = stmt.assignOp;
        std::string errReason;
        if (!stmt.target || !checkLValue(*stmt.target, out->lvalue, true, errReason)) {
            diagError(m_currentFile, stmt.loc, errReason.empty() ? "invalid assignment target" : errReason);
            if (stmt.value) {
                out->value = checkExpr(*stmt.value, INVALID_TYPE_ID, false);
            }
            return out;
        }
        if (out->lvalue.rootKind == HirLValue::RootKind::This && out->lvalue.steps.empty()) {
            diagError(m_currentFile, stmt.loc, "cannot reassign 'this' directly");
        }
        TypeId targetType = out->lvalue.steps.empty() ? out->lvalue.rootType : out->lvalue.steps.back().resultType;
        out->varType = targetType;

        auto rhsHir = checkExpr(*stmt.value, targetType, false);
        if (stmt.assignOp != AssignOp::Assign) {
            if (m_types.isValid(targetType) && !m_types.isNumeric(targetType)) {
                diagError(m_currentFile, stmt.loc, "compound assignment requires numeric operand, got '" + m_types.nameOf(targetType) + "'");
            }
            if (m_types.isValid(rhsHir->type) && m_types.isValid(targetType) && rhsHir->type != targetType && rhsHir->type != m_types.nothingType()) {
                diagError(m_currentFile, stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
            }
        } else {
            if (m_types.isValid(targetType) && m_types.isValid(rhsHir->type) && rhsHir->type != targetType && rhsHir->type != m_types.nothingType()) {
                diagError(m_currentFile, stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
            }
        }
        out->value = std::move(rhsHir);
        return out;
    }
    case AstStmt::Kind::IncDec: {
        out->kind = HirStmt::Kind::IncDec;
        out->isIncrement = stmt.isIncrement;
        std::string errReason;
        if (!stmt.target || !checkLValue(*stmt.target, out->lvalue, true, errReason)) {
            diagError(m_currentFile, stmt.loc, errReason.empty() ? "invalid increment/decrement target" : errReason);
            return out;
        }
        if (out->lvalue.rootKind == HirLValue::RootKind::This && out->lvalue.steps.empty()) {
            diagError(m_currentFile, stmt.loc, "cannot increment/decrement 'this' directly");
        }
        TypeId targetType = out->lvalue.steps.empty() ? out->lvalue.rootType : out->lvalue.steps.back().resultType;
        out->varType = targetType;
        if (m_types.isValid(targetType) && !m_types.isNumeric(targetType) && targetType != m_types.charType()) {
            diagError(m_currentFile, stmt.loc, "'++'/'--' requires numeric or 'Char' operand, got '" + m_types.nameOf(targetType) + "'");
        }
        return out;
    }
    case AstStmt::Kind::While: {
        out->kind = HirStmt::Kind::While;
        out->loopId = nextLoopId();
        out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false);
        if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
            diagError(m_currentFile, stmt.cond->loc, "while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
        }
        m_state.loops.push_back(LoopCtx{out->loopId, stmt.label});
        out->body = checkBlock(*stmt.body, m_types.unitType(), true);
        m_state.loops.pop_back();
        return out;
    }
    case AstStmt::Kind::DoWhile: {
        out->kind = HirStmt::Kind::DoWhile;
        out->loopId = nextLoopId();
        m_state.loops.push_back(LoopCtx{out->loopId, stmt.label});

        // LANG 7.3：do-while 循环体作用域延续至 while(cond) 求值完毕
        pushScope();
        auto bodyHir = std::make_unique<HirExpr>();
        bodyHir->kind = HirExpr::Kind::Block;
        bodyHir->loc = stmt.body->loc;
        bodyHir->type = m_types.unitType();
        for (const auto& s : stmt.body->stmts) {
            bodyHir->stmts.push_back(checkStmt(*s));
        }
        if (stmt.body->tailExpr) {
            bodyHir->tailExpr = checkExpr(*stmt.body->tailExpr, m_types.unitType(), true);
        }
        out->body = std::move(bodyHir);
        out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false);
        if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
            diagError(m_currentFile, stmt.cond->loc, "do-while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
        }
        popScope();
        m_state.loops.pop_back();
        return out;
    }
    case AstStmt::Kind::For: {
        out->kind = HirStmt::Kind::For;
        out->loopId = nextLoopId();
        out->forIsDestructure = stmt.forIsDestructure;
        out->iterable = checkExpr(*stmt.iterable, INVALID_TYPE_ID, false);
        TypeId iterType = out->iterable->type;
        TypeId elemType = INVALID_TYPE_ID;

        if (m_types.isValid(iterType)) {
            TypeKind k = m_types.get(iterType).kind;
            if (k == TypeKind::Range || k == TypeKind::InlineArray) {
                elemType = m_types.get(iterType).elemType;
            } else if (k == TypeKind::String) {
                elemType = m_types.charType();
            } else {
                diagError(m_currentFile, stmt.iterable->loc, "type '" + m_types.nameOf(iterType) + "' is not iterable in 'for' loop");
            }
        }
        out->forElemType = elemType;

        m_state.loops.push_back(LoopCtx{out->loopId, stmt.label});
        pushScope();
        if (!stmt.forIsDestructure) {
            TypeId annot = stmt.hasTypeAnnot ? resolveTypeName(stmt.typeAnnot, m_currentFile) : INVALID_TYPE_ID;
            if (m_types.isValid(annot) && m_types.isValid(elemType) && annot != elemType) {
                diagError(m_currentFile, stmt.loc, "loop variable type mismatch: expected '" + m_types.nameOf(annot) + "', got '" + m_types.nameOf(elemType) + "'");
            }
            LocalBinding lb;
            lb.id = allocLocalId();
            lb.isParam = false;
            lb.isVal = true;
            lb.type = m_types.isValid(annot) ? annot : elemType;
            declareLocal(stmt.varName, lb, stmt.loc);
            out->varId = lb.id;
            out->varName = stmt.varName;
            out->varType = lb.type;
        } else {
            for (size_t i = 0; i < stmt.destructureItems.size(); ++i) {
                const auto& item = stmt.destructureItems[i];
                HirDestructureBinding hb;
                hb.loc = item.loc;
                hb.varName = item.name;
                hb.isWildcard = item.isWildcard;
                TypeId annot = item.hasTypeAnnot ? resolveTypeName(item.typeAnnot, m_currentFile) : INVALID_TYPE_ID;
                if (m_types.isValid(elemType) && m_types.get(elemType).kind == TypeKind::Struct) {
                    std::string compName = "component" + std::to_string(i + 1);
                    const auto& meta = m_structs[elemType];
                    auto mit = meta.methodOverloads.find(compName);
                    uint32_t matchedComp = INVALID_LIR_ID;
                    if (mit != meta.methodOverloads.end()) {
                        for (uint32_t mid : mit->second) {
                            if (m_funcSigs[mid].paramTypes.size() == 1) {
                                matchedComp = mid;
                                break;
                            }
                        }
                    }
                    if (matchedComp != INVALID_LIR_ID) {
                        if (!m_funcChecked[matchedComp] && m_funcSigs[matchedComp].astDecl != nullptr) {
                            checkFunction(matchedComp, *m_hirMod);
                        }
                        hb.componentFuncId = matchedComp;
                        hb.varType = m_funcSigs[matchedComp].returnType;
                    } else {
                        diagError(m_currentFile, item.loc, "type '" + m_types.nameOf(elemType) + "' has no '" + compName + "()' for destructuring");
                    }
                } else if (m_types.isValid(elemType)) {
                    diagError(m_currentFile, stmt.loc, "destructuring loop requires struct element type");
                }
                if (m_types.isValid(annot) && m_types.isValid(hb.varType) && annot != hb.varType) {
                    diagError(m_currentFile, item.loc, "loop variable type mismatch");
                }
                if (!item.isWildcard) {
                    LocalBinding lb;
                    lb.id = allocLocalId();
                    lb.isParam = false;
                    lb.isVal = true;
                    lb.type = m_types.isValid(annot) ? annot : hb.varType;
                    declareLocal(item.name, lb, item.loc);
                    hb.varId = lb.id;
                }
                out->destructureItems.push_back(std::move(hb));
            }
        }

        // 在同一作用域内检查块体（不额外套作用域或直接 checkBlock 亦可）
        out->body = checkBlock(*stmt.body, m_types.unitType(), true);
        popScope();
        m_state.loops.pop_back();
        return out;
    }
    case AstStmt::Kind::Defer: {
        out->kind = HirStmt::Kind::Defer;
        ++m_state.deferDepth;
        m_state.deferLoopBases.push_back(m_state.loops.size());
        out->body = checkBlock(*stmt.body, m_types.unitType(), true);
        m_state.deferLoopBases.pop_back();
        --m_state.deferDepth;
        return out;
    }
    case AstStmt::Kind::LocalFunc:
        return checkLocalFuncStmt(*stmt.localFunc);
    case AstStmt::Kind::Expr:
    default:
        out->kind = HirStmt::Kind::Expr;
        out->expr = checkExpr(*stmt.expr, m_types.unitType(), true);
        return out;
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

    if (exprAlwaysDiverges(*out)) {
        out->type = m_types.nothingType();
    }

    popScope();
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkWhenExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::When;
    out->loc = expr.loc;
    out->hasWhenSubject = expr.hasWhenSubject;
    out->hasWhenSubjectVal = expr.hasWhenSubjectVal;

    pushScope();
    TypeId subjType = m_types.booleanType();
    if (expr.hasWhenSubject) {
        out->whenSubject = checkExpr(*expr.whenSubject, INVALID_TYPE_ID, false);
        subjType = out->whenSubject->type;
        if (expr.hasWhenSubjectVal) {
            LocalBinding lb;
            lb.id = allocLocalId();
            lb.isParam = false;
            lb.isVal = true;
            lb.type = subjType;
            declareLocal(expr.whenSubjectValName, lb, expr.loc);
            out->whenSubjectLocalId = lb.id;
        }
    }

    bool hasElse = false;
    bool sawTrue = false;
    bool sawFalse = false;
    TypeId resultType = INVALID_TYPE_ID;

    for (size_t ei = 0; ei < expr.whenEntries.size(); ++ei) {
        const auto& ae = expr.whenEntries[ei];
        HirWhenEntry he;
        he.loc = ae.loc;
        he.isElse = ae.isElse;
        if (ae.isElse) {
            hasElse = true;
            if (ei + 1 < expr.whenEntries.size()) {
                diagError(m_currentFile, ae.loc, "'else' branch must be the last branch in 'when'");
            }
        } else {
            for (const auto& ac : ae.conditions) {
                HirWhenCondition hc;
                hc.loc = ac.loc;
                if (ac.kind == AstWhenCondition::Kind::Expr) {
                    hc.kind = HirWhenCondition::Kind::Expr;
                    if (expr.hasWhenSubject) {
                        hc.expr = checkExpr(*ac.expr, subjType, false);
                        if (m_types.isValid(subjType) && m_types.isValid(hc.expr->type) && hc.expr->type != subjType && hc.expr->type != m_types.nothingType()) {
                            diagError(m_currentFile, ac.loc, "incompatible condition type in 'when': expected '" + m_types.nameOf(subjType) + "', got '" + m_types.nameOf(hc.expr->type) + "'");
                        }
                        if (subjType == m_types.booleanType() && hc.expr->kind == HirExpr::Kind::BoolLit) {
                            if (hc.expr->boolValue) {
                                sawTrue = true;
                            } else {
                                sawFalse = true;
                            }
                        }
                    } else {
                        hc.expr = checkExpr(*ac.expr, m_types.booleanType(), false);
                        if (m_types.isValid(hc.expr->type) && hc.expr->type != m_types.booleanType() && hc.expr->type != m_types.nothingType()) {
                            diagError(m_currentFile, ac.loc, "'when' condition must have type 'Boolean', got '" + m_types.nameOf(hc.expr->type) + "'");
                        }
                    }
                } else {
                    if (!expr.hasWhenSubject) {
                        diagError(m_currentFile, ac.loc, "'in'/'!in' branch condition requires a 'when' subject");
                    }
                    hc.kind = (ac.kind == AstWhenCondition::Kind::InRange) ? HirWhenCondition::Kind::InRange : HirWhenCondition::Kind::NotInRange;
                    TypeId expRange = m_types.isValid(subjType) ? m_types.internRange(subjType) : INVALID_TYPE_ID;
                    hc.expr = checkExpr(*ac.expr, expRange, false);
                    TypeId rt = hc.expr->type;
                    if (m_types.isValid(rt)) {
                        TypeKind rk = m_types.get(rt).kind;
                        if ((rk != TypeKind::Range && rk != TypeKind::InlineArray) || (m_types.isValid(subjType) && m_types.get(rt).elemType != subjType)) {
                            diagError(m_currentFile, ac.loc, "range/container element type does not match 'when' subject type '" + m_types.nameOf(subjType) + "'");
                        }
                    }
                }
                he.conditions.push_back(std::move(hc));
            }
        }

        he.body = checkExpr(*ae.body, expectedType, isStmtPosition);
        if (!isStmtPosition) {
            TypeId bt = he.body->type;
            if (m_types.isValid(bt) && bt != m_types.nothingType()) {
                if (!m_types.isValid(resultType)) {
                    resultType = bt;
                } else if (resultType != bt) {
                    diagError(m_currentFile, ae.body->loc, "incompatible 'when' branch types: '" + m_types.nameOf(resultType) + "' and '" + m_types.nameOf(bt) + "'");
                }
            }
        }
        out->whenEntries.push_back(std::move(he));
    }

    popScope();

    if (isStmtPosition) {
        out->type = exprAlwaysDiverges(*out) ? m_types.nothingType() : m_types.unitType();
        return out;
    }

    bool exhaustive = hasElse || (expr.hasWhenSubject && subjType == m_types.booleanType() && sawTrue && sawFalse);
    if (!exhaustive) {
        diagError(m_currentFile, expr.loc, "non-exhaustive 'when' expression; add an 'else' branch");
    }

    if (!m_types.isValid(resultType)) {
        out->type = exprAlwaysDiverges(*out) ? m_types.nothingType() : m_types.unitType();
    } else {
        out->type = resultType;
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkBuiltinPrint(const AstExpr& expr, bool isPrintln) {
    auto out = std::make_unique<HirExpr>();
    out->loc = expr.loc;
    out->type = m_types.unitType();

    if (expr.callArgs.empty()) {
        if (!isPrintln) {
            diagError(m_currentFile, expr.loc, "'print' expects 1 argument");
            return out;
        }
        auto overIt = m_funcOverloads.find("println");
        if (overIt != m_funcOverloads.end()) {
            for (uint32_t fid : overIt->second) {
                if (m_funcSigs[fid].paramTypes.empty()) {
                    out->kind = HirExpr::Kind::Call;
                    out->symbolId = fid;
                    return out;
                }
            }
        }
        diagError(m_currentFile, expr.loc, "prelude 'println()' not found");
        return out;
    }

    if (expr.callArgs.size() != 1 || !expr.callArgs[0].name.empty()) {
        diagError(m_currentFile, expr.loc, std::string("'") + (isPrintln ? "println" : "print") + "' expects 1 positional argument");
        return out;
    }

    auto argHir = checkExpr(*expr.callArgs[0].value, INVALID_TYPE_ID, false);
    if (m_types.isValid(argHir->type) && argHir->type != m_types.stringType() && argHir->type != m_types.nothingType()) {
        auto toStr = std::make_unique<HirExpr>();
        toStr->kind = HirExpr::Kind::ToString;
        toStr->loc = argHir->loc;
        toStr->type = m_types.stringType();
        toStr->operand = std::move(argHir);
        argHir = std::move(toStr);
    }

    const std::string targetName = isPrintln ? "println" : "print";
    auto overIt = m_funcOverloads.find(targetName);
    if (overIt != m_funcOverloads.end()) {
        for (uint32_t fid : overIt->second) {
            if (m_funcSigs[fid].paramTypes.size() == 1 && m_funcSigs[fid].paramTypes[0] == m_types.stringType()) {
                out->kind = HirExpr::Kind::Call;
                out->symbolId = fid;
                out->callArgs.push_back(HirCallArgInit{0u, std::move(argHir)});
                return out;
            }
        }
    }
    diagError(m_currentFile, expr.loc, "prelude '" + targetName + "(String)' not found");
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkInlineArrayCtor(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ArrayInitLambda;
    out->loc = expr.loc;

    if (expr.callTypeArgs.size() != 1 || !expr.callArrayLenExpr) {
        diagError(m_currentFile, expr.loc, "InlineArray expects InlineArray<T, N> { i -> ... }");
        out->type = m_types.invalidType();
        return out;
    }
    if (!expr.trailingLambda || !expr.callArgs.empty()) {
        diagError(m_currentFile, expr.loc, "InlineArray constructor requires an initializer lambda { i -> ... }");
        out->type = m_types.invalidType();
        return out;
    }

    TypeId elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
    ConstVal lenVal;
    if (!evalConstExpr(*expr.callArrayLenExpr, m_types.intType(), lenVal, m_currentFile) || lenVal.kind != ConstVal::Kind::Int) {
        diagError(m_currentFile, expr.loc, "InlineArray length N must be a compile-time Int constant");
        out->type = m_types.invalidType();
        return out;
    }
    int32_t n = static_cast<int32_t>(static_cast<uint32_t>(lenVal.intBits));
    if (n < 1) {
        diagError(m_currentFile, expr.loc, "InlineArray length N must be >= 1");
        out->type = m_types.invalidType();
        return out;
    }
    if (!m_types.isValid(elemType) || elemType == m_types.unitType() || elemType == m_types.nothingType()) {
        diagError(m_currentFile, expr.loc, "invalid InlineArray element type");
        out->type = m_types.invalidType();
        return out;
    }

    TypeId arrType = m_types.internArray(elemType, static_cast<uint32_t>(n));
    out->type = arrType;

    pushScope();
    std::string idxName = expr.trailingLambda->hasParam ? expr.trailingLambda->paramName : "it";
    LocalBinding idxLb;
    idxLb.id = allocLocalId();
    idxLb.isParam = false;
    idxLb.isVal = true;
    idxLb.type = m_types.intType();
    declareLocal(idxName, idxLb, expr.trailingLambda->loc);
    out->arrayIdxLocalId = idxLb.id;

    // 内联初始化 Lambda，允许捕获任意外层 val 与 var
    out->arrayInitBody = checkExpr(*expr.trailingLambda->body, elemType, false);
    if (m_types.isValid(out->arrayInitBody->type) && out->arrayInitBody->type != elemType && out->arrayInitBody->type != m_types.nothingType()) {
        diagError(m_currentFile, expr.trailingLambda->loc, "InlineArray initializer type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(out->arrayInitBody->type) + "'");
    }
    popScope();
    (void)expectedType;
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkInlineArrayOf(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ArrayInitList;
    out->loc = expr.loc;

    if (expr.callArgs.empty()) {
        diagError(m_currentFile, expr.loc, "'inlineArrayOf' requires at least 1 element (N >= 1)");
        out->type = m_types.invalidType();
        return out;
    }

    TypeId elemType = INVALID_TYPE_ID;
    if (!expr.callTypeArgs.empty()) {
        if (expr.callTypeArgs.size() != 1) {
            diagError(m_currentFile, expr.loc, "'inlineArrayOf' accepts at most 1 type argument");
        }
        elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
    } else if (m_types.isValid(expectedType) && m_types.get(expectedType).kind == TypeKind::InlineArray) {
        elemType = m_types.get(expectedType).elemType;
    }

    for (size_t i = 0; i < expr.callArgs.size(); ++i) {
        if (!expr.callArgs[i].name.empty()) {
            diagError(m_currentFile, expr.callArgs[i].loc, "named arguments are not allowed in 'inlineArrayOf'");
        }
        auto elemHir = checkExpr(*expr.callArgs[i].value, elemType, false);
        if (!m_types.isValid(elemType) && m_types.isValid(elemHir->type) && elemHir->type != m_types.nothingType()) {
            elemType = elemHir->type;
        } else if (m_types.isValid(elemType) && m_types.isValid(elemHir->type) && elemHir->type != elemType && elemHir->type != m_types.nothingType()) {
            diagError(m_currentFile, expr.callArgs[i].loc, "element type mismatch in 'inlineArrayOf': expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(elemHir->type) + "'");
        }
        out->arrayElems.push_back(std::move(elemHir));
    }

    if (!m_types.isValid(elemType) || elemType == m_types.unitType() || elemType == m_types.nothingType()) {
        diagError(m_currentFile, expr.loc, "cannot infer valid element type for 'inlineArrayOf'");
        out->type = m_types.invalidType();
        return out;
    }

    out->type = m_types.internArray(elemType, static_cast<uint32_t>(out->arrayElems.size()));
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkCallExpr(const AstExpr& expr, TypeId expectedType) {
    // 1. 内建构造与过渡内建输出
    if (expr.callee && expr.callee->kind == AstExpr::Kind::Ident) {
        const std::string& name = expr.callee->name;
        if (name == "InlineArray") {
            return checkInlineArrayCtor(expr, expectedType);
        }
        if (name == "inlineArrayOf") {
            return checkInlineArrayOf(expr, expectedType);
        }
        if (name == "Char") {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::CharFromInt;
            out->loc = expr.loc;
            out->type = m_types.charType();
            if (expr.callArgs.size() != 1 || !expr.callArgs[0].name.empty()) {
                diagError(m_currentFile, expr.loc, "'Char(code)' expects 1 Int argument");
                return out;
            }
            out->operand = checkExpr(*expr.callArgs[0].value, m_types.intType(), false);
            if (m_types.isValid(out->operand->type) && out->operand->type != m_types.intType() && out->operand->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'Char' expects 'Int', got '" + m_types.nameOf(out->operand->type) + "'");
            }
            return out;
        }
        if (name == "print" || name == "println") {
            return checkBuiltinPrint(expr, name == "println");
        }

        // 仅 prelude 允许调用内部过渡原语 __ykrt_*
        if (name == "__ykrt_print_str" || name == "__ykrt_println_str" || name == "__ykrt_panic_str") {
            if (m_currentFile != "std/prelude/Prelude.yk") {
                diagError(m_currentFile, expr.loc, "unresolved function '" + name + "'");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            auto out = std::make_unique<HirExpr>();
            out->loc = expr.loc;
            if (name == "__ykrt_print_str") {
                out->kind = HirExpr::Kind::IntrinsicPrintStr;
                out->type = m_types.unitType();
            } else if (name == "__ykrt_println_str") {
                out->kind = HirExpr::Kind::IntrinsicPrintlnStr;
                out->type = m_types.unitType();
            } else {
                out->kind = HirExpr::Kind::IntrinsicPanicStr;
                out->type = m_types.nothingType();
            }
            if (expr.callArgs.size() == 1) {
                out->operand = checkExpr(*expr.callArgs[0].value, m_types.stringType(), false);
            }
            return out;
        }

        // 局部函数调用
        if (const auto* lfList = lookupLocalFuncOverloads(name)) {
            uint32_t matchedLfId = INVALID_LIR_ID;
            for (uint32_t candId : *lfList) {
                const auto& cand = *m_localFuncs[candId];
                if (expr.callArgs.size() <= cand.paramTypes.size()) {
                    bool ok = true;
                    std::vector<bool> assigned(cand.paramTypes.size(), false);
                    for (size_t ai = 0; ai < expr.callArgs.size(); ++ai) {
                        const auto& ca = expr.callArgs[ai];
                        if (ca.name.empty()) {
                            assigned[ai] = true;
                        } else {
                            bool found = false;
                            for (size_t pi = 0; pi < cand.paramNames.size(); ++pi) {
                                if (cand.paramNames[pi] == ca.name && !assigned[pi]) {
                                    assigned[pi] = true;
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    for (size_t pi = 0; pi < cand.paramTypes.size() && ok; ++pi) {
                        if (!assigned[pi] && cand.paramDefaults[pi] == nullptr) {
                            ok = false;
                        }
                    }
                    if (ok) {
                        matchedLfId = candId;
                        break;
                    }
                }
            }
            if (matchedLfId == INVALID_LIR_ID) {
                diagError(m_currentFile, expr.loc, "no overload of local function '" + name + "' matches the provided arguments");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            const auto& lf = *m_localFuncs[matchedLfId];
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::LocalFuncCall;
            out->loc = expr.loc;
            out->symbolId = matchedLfId;
            out->type = lf.returnTypeKnown ? lf.returnType : m_types.invalidType();
            if (!lf.returnTypeKnown && lf.isChecking) {
                diagError(m_currentFile, expr.loc, "recursive call to local function '" + name + "' requires explicit return type");
            }
            out->callArgs = checkAndOrderCallArgs(expr.callArgs, lf.paramTypes, lf.paramNames, lf.paramDefaults, false);
            return out;
        }

        // struct 方法隐式 this 调用（在 struct 方法 / init / ctor 内部）
        if (m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto mit = meta.methodOverloads.find(name);
            if (mit != meta.methodOverloads.end()) {
                uint32_t matchedId = INVALID_LIR_ID;
                std::vector<uint32_t> evalMap;
                if (matchOverload(mit->second, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, name) == 0) {
                    const auto& sig = m_funcSigs[matchedId];
                    if (sig.isMutating && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
                        diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + name + "' from non-mutating method");
                    }
                    if (!m_funcChecked[matchedId] && sig.astDecl != nullptr) {
                        checkFunction(matchedId, *m_hirMod);
                    }
                    auto out = std::make_unique<HirExpr>();
                    out->kind = HirExpr::Kind::MethodCall;
                    out->loc = expr.loc;
                    out->symbolId = matchedId;
                    out->isMutatingCall = sig.isMutating;
                    out->type = sig.returnType;
                    auto thisRef = std::make_unique<HirExpr>();
                    if (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) {
                        thisRef->kind = HirExpr::Kind::LocalRef;
                        thisRef->symbolId = m_state.ctorSelfLocalId;
                    } else {
                        thisRef->kind = HirExpr::Kind::ThisRef;
                    }
                    thisRef->loc = expr.loc;
                    thisRef->type = m_state.currentStructType;
                    out->object = std::move(thisRef);
                    if (sig.isMutating) {
                        out->mutatingLValue.rootKind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
                        out->mutatingLValue.rootId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
                        out->mutatingLValue.rootType = m_state.currentStructType;
                    }
                    out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, true);
                    return out;
                }
            }
        }

        // struct 构造函数调用
        auto stIt = m_structByName.find(name);
        if (stIt != m_structByName.end()) {
            const auto& meta = m_structs[stIt->second];
            std::vector<uint32_t> ctorCands;
            if (meta.primaryCtorFuncId != INVALID_LIR_ID) {
                ctorCands.push_back(meta.primaryCtorFuncId);
            }
            for (uint32_t sid : meta.secondaryCtorFuncIds) {
                ctorCands.push_back(sid);
            }
            uint32_t matchedId = INVALID_LIR_ID;
            std::vector<uint32_t> evalMap;
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::StructConstruct;
            out->loc = expr.loc;
            out->type = stIt->second;
            if (matchOverload(ctorCands, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, name) == 0) {
                const auto& sig = m_funcSigs[matchedId];
                out->symbolId = matchedId;
                out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, false);
            }
            return out;
        }

        // 顶层函数调用
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Call;
        out->loc = expr.loc;
        auto overIt = m_funcOverloads.find(name);
        if (overIt == m_funcOverloads.end()) {
            if (!name.empty() && name != "<invalid>") {
                diagError(m_currentFile, expr.loc, "unresolved function '" + name + "'");
            }
            out->type = m_types.invalidType();
            return out;
        }
        uint32_t matchedId = INVALID_LIR_ID;
        std::vector<uint32_t> evalMap;
        if (matchOverload(overIt->second, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, name) != 0) {
            out->type = m_types.invalidType();
            return out;
        }
        auto& sig = m_funcSigs[matchedId];
        if (!sig.returnTypeKnown) {
            if (sig.checking) {
                diagError(m_currentFile, expr.loc, "recursive call to '" + name + "' requires explicit return type");
                out->type = m_types.invalidType();
            } else {
                checkFunction(matchedId, *m_hirMod);
                out->type = sig.returnType;
            }
        } else {
            out->type = sig.returnType;
        }
        out->symbolId = matchedId;
        out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, false);
        return out;
    }

    // 2. 成员方法调用 obj.method(args)
    if (expr.callee && expr.callee->kind == AstExpr::Kind::MemberAccess) {
        const auto& mem = *expr.callee;
        auto recv = checkExpr(*mem.object, INVALID_TYPE_ID, false);
        TypeId recvType = recv->type;
        const std::string& mName = mem.name;

        if (!m_types.isValid(recvType)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }

        // 数值显式转换 .toByte() .. .toDouble()
        auto tryParseConv = [&](const std::string& fn) -> TypeId {
            if (fn == "toByte") {
                return m_types.byteType();
            }
            if (fn == "toShort") {
                return m_types.shortType();
            }
            if (fn == "toInt") {
                return m_types.intType();
            }
            if (fn == "toLong") {
                return m_types.longType();
            }
            if (fn == "toUByte") {
                return m_types.ubyteType();
            }
            if (fn == "toUShort") {
                return m_types.ushortType();
            }
            if (fn == "toUInt") {
                return m_types.uintType();
            }
            if (fn == "toULong") {
                return m_types.ulongType();
            }
            if (fn == "toNInt") {
                return m_types.nintType();
            }
            if (fn == "toNUInt") {
                return m_types.nuintType();
            }
            if (fn == "toFloat") {
                return m_types.floatType();
            }
            if (fn == "toDouble") {
                return m_types.doubleType();
            }
            return INVALID_TYPE_ID;
        };

        TypeId convTarget = tryParseConv(mName);
        if (convTarget != INVALID_TYPE_ID) {
            if (!m_types.isNumeric(recvType)) {
                diagError(m_currentFile, expr.loc, "'" + mName + "()' is only supported on numeric types, got '" + m_types.nameOf(recvType) + "'");
            } else if (!expr.callArgs.empty()) {
                diagError(m_currentFile, expr.loc, "'" + mName + "()' takes 0 arguments");
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::NumCast;
            out->loc = expr.loc;
            out->type = convTarget;
            out->operand = std::move(recv);
            return out;
        }

        if (mName == "inv" && m_types.isInteger(recvType)) {
            if (!expr.callArgs.empty()) {
                diagError(m_currentFile, expr.loc, "'inv()' takes 0 arguments");
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::IntInv;
            out->loc = expr.loc;
            out->type = recvType;
            out->operand = std::move(recv);
            return out;
        }

        if (mName == "trimIndent" && recvType == m_types.stringType()) {
            if (!expr.callArgs.empty()) {
                diagError(m_currentFile, expr.loc, "'trimIndent()' takes 0 arguments");
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::StringTrimIndent;
            out->loc = expr.loc;
            out->type = m_types.stringType();
            out->operand = std::move(recv);
            return out;
        }

        // Struct 方法（含用户重写的 toString/hashCode/equals 与 data struct copy）
        if (m_types.get(recvType).kind == TypeKind::Struct) {
            const auto& meta = m_structs[recvType];
            if (meta.isData && mName == "copy") {
                // data struct copy(...)：检查参数对应主构造参数
                const auto& psig = m_funcSigs[meta.primaryCtorFuncId];
                std::vector<bool> assigned(psig.paramTypes.size(), false);
                std::vector<HirCallArgInit> explicitArgs;
                for (size_t ai = 0; ai < expr.callArgs.size(); ++ai) {
                    const auto& ca = expr.callArgs[ai];
                    size_t targetPi = ai;
                    if (!ca.name.empty()) {
                        targetPi = psig.paramTypes.size();
                        for (size_t pi = 0; pi < psig.paramNames.size(); ++pi) {
                            if (psig.paramNames[pi] == ca.name) {
                                targetPi = pi;
                                break;
                            }
                        }
                    }
                    if (targetPi >= psig.paramTypes.size() || assigned[targetPi]) {
                        diagError(m_currentFile, ca.loc, "invalid or duplicate argument in 'copy()'");
                        continue;
                    }
                    assigned[targetPi] = true;
                    TypeId expected = psig.paramTypes[targetPi];
                    auto valHir = checkExpr(*ca.value, expected, false);
                    if (m_types.isValid(expected) && m_types.isValid(valHir->type) && valHir->type != expected && valHir->type != m_types.nothingType()) {
                        diagError(m_currentFile, ca.loc, "argument type mismatch in 'copy()'");
                    }
                    explicitArgs.push_back(HirCallArgInit{static_cast<uint32_t>(targetPi), std::move(valHir)});
                }
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::DataCopyCall;
                out->loc = expr.loc;
                out->type = recvType;
                out->symbolId = meta.primaryCtorFuncId;
                out->object = std::move(recv);
                out->callArgs = std::move(explicitArgs);
                return out;
            }

            auto mit = meta.methodOverloads.find(mName);
            if (mit != meta.methodOverloads.end()) {
                uint32_t matchedId = INVALID_LIR_ID;
                std::vector<uint32_t> evalMap;
                if (matchOverload(mit->second, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, mName) != 0) {
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                auto& sig = m_funcSigs[matchedId];
                if (!m_funcChecked[matchedId] && sig.astDecl != nullptr) {
                    checkFunction(matchedId, *m_hirMod);
                }
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::MethodCall;
                out->loc = expr.loc;
                out->symbolId = matchedId;
                out->isMutatingCall = sig.isMutating;
                if (sig.isMutating) {
                    std::string errReason;
                    if (!checkLValue(*mem.object, out->mutatingLValue, true, errReason)) {
                        diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
                    }
                }
                out->object = std::move(recv);
                out->type = sig.returnType;
                out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, true);
                return out;
            }
        }

        // 所有类型通用的默认成员：toString()、hashCode()、equals(other)
        if (mName == "toString" && expr.callArgs.empty()) {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::ToString;
            out->loc = expr.loc;
            out->type = m_types.stringType();
            out->operand = std::move(recv);
            return out;
        }
        if (mName == "hashCode" && expr.callArgs.empty()) {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::HashCode;
            out->loc = expr.loc;
            out->type = m_types.intType();
            out->operand = std::move(recv);
            return out;
        }
        if (mName == "equals" && expr.callArgs.size() == 1 && expr.callArgs[0].name.empty()) {
            auto rhs = checkExpr(*expr.callArgs[0].value, recvType, false);
            if (m_types.isValid(rhs->type) && rhs->type != recvType && rhs->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.callArgs[0].loc, "type mismatch in 'equals': expected '" + m_types.nameOf(recvType) + "', got '" + m_types.nameOf(rhs->type) + "'");
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::Equals;
            out->loc = expr.loc;
            out->type = m_types.booleanType();
            out->lhs = std::move(recv);
            out->rhs = std::move(rhs);
            return out;
        }

        diagError(m_currentFile, expr.loc, "unresolved method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'");
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }

    diagError(m_currentFile, expr.loc, "callee expression is not callable");
    auto err = std::make_unique<HirExpr>();
    err->loc = expr.loc;
    err->type = m_types.invalidType();
    return err;
}

std::unique_ptr<HirExpr> TypeChecker::checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::IntLit;
        out->loc = expr.loc;

        TypeId target = INVALID_TYPE_ID;
        if (m_types.isInteger(expectedType)) {
            target = expectedType;
        } else if (expr.intSuffix == IntSuffix::Long) {
            target = m_types.longType();
        } else if (expr.intSuffix == IntSuffix::UnsignedLong) {
            target = m_types.ulongType();
        } else if (expr.intSuffix == IntSuffix::Unsigned) {
            target = (expr.intMagnitude <= 4294967295ULL) ? m_types.uintType() : m_types.ulongType();
        } else {
            if (!expr.hasNegSign) {
                target = (expr.intMagnitude <= 2147483647ULL) ? m_types.intType() : m_types.longType();
            } else {
                target = (expr.intMagnitude <= 2147483648ULL) ? m_types.intType() : m_types.longType();
            }
        }
        out->type = target;
        uint64_t bits = 0;
        std::string err;
        if (!checkLiteralFitsType(expr, target, bits, err)) {
            diagError(m_currentFile, expr.loc, err.empty() ? ("integer literal incompatible with '" + m_types.nameOf(target) + "'") : err);
            return out;
        }
        out->rawIntBits = bits;
        return out;
    }
    case AstExpr::Kind::FloatLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::FloatLit;
        out->loc = expr.loc;
        out->isFloat32 = expr.isFloat32;
        out->type = expr.isFloat32 ? m_types.floatType() : m_types.doubleType();
        if (expr.floatOverflow) {
            diagError(m_currentFile, expr.loc, "floating-point literal out of range");
        }
        if (m_types.isValid(expectedType) && m_types.isFloat(expectedType) && expectedType != out->type) {
            diagError(m_currentFile, expr.loc, "floating-point literal type mismatch: expected '" + m_types.nameOf(expectedType) + "', got '" + m_types.nameOf(out->type) + "'");
        }
        out->floatValue = expr.floatValue;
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
    case AstExpr::Kind::CharLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::CharLit;
        out->loc = expr.loc;
        out->type = m_types.charType();
        out->charValue = expr.charValue;
        return out;
    }
    case AstExpr::Kind::StringLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::StringLit;
        out->loc = expr.loc;
        out->type = m_types.stringType();
        out->stringValue = expr.stringValue;
        return out;
    }
    case AstExpr::Kind::StringTemplate: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::StringTemplate;
        out->loc = expr.loc;
        out->type = m_types.stringType();
        out->templateParts = expr.templateParts;
        for (const auto& te : expr.templateExprs) {
            auto eHir = checkExpr(*te, INVALID_TYPE_ID, false);
            if (m_types.isValid(eHir->type) && eHir->type != m_types.stringType() && eHir->type != m_types.nothingType()) {
                auto toStr = std::make_unique<HirExpr>();
                toStr->kind = HirExpr::Kind::ToString;
                toStr->loc = eHir->loc;
                toStr->type = m_types.stringType();
                toStr->operand = std::move(eHir);
                eHir = std::move(toStr);
            }
            out->templateExprs.push_back(std::move(eHir));
        }
        return out;
    }
    case AstExpr::Kind::This: {
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        if (!m_types.isValid(m_state.currentStructType)) {
            diagError(m_currentFile, expr.loc, "'this' is not allowed outside a struct");
            out->kind = HirExpr::Kind::LocalRef;
            out->type = m_types.invalidType();
            return out;
        }
        if (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) {
            out->kind = HirExpr::Kind::LocalRef;
            out->symbolId = m_state.ctorSelfLocalId;
        } else {
            out->kind = HirExpr::Kind::ThisRef;
        }
        out->type = m_state.currentStructType;
        return out;
    }
    case AstExpr::Kind::Ident: {
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        if (expr.name == "Unit") {
            out->kind = HirExpr::Kind::UnitLit;
            out->type = m_types.unitType();
            return out;
        }
        if (m_state.inStructCtorOrInit && m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::LocalRef;
                thisRef->symbolId = m_state.ctorSelfLocalId;
                thisRef->type = m_state.currentStructType;
                out->kind = HirExpr::Kind::FieldAccess;
                out->object = std::move(thisRef);
                out->fieldIndex = fit->second;
                out->type = m_types.get(m_state.currentStructType).fields[fit->second].type;
                return out;
            }
        }
        bool crossed = false;
        uint32_t capId = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossed, &capId)) {
            if (crossed && !lb->isVal && !lb->isParam) {
                diagError(m_currentFile, expr.loc, "local function cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 closures)");
                out->kind = HirExpr::Kind::LocalRef;
                out->type = lb->type;
                return out;
            }
            if (crossed && capId != INVALID_LIR_ID) {
                out->kind = HirExpr::Kind::ParamRef;
                out->symbolId = capId;
                out->type = lb->type;
                return out;
            }
            out->kind = lb->isParam ? HirExpr::Kind::ParamRef : HirExpr::Kind::LocalRef;
            out->symbolId = lb->id;
            out->type = lb->type;
            return out;
        }
        if (m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirExpr::Kind::LocalRef : HirExpr::Kind::ThisRef;
                thisRef->symbolId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
                thisRef->type = m_state.currentStructType;
                out->kind = HirExpr::Kind::FieldAccess;
                out->object = std::move(thisRef);
                out->fieldIndex = fit->second;
                out->type = m_types.get(m_state.currentStructType).fields[fit->second].type;
                return out;
            }
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            if (m_state.inGlobalInit && !gb->initialized && !gb->isConst) {
                diagError(m_currentFile, expr.loc, "top-level variable '" + expr.name + "' referenced before initialization");
            }
            out->kind = HirExpr::Kind::GlobalRef;
            out->symbolId = gb->id;
            out->type = gb->type;
            return out;
        }
        if (lookupLocalFunc(expr.name) != nullptr || m_funcOverloads.find(expr.name) != m_funcOverloads.end()) {
            diagError(m_currentFile, expr.loc, "function '" + expr.name + "' cannot be passed as a value (requires M2 closures)");
            out->kind = HirExpr::Kind::LocalRef;
            out->type = m_types.invalidType();
            return out;
        }
        if (expr.name != "<invalid>") {
            diagError(m_currentFile, expr.loc, "unresolved identifier '" + expr.name + "'");
        }
        out->kind = HirExpr::Kind::LocalRef;
        out->type = m_types.invalidType();
        return out;
    }
    case AstExpr::Kind::MemberAccess: {
        // 检查数值边界常量如 Int.MIN_VALUE / Double.NaN
        if (expr.object && expr.object->kind == AstExpr::Kind::Ident) {
            const std::string& typeName = expr.object->name;
            bool shadowed = (lookupLocal(typeName) != nullptr || lookupGlobal(typeName) != nullptr);
            if (!shadowed) {
                ConstVal cv;
                if (lookupBoundaryConstant(typeName, expr.name, cv)) {
                    auto out = std::make_unique<HirExpr>();
                    out->loc = expr.loc;
                    out->type = cv.type;
                    if (cv.kind == ConstVal::Kind::Int) {
                        out->kind = HirExpr::Kind::IntLit;
                        out->rawIntBits = cv.intBits;
                    } else {
                        out->kind = HirExpr::Kind::FloatLit;
                        out->floatValue = cv.floatVal;
                        out->isFloat32 = (cv.type == m_types.floatType());
                    }
                    return out;
                }
            }
        }

        auto objHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
        TypeId objType = objHir->type;
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        if (!m_types.isValid(objType)) {
            out->kind = HirExpr::Kind::FieldAccess;
            out->type = m_types.invalidType();
            return out;
        }
        if (objType == m_types.stringType() && expr.name == "length") {
            out->kind = HirExpr::Kind::StringLen;
            out->type = m_types.intType();
            out->operand = std::move(objHir);
            return out;
        }
        if (objType == m_types.charType() && expr.name == "code") {
            out->kind = HirExpr::Kind::CharCode;
            out->type = m_types.intType();
            out->operand = std::move(objHir);
            return out;
        }
        if (m_types.get(objType).kind == TypeKind::InlineArray && expr.name == "size") {
            out->kind = HirExpr::Kind::IntLit;
            out->type = m_types.intType();
            out->rawIntBits = m_types.get(objType).arrayLen;
            return out;
        }
        if (m_types.get(objType).kind == TypeKind::Struct) {
            const auto& meta = m_structs[objType];
            auto fit = meta.fieldIndexByName.find(expr.name);
            if (fit != meta.fieldIndexByName.end()) {
                out->kind = HirExpr::Kind::FieldAccess;
                out->object = std::move(objHir);
                out->fieldIndex = fit->second;
                out->type = m_types.get(objType).fields[fit->second].type;
                return out;
            }
        }
        diagError(m_currentFile, expr.loc, "unresolved member '" + expr.name + "' on type '" + m_types.nameOf(objType) + "'");
        out->kind = HirExpr::Kind::FieldAccess;
        out->type = m_types.invalidType();
        return out;
    }
    case AstExpr::Kind::IndexAccess: {
        auto objHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
        auto idxHir = checkExpr(*expr.indexExpr, m_types.intType(), false);
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::IndexAccess;
        out->loc = expr.loc;
        if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
            diagError(m_currentFile, expr.indexExpr->loc, "index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
        }
        if (m_types.isValid(objHir->type) && m_types.get(objHir->type).kind == TypeKind::InlineArray) {
            out->type = m_types.get(objHir->type).elemType;
        } else {
            if (m_types.isValid(objHir->type)) {
                diagError(m_currentFile, expr.loc, "indexing is not supported on type '" + m_types.nameOf(objHir->type) + "'");
            }
            out->type = m_types.invalidType();
        }
        out->object = std::move(objHir);
        out->indexExpr = std::move(idxHir);
        return out;
    }
    case AstExpr::Kind::Unary: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Unary;
        out->loc = expr.loc;
        out->unaryOp = expr.unaryOp;
        TypeId operandExpected = (expr.unaryOp == UnaryOp::Not) ? m_types.booleanType() : expectedType;
        out->operand = checkExpr(*expr.operand, operandExpected, false);
        TypeId opType = out->operand->type;
        if (expr.unaryOp == UnaryOp::Not) {
            if (m_types.isValid(opType) && opType != m_types.booleanType() && opType != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "operator '!' cannot be applied to '" + m_types.nameOf(opType) + "'");
            }
            out->type = m_types.booleanType();
        } else {
            if (m_types.isValid(opType)) {
                if (!m_types.isNumeric(opType) || m_types.isUnsignedInt(opType)) {
                    diagError(m_currentFile, expr.loc, "unary arithmetic operator cannot be applied to '" + m_types.nameOf(opType) + "'");
                }
            }
            out->type = opType;
        }
        return out;
    }
    case AstExpr::Kind::Binary: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Binary;
        out->loc = expr.loc;

        // 短路逻辑运算符
        if (expr.binaryOp == BinaryOp::And || expr.binaryOp == BinaryOp::Or) {
            out->binaryOp = (expr.binaryOp == BinaryOp::And) ? HirBinaryOp::And : HirBinaryOp::Or;
            out->lhs = checkExpr(*expr.lhs, m_types.booleanType(), false);
            out->rhs = checkExpr(*expr.rhs, m_types.booleanType(), false);
            if (m_types.isValid(out->lhs->type) && out->lhs->type != m_types.booleanType() && out->lhs->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.lhs->loc, "logical operator requires 'Boolean', got '" + m_types.nameOf(out->lhs->type) + "'");
            }
            if (m_types.isValid(out->rhs->type) && out->rhs->type != m_types.booleanType() && out->rhs->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.rhs->loc, "logical operator requires 'Boolean', got '" + m_types.nameOf(out->rhs->type) + "'");
            }
            out->type = m_types.booleanType();
            return out;
        }

        // step 中缀运算
        if (expr.binaryOp == BinaryOp::Infix && expr.infixName == "step") {
            out->lhs = checkExpr(*expr.lhs, expectedType, false);
            TypeId lt = out->lhs->type;
            TypeId stepExp = m_types.intType();
            if (m_types.isValid(lt) && m_types.get(lt).kind == TypeKind::Range) {
                TypeKind ek = m_types.get(m_types.get(lt).elemType).kind;
                if (ek == TypeKind::I64 || ek == TypeKind::U64 || ek == TypeKind::NInt || ek == TypeKind::NUInt) {
                    stepExp = m_types.longType();
                }
            } else if (m_types.isValid(lt)) {
                diagError(m_currentFile, expr.lhs->loc, "'step' requires a range operand, got '" + m_types.nameOf(lt) + "'");
            }
            out->rhs = checkExpr(*expr.rhs, stepExp, false);
            if (m_types.isValid(out->rhs->type) && out->rhs->type != stepExp && out->rhs->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.rhs->loc, "'step' argument must have type '" + m_types.nameOf(stepExp) + "', got '" + m_types.nameOf(out->rhs->type) + "'");
            }
            out->binaryOp = HirBinaryOp::RangeStep;
            out->type = lt;
            return out;
        }

        // in / !in 运算
        if (expr.binaryOp == BinaryOp::In || expr.binaryOp == BinaryOp::NotIn) {
            out->lhs = checkExpr(*expr.lhs, INVALID_TYPE_ID, false);
            TypeId lt = out->lhs->type;
            TypeId expRhs = m_types.isValid(lt) ? m_types.internRange(lt) : INVALID_TYPE_ID;
            out->rhs = checkExpr(*expr.rhs, expRhs, false);
            TypeId rt = out->rhs->type;
            if (m_types.isValid(rt)) {
                TypeKind rk = m_types.get(rt).kind;
                if ((rk != TypeKind::Range && rk != TypeKind::InlineArray) || (m_types.isValid(lt) && m_types.get(rt).elemType != lt && lt != m_types.nothingType())) {
                    diagError(m_currentFile, expr.loc, "incompatible types for 'in' operator: '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
                }
            }
            out->binaryOp = (expr.binaryOp == BinaryOp::In) ? HirBinaryOp::RangeIn : HirBinaryOp::RangeNotIn;
            out->type = m_types.booleanType();
            return out;
        }

        // shl / shr / ushr 右侧一律为 Int
        if (expr.binaryOp == BinaryOp::Infix && (expr.infixName == "shl" || expr.infixName == "shr" || expr.infixName == "ushr")) {
            out->lhs = checkExpr(*expr.lhs, expectedType, false);
            out->rhs = checkExpr(*expr.rhs, m_types.intType(), false);
            TypeId lt = out->lhs->type;
            TypeId rt = out->rhs->type;
            if (m_types.isValid(lt) && !m_types.isInteger(lt) && lt != m_types.nothingType()) {
                diagError(m_currentFile, expr.lhs->loc, "bitwise shift requires integer operand, got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(rt) && rt != m_types.intType() && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.rhs->loc, "shift count must have type 'Int', got '" + m_types.nameOf(rt) + "'");
            }
            out->binaryOp = (expr.infixName == "shl") ? HirBinaryOp::Shl : (expr.infixName == "shr" ? HirBinaryOp::Shr : HirBinaryOp::Ushr);
            out->type = lt;
            return out;
        }

        // 其余常规二元运算（含字面量预期类型传播）
        auto isPureNumLit = [](const AstExpr& e) { return e.kind == AstExpr::Kind::IntLit || e.kind == AstExpr::Kind::FloatLit; };
        TypeId litExp = INVALID_TYPE_ID;
        if (expr.binaryOp == BinaryOp::RangeTo || expr.binaryOp == BinaryOp::RangeUntil || (expr.binaryOp == BinaryOp::Infix && (expr.infixName == "until" || expr.infixName == "downTo"))) {
            if (m_types.isValid(expectedType) && m_types.get(expectedType).kind == TypeKind::Range) {
                litExp = m_types.get(expectedType).elemType;
            }
        } else if (expr.binaryOp == BinaryOp::Add || expr.binaryOp == BinaryOp::Sub || expr.binaryOp == BinaryOp::Mul || expr.binaryOp == BinaryOp::Div || expr.binaryOp == BinaryOp::Rem ||
                   (expr.binaryOp == BinaryOp::Infix && (expr.infixName == "and" || expr.infixName == "or" || expr.infixName == "xor"))) {
            litExp = expectedType;
        }

        if (isPureNumLit(*expr.lhs) && !isPureNumLit(*expr.rhs) && !m_types.isValid(litExp)) {
            out->rhs = checkExpr(*expr.rhs, INVALID_TYPE_ID, false);
            out->lhs = checkExpr(*expr.lhs, out->rhs->type, false);
        } else {
            out->lhs = checkExpr(*expr.lhs, litExp, false);
            TypeId rhsExp = out->lhs->type;
            if (expr.binaryOp == BinaryOp::Add && out->lhs->type == m_types.stringType()) {
                rhsExp = INVALID_TYPE_ID;
            } else if ((expr.binaryOp == BinaryOp::Add || expr.binaryOp == BinaryOp::Sub) && out->lhs->type == m_types.charType()) {
                rhsExp = (expr.rhs->kind == AstExpr::Kind::IntLit) ? m_types.intType() : INVALID_TYPE_ID;
            }
            out->rhs = checkExpr(*expr.rhs, rhsExp, false);
        }

        TypeId lt = out->lhs->type;
        TypeId rt = out->rhs->type;

        if (expr.binaryOp == BinaryOp::Add && lt == m_types.stringType()) {
            if (m_types.isValid(rt) && rt != m_types.stringType() && rt != m_types.nothingType()) {
                auto toStr = std::make_unique<HirExpr>();
                toStr->kind = HirExpr::Kind::ToString;
                toStr->loc = out->rhs->loc;
                toStr->type = m_types.stringType();
                toStr->operand = std::move(out->rhs);
                out->rhs = std::move(toStr);
            }
            out->binaryOp = HirBinaryOp::StringConcat;
            out->type = m_types.stringType();
            return out;
        }

        if (expr.binaryOp == BinaryOp::Add && lt == m_types.charType() && rt == m_types.intType()) {
            out->binaryOp = HirBinaryOp::CharAddInt;
            out->type = m_types.charType();
            return out;
        }
        if (expr.binaryOp == BinaryOp::Sub && lt == m_types.charType() && rt == m_types.intType()) {
            out->binaryOp = HirBinaryOp::CharSubInt;
            out->type = m_types.charType();
            return out;
        }
        if (expr.binaryOp == BinaryOp::Sub && lt == m_types.charType() && rt == m_types.charType()) {
            out->binaryOp = HirBinaryOp::CharSubChar;
            out->type = m_types.intType();
            return out;
        }

        if (expr.binaryOp == BinaryOp::RangeTo || expr.binaryOp == BinaryOp::RangeUntil || (expr.binaryOp == BinaryOp::Infix && (expr.infixName == "until" || expr.infixName == "downTo"))) {
            bool validElem = m_types.isValid(lt) && (m_types.isInteger(lt) || lt == m_types.charType());
            if (m_types.isValid(lt) && !validElem && lt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "range bounds must be integer or Char, got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "range bounds must have the same type, got '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            if (expr.binaryOp == BinaryOp::RangeTo) {
                out->binaryOp = HirBinaryOp::RangeTo;
            } else if (expr.binaryOp == BinaryOp::RangeUntil || expr.infixName == "until") {
                out->binaryOp = HirBinaryOp::RangeUntil;
            } else {
                out->binaryOp = HirBinaryOp::RangeDownTo;
            }
            out->type = validElem ? m_types.internRange(lt) : m_types.invalidType();
            return out;
        }

        if (expr.binaryOp == BinaryOp::Infix) {
            if (expr.infixName == "and" || expr.infixName == "or" || expr.infixName == "xor") {
                if (m_types.isValid(lt) && !m_types.isInteger(lt) && lt != m_types.nothingType()) {
                    diagError(m_currentFile, expr.lhs->loc, "bitwise operator requires integer operand, got '" + m_types.nameOf(lt) + "'");
                }
                if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                    diagError(m_currentFile, expr.loc, "bitwise operator operands must have the same type, got '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
                }
                out->binaryOp = (expr.infixName == "and") ? HirBinaryOp::BitAnd : (expr.infixName == "or" ? HirBinaryOp::BitOr : HirBinaryOp::BitXor);
                out->type = lt;
                return out;
            }
            diagError(m_currentFile, expr.loc, "unsupported infix operator '" + expr.infixName + "'");
            out->type = m_types.invalidType();
            return out;
        }

        switch (expr.binaryOp) {
        case BinaryOp::Add:
        case BinaryOp::Sub:
        case BinaryOp::Mul:
        case BinaryOp::Div:
        case BinaryOp::Rem:
            if (m_types.isValid(lt) && !m_types.isNumeric(lt) && lt != m_types.nothingType()) {
                diagError(m_currentFile, expr.lhs->loc, "arithmetic operator requires numeric operand, got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(rt) && !m_types.isNumeric(rt) && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.rhs->loc, "arithmetic operator requires numeric operand, got '" + m_types.nameOf(rt) + "'");
            }
            if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "arithmetic operator requires matching numeric types, got '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            out->binaryOp = (expr.binaryOp == BinaryOp::Add)
                                ? HirBinaryOp::Add
                                : (expr.binaryOp == BinaryOp::Sub ? HirBinaryOp::Sub : (expr.binaryOp == BinaryOp::Mul ? HirBinaryOp::Mul : (expr.binaryOp == BinaryOp::Div ? HirBinaryOp::Div : HirBinaryOp::Rem)));
            out->type = m_types.isValid(lt) ? lt : rt;
            return out;
        case BinaryOp::Lt:
        case BinaryOp::Le:
        case BinaryOp::Gt:
        case BinaryOp::Ge:
            if (m_types.isValid(lt) && !m_types.isNumeric(lt) && lt != m_types.charType() && lt != m_types.nothingType()) {
                diagError(m_currentFile, expr.lhs->loc, "comparison operator requires numeric or Char operand, got '" + m_types.nameOf(lt) + "'");
            }
            if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "cannot compare '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            out->binaryOp = (expr.binaryOp == BinaryOp::Lt) ? HirBinaryOp::Lt : (expr.binaryOp == BinaryOp::Le ? HirBinaryOp::Le : (expr.binaryOp == BinaryOp::Gt ? HirBinaryOp::Gt : HirBinaryOp::Ge));
            out->type = m_types.booleanType();
            return out;
        case BinaryOp::Eq:
        case BinaryOp::Neq: {
            if (m_types.isValid(lt) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "cannot compare '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            out->kind = HirExpr::Kind::Equals;
            out->type = m_types.booleanType();
            if (expr.binaryOp == BinaryOp::Neq) {
                auto eqNode = std::move(out);
                auto neg = std::make_unique<HirExpr>();
                neg->kind = HirExpr::Kind::Unary;
                neg->loc = expr.loc;
                neg->type = m_types.booleanType();
                neg->unaryOp = UnaryOp::Not;
                neg->operand = std::move(eqNode);
                return neg;
            }
            return out;
        }
        default:
            break;
        }
        return out;
    }
    case AstExpr::Kind::Call:
        return checkCallExpr(expr, expectedType);
    case AstExpr::Kind::If: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::If;
        out->loc = expr.loc;
        out->cond = checkExpr(*expr.cond, m_types.booleanType(), false);
        if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
            diagError(m_currentFile, expr.cond->loc, "if condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
        }
        if (!expr.elseBranch) {
            if (!isStmtPosition) {
                diagError(m_currentFile, expr.loc, "'if' used as an expression must have an 'else' branch");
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
            diagError(m_currentFile, expr.loc, "incompatible 'if' branch types: '" + m_types.nameOf(tt) + "' and '" + m_types.nameOf(et) + "'");
            out->type = m_types.invalidType();
        }
        return out;
    }
    case AstExpr::Kind::When:
        return checkWhenExpr(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::Block:
        return checkBlock(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::Return: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Return;
        out->loc = expr.loc;
        out->type = m_types.nothingType();
        if (m_state.deferDepth > 0) {
            diagError(m_currentFile, expr.loc, "'return' is not allowed inside 'defer'");
        }
        if (m_state.inGlobalInit || (!m_types.isValid(m_state.currentReturnType) && m_state.scopes.empty())) {
            diagError(m_currentFile, expr.loc, "'return' is not allowed outside a function");
            return out;
        }
        if (expr.returnValue) {
            out->returnValue = checkExpr(*expr.returnValue, m_state.currentReturnType, false);
            if (m_types.isValid(m_state.currentReturnType)) {
                if (m_state.currentReturnType == m_types.unitType() && out->returnValue->type != m_types.unitType() && out->returnValue->type != m_types.nothingType()) {
                    diagError(m_currentFile, expr.loc, "cannot return a value from a 'Unit' function");
                } else if (m_types.isValid(out->returnValue->type) && out->returnValue->type != m_state.currentReturnType && out->returnValue->type != m_types.nothingType()) {
                    diagError(m_currentFile, expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(m_state.currentReturnType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
                }
            }
        } else if (m_types.isValid(m_state.currentReturnType) && m_state.currentReturnType != m_types.unitType()) {
            diagError(m_currentFile, expr.loc, "missing return value of type '" + m_types.nameOf(m_state.currentReturnType) + "'");
        }
        return out;
    }
    case AstExpr::Kind::Break:
    case AstExpr::Kind::Continue: {
        bool isBreak = (expr.kind == AstExpr::Kind::Break);
        auto out = std::make_unique<HirExpr>();
        out->kind = isBreak ? HirExpr::Kind::Break : HirExpr::Kind::Continue;
        out->loc = expr.loc;
        out->type = m_types.nothingType();
        if (m_state.loops.empty()) {
            diagError(m_currentFile, expr.loc, std::string("'") + (isBreak ? "break" : "continue") + "' is only allowed inside a loop");
            return out;
        }
        size_t targetIdx = m_state.loops.size() - 1;
        if (!expr.name.empty()) {
            bool found = false;
            for (size_t i = m_state.loops.size(); i > 0; --i) {
                if (m_state.loops[i - 1].label == expr.name) {
                    targetIdx = i - 1;
                    found = true;
                    break;
                }
            }
            if (!found) {
                diagError(m_currentFile, expr.loc, "unresolved loop label '@" + expr.name + "'");
                return out;
            }
        }
        if (m_state.deferDepth > 0 && targetIdx < m_state.deferLoopBases.back()) {
            diagError(m_currentFile, expr.loc, std::string("'") + (isBreak ? "break" : "continue") + "' inside 'defer' cannot jump outside the 'defer' block");
        }
        out->symbolId = m_state.loops[targetIdx].loopId;
        return out;
    }
    }
    return nullptr;
}

} // namespace yk
