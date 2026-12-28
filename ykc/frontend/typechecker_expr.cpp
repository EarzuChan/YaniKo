#include <algorithm>
#include "frontend/typechecker.hpp"
#include "frontend/hir_visit.hpp"

#include <limits>
#include <span>

namespace yk {

bool TypeChecker::exprAlwaysDiverges(const HirExpr& expr) const {
    if (expr.type == INVALID_TYPE_ID) {
        return false;
    }
    switch (expr.kind) {
    case HirExpr::Kind::Return:
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
    case HirExpr::Kind::Panic:
        return true;
    case HirExpr::Kind::NullAssert:
    case HirExpr::Kind::Propagate:
        return expr.type == m_types.nothingType() || (expr.operand && exprAlwaysDiverges(*expr.operand));
    case HirExpr::Kind::TypeCast:
    case HirExpr::Kind::NullableWrap:
    case HirExpr::Kind::NullableUnwrap:
    case HirExpr::Kind::SmartCastRef:
        return expr.type == m_types.nothingType() || (expr.object && exprAlwaysDiverges(*expr.object));
    case HirExpr::Kind::Elvis:
        return expr.type == m_types.nothingType() || (expr.object && exprAlwaysDiverges(*expr.object));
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

bool TypeChecker::tryBuildSmartCastKey(const HirExpr* expr, SmartCastKey& outKey, bool& outIsMutableRoot) const {
    if (!expr) {
        return false;
    }
    if (expr->kind == HirExpr::Kind::SmartCastRef || expr->kind == HirExpr::Kind::LateinitCheck) {
        return tryBuildSmartCastKey(expr->object.get(), outKey, outIsMutableRoot);
    }
    if (expr->kind == HirExpr::Kind::LocalRef) {
        outKey.rootKind = SmartCastKey::RootKind::Local;
        outKey.rootId = expr->symbolId;
        outKey.fieldChain.clear();
        outIsMutableRoot = false;
        for (size_t si = m_state.scopes.size(); si > 0; --si) {
            for (const auto& [name, lb] : m_state.scopes[si - 1]) {
                (void)name;
                if (lb.id == expr->symbolId) {
                    outIsMutableRoot = !lb.isVal;
                    return true;
                }
            }
        }
        return true;
    }
    if (expr->kind == HirExpr::Kind::ParamRef) {
        if (expr->symbolId == 0u && m_types.isValid(m_state.currentStructType)) {
            outKey.rootKind = SmartCastKey::RootKind::This;
            outKey.rootId = 0u;
            outKey.fieldChain.clear();
            outIsMutableRoot = m_state.inStructMutating;
            return true;
        }
        outKey.rootKind = SmartCastKey::RootKind::Local;
        outKey.rootId = expr->symbolId;
        outKey.fieldChain.clear();
        outIsMutableRoot = false;
        return true;
    }
    if (expr->kind == HirExpr::Kind::ThisRef) {
        outKey.rootKind = SmartCastKey::RootKind::This;
        outKey.rootId = 0u;
        outKey.fieldChain.clear();
        outIsMutableRoot = m_state.inStructMutating;
        return true;
    }
    if (expr->kind == HirExpr::Kind::GlobalRef) {
        for (const auto& [name, gb] : m_globals) {
            (void)name;
            if (gb.id == expr->symbolId) {
                if (!gb.isVal) {
                    return false;
                }
                outKey.rootKind = SmartCastKey::RootKind::Global;
                outKey.rootId = expr->symbolId;
                outKey.fieldChain.clear();
                outIsMutableRoot = false;
                return true;
            }
        }
        return false;
    }
    if ((expr->kind == HirExpr::Kind::FieldAccess || expr->kind == HirExpr::Kind::ClassFieldAccess) && expr->object) {
        // 只读捕获仍共享盒子，以盒子的局部编号为根，外层赋值会使事实失效
        if (expr->kind == HirExpr::Kind::ClassFieldAccess && expr->fieldIndex == 0 && expr->object->kind == HirExpr::Kind::LocalRef) {
            for (auto scope = m_state.scopes.rbegin(); scope != m_state.scopes.rend(); ++scope) {
                for (const auto& [name, lb] : *scope) {
                    if (lb.readOnlyCapture && lb.boxLocalId == expr->object->symbolId && lb.boxClassType == expr->object->type) {
                        outKey = {SmartCastKey::RootKind::Local, lb.boxLocalId, {}};
                        outIsMutableRoot = true;
                        return true;
                    }
                }
            }
        }
        if (!tryBuildSmartCastKey(expr->object.get(), outKey, outIsMutableRoot)) {
            return false;
        }
        TypeId objBase = m_types.unwrapNullable(expr->object->type);
        if (!m_types.isValid(objBase)) {
            return false;
        }
        const auto& fields = m_types.get(objBase).fields;
        if (expr->fieldIndex >= fields.size() || !fields[expr->fieldIndex].isVal) {
            return false;
        }
        outKey.fieldChain.push_back(expr->fieldIndex);
        return true;
    }
    if (expr->kind == HirExpr::Kind::EnumFieldAccess && expr->object) {
        if (!tryBuildSmartCastKey(expr->object.get(), outKey, outIsMutableRoot)) {
            return false;
        }
        outKey.fieldChain.push_back(0x80000000u | expr->symbolId);
        return true;
    }
    return false;
}

void TypeChecker::applyFactToEnv(SmartCastEnv& env, const SmartCastKey& key, const SmartCastFact& fact) {
    const SmartCastFact* existing = env.find(key);
    if (!existing) {
        env.set(key, fact);
        return;
    }
    SmartCastFact merged = *existing;
    if (fact.isNullKnown) {
        merged.isNullKnown = true;
    }
    const bool isReplaced = m_types.isValid(fact.narrowedType) && (!m_types.isValid(merged.narrowedType) || isTypeSubtypeOfOrEqual(fact.narrowedType, merged.narrowedType) || !isTypeSubtypeOfOrEqual(merged.narrowedType, fact.narrowedType));
    if (m_symTypeActive && m_symTypes.isValid(merged.narrowedSym) && (m_types.isValid(fact.narrowedType) || m_symTypes.isValid(fact.narrowedSym))) {
        merged.narrowedSym = stackedFactSym(merged, fact, isReplaced);
    } else if (isReplaced || m_symTypes.isValid(fact.narrowedSym)) {
        merged.narrowedSym = fact.narrowedSym;
    }
    if (isReplaced) {
        merged.narrowedType = fact.narrowedType;
    }
    if (fact.enumVariantOrdinal >= 0) {
        merged.enumVariantOrdinal = fact.enumVariantOrdinal;
    }
    env.set(key, merged);
}

TypeChecker::ConditionFacts TypeChecker::extractConditionFacts(const HirExpr* cond, const SmartCastEnv& baseEnv) {
    ConditionFacts cf;
    cf.whenTrue = baseEnv;
    cf.whenFalse = baseEnv;
    if (!cond) {
        return cf;
    }
    switch (cond->kind) {
    case HirExpr::Kind::Unary:
        if (cond->unaryOp == UnaryOp::Not) {
            ConditionFacts sub = extractConditionFacts(cond->operand.get(), baseEnv);
            std::swap(sub.whenTrue, sub.whenFalse);
            std::swap(sub.guaranteedTrue, sub.guaranteedFalse);
            return sub;
        }
        return cf;
    case HirExpr::Kind::Binary:
        if (cond->binaryOp == HirBinaryOp::And) {
            ConditionFacts l = extractConditionFacts(cond->lhs.get(), baseEnv);
            ConditionFacts r = extractConditionFacts(cond->rhs.get(), l.whenTrue);
            cf.whenTrue = std::move(r.whenTrue);
            return cf;
        }
        if (cond->binaryOp == HirBinaryOp::Or) {
            ConditionFacts l = extractConditionFacts(cond->lhs.get(), baseEnv);
            ConditionFacts r = extractConditionFacts(cond->rhs.get(), l.whenFalse);
            cf.whenFalse = std::move(r.whenFalse);
            return cf;
        }
        return cf;
    case HirExpr::Kind::TypeCheck: {
        SmartCastKey key;
        bool isMut = false;
        if (!tryBuildSmartCastKey(cond->object.get(), key, isMut)) {
            return cf;
        }
        SmartCastFact fact;
        fact.narrowedType = cond->castTargetType;
        fact.narrowedSym = cond->castTargetSym;
        fact.enumVariantOrdinal = cond->checkEnumVariantOrdinal;
        if (!cond->isNegatedCheck) {
            applyFactToEnv(cf.whenTrue, key, fact);
        } else {
            applyFactToEnv(cf.whenFalse, key, fact);
        }
        return cf;
    }
    case HirExpr::Kind::AnyEquals:
        if (!m_symTypeActive) {
            return cf;
        }
        [[fallthrough]];
    case HirExpr::Kind::Equals:
    case HirExpr::Kind::RefEq:
    case HirExpr::Kind::RefNeq: {
        // 动态比较不收窄本实例的类型；形参在其他实例中可能收窄，来源仍须登记
        const bool isSymOnly = cond->kind == HirExpr::Kind::AnyEquals;
        const bool isIdentity = cond->kind == HirExpr::Kind::RefEq || cond->kind == HirExpr::Kind::RefNeq;
        bool isNeg = (cond->kind == HirExpr::Kind::RefNeq);
        const HirExpr* target = nullptr;
        if (cond->rhs && (cond->rhs->kind == HirExpr::Kind::NullLit || cond->rhs->type == m_types.nullableNothingType())) {
            target = cond->lhs.get();
        } else if (cond->lhs && (cond->lhs->kind == HirExpr::Kind::NullLit || cond->lhs->type == m_types.nullableNothingType())) {
            target = cond->rhs.get();
        }
        if (!target) {
            return cf;
        }
        SmartCastKey key;
        bool isMut = false;
        if (!tryBuildSmartCastKey(target, key, isMut)) {
            return cf;
        }
        SmartCastEnv& nullEnv = isNeg ? cf.whenFalse : cf.whenTrue;
        SmartCastEnv& nonNullEnv = isNeg ? cf.whenTrue : cf.whenFalse;
        if (!isSymOnly) {
            SmartCastFact nullFact;
            nullFact.isNullKnown = true;
            applyFactToEnv(nullEnv, key, nullFact);
        }
        const SymTypeId targetSym = m_symTypeActive ? symTypeOf(*target) : INVALID_SYM_TYPE_ID;
        const SymTypeId checkedSym = !m_symTypeActive ? INVALID_SYM_TYPE_ID : (isIdentity ? m_symTypes.nonNull(targetSym) : m_symTypes.nullChecked(targetSym));
        if (target->type != m_types.nullableNothingType() && (isSymOnly ? checkedSym != targetSym : mayBeNullable(target->type, targetSym))) {
            SmartCastFact nonNullFact;
            nonNullFact.narrowedType = isSymOnly ? INVALID_TYPE_ID : m_types.unwrapNullable(target->type);
            nonNullFact.narrowedSym = checkedSym;
            applyFactToEnv(nonNullEnv, key, nonNullFact);
        }
        return cf;
    }
    default:
        return cf;
    }
}

std::unique_ptr<HirExpr> TypeChecker::wrapWithSmartCastIfNeeded(std::unique_ptr<HirExpr> expr, const SmartCastEnv& env, int32_t* outVariantOrdinal) {
    if (outVariantOrdinal) {
        *outVariantOrdinal = -1;
    }
    if (!expr || !m_types.isValid(expr->type)) {
        return expr;
    }
    SmartCastKey key;
    bool isMut = false;
    if (!tryBuildSmartCastKey(expr.get(), key, isMut)) {
        return expr;
    }
    const SmartCastFact* fact = env.find(key);
    if (!fact) {
        return expr;
    }
    if (outVariantOrdinal && fact->enumVariantOrdinal >= 0) {
        *outVariantOrdinal = fact->enumVariantOrdinal;
    }
    TypeId curType = expr->type;
    TypeId curUnwrapped = m_types.unwrapNullable(curType);
    TypeId target = fact->narrowedType;
    bool unwrapNull = false;
    bool narrowType = false;
    if (m_types.isValid(target) && target != curType) {
        if (m_types.isNullable(curType) && !m_types.isNullable(target) && (curUnwrapped == target || isTypeSubtypeOfOrEqual(target, curUnwrapped))) {
            unwrapNull = true;
            narrowType = true;
        } else if (m_types.isNullable(curType) && m_types.isNullable(target) && isTypeSubtypeOfOrEqual(m_types.unwrapNullable(target), curUnwrapped)) {
            narrowType = true;
        } else if (!m_types.isNullable(curType) && !m_types.isNullable(target) && (isTypeSubtypeOfOrEqual(target, curType) || (m_types.get(curType).kind == TypeKind::Interface && m_types.get(target).kind == TypeKind::Interface))) {
            narrowType = (target != curType);
        }
    }
    bool hasEnumOrd = (fact->enumVariantOrdinal >= 0 && m_types.get(curUnwrapped).kind == TypeKind::Enum);
    // 来源按声明级结论改写，与本实例的类型是否恰好变化无关；枚举变体检查只去除可空性
    SymTypeId narrowedSym = INVALID_SYM_TYPE_ID;
    if (m_symTypeActive && hasEnumOrd) {
        narrowedSym = m_symTypes.nonNull(symTypeOf(*expr));
    } else if (m_symTypeActive && m_symTypes.isValid(fact->narrowedSym)) {
        narrowedSym = narrowedSymType(symTypeOf(*expr), curType, fact->narrowedSym, target);
    }
    if (!unwrapNull && !narrowType && !hasEnumOrd) {
        if (m_symTypes.isValid(narrowedSym)) {
            expr->symType = narrowedSym;
        }
        return expr;
    }
    auto sc = std::make_unique<HirExpr>();
    sc->kind = HirExpr::Kind::SmartCastRef;
    sc->loc = expr->loc;
    sc->type = narrowType ? target : (hasEnumOrd ? curUnwrapped : curType);
    if (m_symTypeActive) {
        sc->symType = m_symTypes.isValid(narrowedSym) ? narrowedSym : m_symTypes.unknown();
    }
    sc->checkEnumVariantOrdinal = fact->enumVariantOrdinal;
    sc->object = std::move(expr);
    return sc;
}

TypeChecker::SmartCastEnv TypeChecker::intersectEnvs(const SmartCastEnv& a, const SmartCastEnv& b) {
    SmartCastEnv out;
    for (const auto& [ka, fa] : a.entries) {
        const SmartCastFact* fb = b.find(ka);
        if (!fb) {
            continue;
        }
        SmartCastFact merged;
        merged.isNullKnown = fa.isNullKnown && fb->isNullKnown;
        const SmartCastFact* wider = nullptr;
        if (m_types.isValid(fa.narrowedType) && m_types.isValid(fb->narrowedType)) {
            if (isTypeSubtypeOfOrEqual(fa.narrowedType, fb->narrowedType)) {
                wider = fb;
            } else if (isTypeSubtypeOfOrEqual(fb->narrowedType, fa.narrowedType)) {
                wider = &fa;
            }
            merged.narrowedType = wider != nullptr ? wider->narrowedType : INVALID_TYPE_ID;
        }
        if (m_symTypes.isValid(fa.narrowedSym) && m_symTypes.isValid(fb->narrowedSym)) {
            if (fa.narrowedSym == fb->narrowedSym) {
                merged.narrowedSym = fa.narrowedSym;
            } else if (dependsOnInstance(fa.narrowedSym) || dependsOnInstance(fb->narrowedSym)) {
                // 哪一支更宽取决于实例时，汇合后的来源不能单独采信其中一支
                merged.narrowedSym = commonBranchSymType(fa.narrowedSym, fb->narrowedSym, INVALID_TYPE_ID);
            } else if (wider != nullptr) {
                merged.narrowedSym = wider->narrowedSym;
            }
        }
        if (fa.enumVariantOrdinal >= 0 && fa.enumVariantOrdinal == fb->enumVariantOrdinal) {
            merged.enumVariantOrdinal = fa.enumVariantOrdinal;
        }
        if (merged.isNullKnown || m_types.isValid(merged.narrowedType) || m_symTypes.isValid(merged.narrowedSym) || merged.enumVariantOrdinal >= 0) {
            out.set(ka, merged);
        }
    }
    return out;
}

void TypeChecker::collectAssignedLocalsInStmt(const AstStmt* stmt, std::vector<uint32_t>& outLocals) const {
    if (!stmt) {
        return;
    }
    auto markTargetExpr = [&](const AstExpr* target) {
        const AstExpr* cur = target;
        while (cur && (cur->kind == AstExpr::Kind::MemberAccess || cur->kind == AstExpr::Kind::SafeMemberAccess || cur->kind == AstExpr::Kind::IndexAccess)) {
            cur = cur->object.get();
        }
        if (cur && cur->kind == AstExpr::Kind::Ident) {
            for (size_t si = m_state.scopes.size(); si > 0; --si) {
                auto it = m_state.scopes[si - 1].find(cur->name);
                if (it != m_state.scopes[si - 1].end()) {
                    outLocals.push_back(it->second.id);
                    break;
                }
            }
        }
    };
    switch (stmt->kind) {
    case AstStmt::Kind::Assign:
    case AstStmt::Kind::IncDec:
        markTargetExpr(stmt->target.get());
        collectAssignedLocalsInExpr(stmt->target.get(), outLocals);
        collectAssignedLocalsInExpr(stmt->value.get(), outLocals);
        break;
    case AstStmt::Kind::VarDecl:
    case AstStmt::Kind::DestructureDecl:
        collectAssignedLocalsInExpr(stmt->initExpr.get(), outLocals);
        collectAssignedLocalsInExpr(stmt->delegateExpr.get(), outLocals);
        break;
    case AstStmt::Kind::While:
    case AstStmt::Kind::DoWhile:
        collectAssignedLocalsInExpr(stmt->cond.get(), outLocals);
        collectAssignedLocalsInExpr(stmt->body.get(), outLocals);
        break;
    case AstStmt::Kind::For:
        collectAssignedLocalsInExpr(stmt->iterable.get(), outLocals);
        collectAssignedLocalsInExpr(stmt->body.get(), outLocals);
        break;
    case AstStmt::Kind::Defer:
        collectAssignedLocalsInExpr(stmt->body.get(), outLocals);
        break;
    case AstStmt::Kind::Expr:
        collectAssignedLocalsInExpr(stmt->expr.get(), outLocals);
        break;
    default:
        break;
    }
}

void TypeChecker::collectAssignedLocalsInExpr(const AstExpr* expr, std::vector<uint32_t>& outLocals) const {
    if (!expr) {
        return;
    }
    switch (expr->kind) {
    case AstExpr::Kind::Block:
        for (const auto& st : expr->stmts) {
            collectAssignedLocalsInStmt(st.get(), outLocals);
        }
        collectAssignedLocalsInExpr(expr->tailExpr.get(), outLocals);
        break;
    case AstExpr::Kind::If:
        collectAssignedLocalsInExpr(expr->cond.get(), outLocals);
        collectAssignedLocalsInExpr(expr->thenBranch.get(), outLocals);
        collectAssignedLocalsInExpr(expr->elseBranch.get(), outLocals);
        break;
    case AstExpr::Kind::When:
        collectAssignedLocalsInExpr(expr->whenSubject.get(), outLocals);
        for (const auto& we : expr->whenEntries) {
            for (const auto& wc : we.conditions) {
                collectAssignedLocalsInExpr(wc.expr.get(), outLocals);
            }
            collectAssignedLocalsInExpr(we.body.get(), outLocals);
        }
        break;
    case AstExpr::Kind::Binary:
        collectAssignedLocalsInExpr(expr->lhs.get(), outLocals);
        collectAssignedLocalsInExpr(expr->rhs.get(), outLocals);
        break;
    case AstExpr::Kind::Unary:
    case AstExpr::Kind::TypeCheck:
    case AstExpr::Kind::TypeCast:
        collectAssignedLocalsInExpr(expr->lhs.get(), outLocals);
        collectAssignedLocalsInExpr(expr->operand.get(), outLocals);
        break;
    case AstExpr::Kind::NullAssert:
    case AstExpr::Kind::Propagate:
        collectAssignedLocalsInExpr(expr->operand.get(), outLocals);
        break;
    case AstExpr::Kind::Call:
        collectAssignedLocalsInExpr(expr->callee.get(), outLocals);
        for (const auto& a : expr->callArgs) {
            collectAssignedLocalsInExpr(a.value.get(), outLocals);
        }
        if (expr->trailingLambda && expr->trailingLambda->lambdaBody) {
            collectAssignedLocalsInExpr(expr->trailingLambda->lambdaBody.get(), outLocals);
        }
        break;
    case AstExpr::Kind::Lambda:
        collectAssignedLocalsInExpr(expr->lambdaBody.get(), outLocals);
        break;
    case AstExpr::Kind::MemberAccess:
    case AstExpr::Kind::SafeMemberAccess:
        collectAssignedLocalsInExpr(expr->object.get(), outLocals);
        break;
    case AstExpr::Kind::IndexAccess:
        collectAssignedLocalsInExpr(expr->object.get(), outLocals);
        collectAssignedLocalsInExpr(expr->indexExpr.get(), outLocals);
        for (const auto& ia : expr->indexArgs) {
            collectAssignedLocalsInExpr(ia.get(), outLocals);
        }
        break;
    case AstExpr::Kind::Return:
        collectAssignedLocalsInExpr(expr->returnValue.get(), outLocals);
        break;
    case AstExpr::Kind::StringTemplate:
        for (const auto& te : expr->templateExprs) {
            collectAssignedLocalsInExpr(te.get(), outLocals);
        }
        break;
    default:
        break;
    }
}

bool TypeChecker::stmtContainsBreakOrContinue(const AstStmt* stmt) const {
    if (!stmt) {
        return false;
    }
    switch (stmt->kind) {
    case AstStmt::Kind::While:
    case AstStmt::Kind::DoWhile:
    case AstStmt::Kind::For:
        // 内部循环的 break 跳到内层循环；仅保守假定无标签时不外跳，这里若包含任意 break 保守视为 true
        return exprContainsBreakOrContinue(stmt->body.get());
    case AstStmt::Kind::Defer:
        return exprContainsBreakOrContinue(stmt->body.get());
    case AstStmt::Kind::Expr:
        return exprContainsBreakOrContinue(stmt->expr.get());
    case AstStmt::Kind::Assign:
    case AstStmt::Kind::IncDec:
        return exprContainsBreakOrContinue(stmt->value.get());
    case AstStmt::Kind::VarDecl:
    case AstStmt::Kind::DestructureDecl:
        return exprContainsBreakOrContinue(stmt->initExpr.get());
    default:
        return false;
    }
}

bool TypeChecker::exprContainsBreakOrContinue(const AstExpr* expr) const {
    if (!expr) {
        return false;
    }
    if (expr->kind == AstExpr::Kind::Break) {
        return true;
    }
    switch (expr->kind) {
    case AstExpr::Kind::Block:
        for (const auto& st : expr->stmts) {
            if (stmtContainsBreakOrContinue(st.get())) {
                return true;
            }
        }
        return exprContainsBreakOrContinue(expr->tailExpr.get());
    case AstExpr::Kind::If:
        return exprContainsBreakOrContinue(expr->cond.get()) || exprContainsBreakOrContinue(expr->thenBranch.get()) || exprContainsBreakOrContinue(expr->elseBranch.get());
    case AstExpr::Kind::When:
        for (const auto& we : expr->whenEntries) {
            if (exprContainsBreakOrContinue(we.body.get())) {
                return true;
            }
        }
        return false;
    case AstExpr::Kind::Binary:
        return exprContainsBreakOrContinue(expr->lhs.get()) || exprContainsBreakOrContinue(expr->rhs.get());
    case AstExpr::Kind::Unary:
    case AstExpr::Kind::NullAssert:
    case AstExpr::Kind::Propagate:
        return exprContainsBreakOrContinue(expr->operand.get());
    default:
        return false;
    }
}

bool TypeChecker::resolveTypeOrEnumVariant(const AstTypeName& tn, TypeId subjectType, const std::string& file, TypeId& outType, int32_t& outVariantOrd, bool& outResolvedAsVariant) {
    outType = INVALID_TYPE_ID;
    outVariantOrd = -1;
    outResolvedAsVariant = false;
    auto variant = [&] {
        outResolvedAsVariant = true;
        if (m_collectTemplate || (!m_proof && m_typeParamStack.empty()))
            m_typeFacts[&tn] = logicalSignature(outType) + "." + tn.name.substr(tn.name.rfind('.') + 1);
        return true;
    };
    if (!tn.typeArgs.empty() || tn.arrayLenExpr != nullptr || tn.name == "InlineArray") {
        outType = resolveTypeName(tn, file);
        return m_types.isValid(outType);
    }

    size_t dotPos = tn.name.rfind('.');
    if (dotPos == std::string::npos) {
        if (m_types.isValid(subjectType)) {
            TypeId subjBase = m_types.unwrapNullable(subjectType);
            if (m_types.isValid(subjBase) && m_types.get(subjBase).kind == TypeKind::Enum) {
                const auto& emeta = m_structs[subjBase];
                auto vit = emeta.enumVariantByName.find(tn.name);
                if (vit != emeta.enumVariantByName.end()) {
                    if (tn.isNullable) {
                        diagError(file, tn.loc, "enum variant '" + tn.name + "' is not a standalone type and cannot be nullable");
                    }
                    outType = subjBase;
                    outVariantOrd = static_cast<int32_t>(vit->second);
                    return variant();
                }
            }
        }
        TypeId cur = m_state.currentStructType;
        while (m_types.isValid(cur)) {
            if (m_types.get(cur).kind == TypeKind::Enum) {
                const auto& emeta = m_structs[cur];
                auto vit = emeta.enumVariantByName.find(tn.name);
                if (vit != emeta.enumVariantByName.end()) {
                    if (tn.isNullable) {
                        diagError(file, tn.loc, "enum variant '" + tn.name + "' is not a standalone type and cannot be nullable");
                    }
                    outType = cur;
                    outVariantOrd = static_cast<int32_t>(vit->second);
                    return variant();
                }
            }
            auto sit = m_structs.find(cur);
            cur = (sit != m_structs.end()) ? sit->second.outerTypeId : INVALID_TYPE_ID;
        }
        outType = resolveTypeName(tn, file);
        return m_types.isValid(outType);
    }

    // 含点路径：先查嵌套真实类型，否则解析为 EnumType.Variant
    TypeId exactNamed = lookupNamedType(tn.name, file);
    if (exactNamed != INVALID_TYPE_ID) {
        outType = resolveTypeName(tn, file);
        return m_types.isValid(outType);
    }

    std::string prefix = tn.name.substr(0, dotPos);
    std::string suffix = tn.name.substr(dotPos + 1);
    TypeId candEnum = lookupNamedType(prefix, file);
    if (candEnum != INVALID_TYPE_ID && m_types.get(candEnum).kind == TypeKind::Enum) {
        const auto& emeta = m_structs[candEnum];
        auto vit = emeta.enumVariantByName.find(suffix);
        if (vit != emeta.enumVariantByName.end()) {
            if (tn.isNullable) {
                diagError(file, tn.loc, "enum variant '" + tn.name + "' is not a standalone type and cannot be nullable");
            }
            outType = candEnum;
            outVariantOrd = static_cast<int32_t>(vit->second);
            return variant();
        }
        diagError(file, tn.loc, "enum '" + prefix + "' has no variant '" + suffix + "'");
        return false;
    }

    outType = resolveTypeName(tn, file);
    return m_types.isValid(outType);
}

bool TypeChecker::isSealedSubtreeCovered(TypeId ifaceId, const std::unordered_map<TypeId, bool>& matchedTypes) const {
    auto mt = matchedTypes.find(ifaceId);
    if (mt != matchedTypes.end() && mt->second) {
        return true;
    }
    auto iit = m_interfaces.find(ifaceId);
    if (iit == m_interfaces.end()) {
        return false;
    }
    const auto& im = iit->second;
    if (!im.isSealed || im.hasHiddenSealedSubtype) {
        // 开放子接口未被 is OpenSub 显式覆盖，或存在跨模块剥离的非公开密封子类型时不算穷尽
        return false;
    }
    if (im.directSubInterfaces.empty() && im.directImplementors.empty()) {
        return false;
    }
    for (TypeId subI : im.directSubInterfaces) {
        if (!isSealedSubtreeCovered(subI, matchedTypes)) {
            return false;
        }
    }
    for (TypeId implId : im.directImplementors) {
        auto it = matchedTypes.find(implId);
        if (it == matchedTypes.end() || !it->second) {
            return false;
        }
    }
    return true;
}

bool TypeChecker::isWritableLValue(const AstExpr& expr, std::string& outErrReason) {
    HirLValue dummy;
    // 用浅检查避免对索引表达式重复 typecheck 产生副作用/重复诊断：只检查形态与绑定可变性
    switch (expr.kind) {
    case AstExpr::Kind::This:
        if (m_state.enclosingThisStack.empty()) {
            outErrReason = "'this' is not in scope";
            return false;
        }
        {
            const EnclosingThisCtx* targetCtx = &m_state.enclosingThisStack.back();
            if (!expr.name.empty()) {
                targetCtx = nullptr;
                for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
                    const auto& c = m_state.enclosingThisStack[idx - 1];
                    if (c.typeLabel == expr.name || c.funcLabel == expr.name) {
                        targetCtx = &c;
                        break;
                    }
                }
                if (targetCtx == nullptr) {
                    outErrReason = "unresolved 'this@" + expr.name + "'";
                    return false;
                }
            }
            const auto& tctx = *targetCtx;
            if (!tctx.isClass && (tctx.isMutating || tctx.isCtorOrInit) && hasCrossedBarrierForScope(tctx.scopeIdx)) {
                outErrReason = "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration";
                return false;
            }
            if (!tctx.isClass && !tctx.isMutating && !tctx.isCtorOrInit) {
                outErrReason = "cannot mutate 'this' in non-mutating method";
                return false;
            }
        }
        return true;
    case AstExpr::Kind::Ident: {
        if (m_state.inAccessor && expr.name == "field") {
            if (!m_state.activePropHasBackingField) {
                outErrReason = "property has no backing field";
                return false;
            }
            if (!m_state.inClass && !m_state.inStructMutating) {
                outErrReason = "cannot assign to 'field' inside property getter";
                return false;
            }
            return true;
        }
        if (m_state.inStructCtorOrInit && m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            auto pit = meta.props.find(expr.name);
            if (pit != meta.props.end()) {
                if (pit->second.isVal && (!m_state.inClass || !pit->second.hasBackingField || pit->second.hasCustomGetter)) {
                    outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                return true;
            }
        }
        size_t originScopeIdx = 0;
        if (const LocalBinding* lb = lookupLocal(expr.name, &originScopeIdx)) {
            if (lb->isDelegated) {
                if (lb->isVal) {
                    outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                return true;
            }
            bool crossed = hasCrossedBarrierForScope(originScopeIdx);
            if (lb->isParam && !(expr.name == "this" && !m_state.enclosingThisStack.empty() && m_state.enclosingThisStack.back().isMutating && !crossed)) {
                outErrReason = "cannot reassign function parameter '" + expr.name + "'";
                return false;
            }
            if (lb->isVal) {
                outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                return false;
            }
            if (crossed && !lb->isBoxed) {
                outErrReason = "captured mutable variable '" + expr.name + "' must be boxed";
                return false;
            }
            return true;
        }
        if (!m_state.enclosingThisStack.empty()) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const auto& tctx = m_state.enclosingThisStack[ti - 1];
                auto sit = m_structs.find(tctx.structType);
                if (sit == m_structs.end()) {
                    continue;
                }
                const auto& meta = sit->second;
                auto pit = meta.props.find(expr.name);
                if (pit != meta.props.end()) {
                    bool crossed = hasCrossedBarrierForScope(tctx.scopeIdx);
                    if (!tctx.isClass && (tctx.isMutating || tctx.isCtorOrInit) && crossed) {
                        outErrReason = "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration";
                        return false;
                    }
                    if (!tctx.isClass && !tctx.isMutating && !tctx.isCtorOrInit) {
                        outErrReason = "cannot mutate field '" + expr.name + "' in non-mutating method";
                        return false;
                    }
                    if (pit->second.isVal) {
                        outErrReason = "'val' field '" + expr.name + "' cannot be reassigned";
                        return false;
                    }
                    return true;
                }
            }
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            ensureGlobalTypeResolved(gb, expr.loc);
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
        // 引用类型或单例的成员不要求前缀本身是可写左值，具体由 checkLValue 验证成员可写性与访问器可见性
        if (expr.object) {
            std::string innerErr;
            if (isWritableLValue(*expr.object, innerErr)) {
                return true;
            }
            // 若前缀是引用类型 / 单例 / 表达式（如 Config.x、getCounter().x），延后由 checkLValue 校验
            outErrReason.clear();
            return true;
        }
        outErrReason = "invalid member target";
        return false;
    }
    case AstExpr::Kind::IndexAccess: {
        if (!expr.object) {
            return false;
        }
        if (isWritableLValue(*expr.object, outErrReason)) {
            return true;
        }
        // 引用类型（如 val list = MyList()）若有 operator fun set 同样支持 list[i] = v
        outErrReason.clear();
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
    auto memberSym = [&](const PropMeta& prop, TypeId owner, SymTypeId ownerSym, TypeId type) { return m_symTypeActive ? propSymType(prop, owner, ownerSym, type) : INVALID_SYM_TYPE_ID; };
    switch (expr.kind) {
    case AstExpr::Kind::This: {
        if (m_state.enclosingThisStack.empty()) {
            outErrReason = "'this' cannot be used outside a class or struct";
            return false;
        }
        const EnclosingThisCtx* targetCtx = &m_state.enclosingThisStack.back();
        if (!expr.name.empty()) {
            targetCtx = nullptr;
            for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
                const auto& c = m_state.enclosingThisStack[idx - 1];
                if (c.typeLabel == expr.name || c.funcLabel == expr.name) {
                    targetCtx = &c;
                    break;
                }
            }
            if (targetCtx == nullptr) {
                outErrReason = "unresolved 'this@" + expr.name + "'";
                return false;
            }
        }
        const auto& tctx = *targetCtx;
        out.symType = tctx.symType;
        bool crossed = hasCrossedBarrierForScope(tctx.scopeIdx);
        if (crossed && !tctx.isClass && (tctx.isMutating || tctx.isCtorOrInit)) {
            outErrReason = "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration";
            return false;
        }
        if (requireWritable && !tctx.isClass && ((!tctx.isMutating && !tctx.isCtorOrInit) || crossed)) {
            outErrReason = "cannot mutate 'this' in non-mutating method";
            return false;
        }
        if (crossed || (tctx.isParam && tctx.localId != 0u)) {
            out.rootKind = HirLValue::RootKind::Expr;
            out.rootExpr = buildThisRefExpr(tctx, expr.loc);
            out.rootType = tctx.structType;
            return true;
        }
        // 构造函数（含委托之后的次构造函数体）中的 this 是自身局部变量而不是参数
        if (!tctx.isParam) {
            out.rootKind = HirLValue::RootKind::Local;
            out.rootId = tctx.localId;
        } else if (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) {
            out.rootKind = HirLValue::RootKind::Local;
            out.rootId = m_state.ctorSelfLocalId;
        } else {
            out.rootKind = HirLValue::RootKind::This;
            out.rootId = 0;
        }
        out.rootType = tctx.structType;
        return true;
    }
    case AstExpr::Kind::Ident: {
        if (m_state.inAccessor && expr.name == "field") {
            if (!m_state.activePropHasBackingField) {
                outErrReason = "property has no backing field";
                return false;
            }
            if (requireWritable && !m_state.inClass && !m_state.inStructMutating) {
                outErrReason = "cannot mutate 'field' inside property getter";
                return false;
            }
            out.rootKind = HirLValue::RootKind::This;
            out.rootId = 0;
            out.rootType = m_state.currentStructType;
            HirLValueStep st;
            st.kind = m_state.inClass ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;
            st.loc = expr.loc;
            st.fieldIndex = m_state.activePropFieldIdx;
            st.resultType = m_state.activePropType;
            out.steps.push_back(std::move(st));
            out.symType = m_state.activePropSymType;
            return true;
        }
        auto resolveOwnProp = [&](const StructMeta& meta, const EnclosingThisCtx& tctx) -> bool {
            TypeId ownerId = tctx.structType;
            auto pit = meta.props.find(expr.name);
            if (pit == meta.props.end()) {
                return false;
            }
            const auto& pm = pit->second;
            if (pm.isConst) {
                if (requireWritable) {
                    outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                }
                return false;
            }
            bool isClass = tctx.isClass;
            bool crossed = hasCrossedBarrierForScope(tctx.scopeIdx);
            if (!isClass && (tctx.isMutating || tctx.isCtorOrInit) && crossed) {
                outErrReason = "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration";
                return true;
            }
            if (requireWritable) {
                if (!isClass && (!tctx.isMutating && !tctx.isCtorOrInit)) {
                    outErrReason = "cannot mutate property '" + expr.name + "' in non-mutating method";
                    return true;
                }
                if (!isClass && crossed) {
                    outErrReason = "cannot mutate captured copy of struct property '" + expr.name + "'";
                    return true;
                }
                if (pm.isVal && (!tctx.isCtorOrInit || !pm.hasBackingField || pm.hasCustomGetter)) {
                    outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                    return true;
                }
            }
            if (crossed || (tctx.isParam && tctx.localId != 0u)) {
                out.rootKind = HirLValue::RootKind::Expr;
                out.rootExpr = buildThisRefExpr(tctx, expr.loc);
                out.rootId = 0u;
            } else {
                out.rootKind = (!tctx.isParam) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
                out.rootId = (!tctx.isParam) ? tctx.localId : 0u;
            }
            out.rootType = ownerId;
            HirLValueStep st;
            st.loc = expr.loc;
            st.resultType = meta.logicalFieldType(expr.name, pm.type);
            out.symType = memberSym(pm, ownerId, tctx.symType, st.resultType);
            if (pm.hasCustomSetter || pm.hasCustomGetter) {
                st.kind = HirLValueStep::Kind::PropAccessor;
                st.fieldIndex = pm.physicalFieldIndex;
                st.getterFuncId = pm.getterFuncId;
                st.setterFuncId = pm.setterFuncId;
            } else {
                st.kind = isClass ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;
                st.fieldIndex = pm.physicalFieldIndex;
            }
            out.steps.push_back(std::move(st));
            return true;
        };

        size_t originScopeIdx = 0;
        if (const LocalBinding* lb = lookupLocal(expr.name, &originScopeIdx)) {
            out.symType = lb->symType;
            if (lb->isDelegated) {
                if (requireWritable && lb->isVal) {
                    outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                LocalBinding delStorageLb;
                delStorageLb.id = lb->delegateLocalId;
                delStorageLb.isParam = false;
                delStorageLb.isVal = lb->isVal || !lb->delegateSetMutating;
                delStorageLb.type = lb->delegateType;
                delStorageLb.symType = lb->delegateSymType;
                delStorageLb.isBoxed = lb->isBoxed;
                delStorageLb.boxLocalId = lb->boxLocalId;
                delStorageLb.boxClassType = lb->boxClassType;
                if (lb->isBoxed && lb->boxGetFuncId != INVALID_LIR_ID) {
                    CaptureOrigin boxOrigin = makeLocalCaptureOrigin("$delegate_" + expr.name, delStorageLb, originScopeIdx);
                    out.rootKind = HirLValue::RootKind::Expr;
                    out.rootExpr = buildCapturedStorageReadExpr(boxOrigin, expr.loc);
                    out.rootType = lb->boxClassType;
                    HirLValueStep st;
                    st.kind = HirLValueStep::Kind::PropAccessor;
                    st.loc = expr.loc;
                    st.getterFuncId = lb->boxGetFuncId;
                    st.setterFuncId = lb->boxSetFuncId;
                    st.resultType = lb->type;
                    out.steps.push_back(std::move(st));
                    return true;
                }
                out.rootKind = HirLValue::RootKind::DelegatedLocal;
                out.rootId = lb->delegateLocalId;
                if (hasCrossedBarrierForScope(originScopeIdx)) {
                    out.rootExpr = buildLocalValueReadExpr("$delegate_" + expr.name, delStorageLb, originScopeIdx, expr.loc);
                }
                out.rootType = lb->type;
                out.delegateGetFuncId = lb->delegateGetFuncId;
                out.delegateSetFuncId = lb->delegateSetFuncId;
                out.delegateSetIsMutating = lb->delegateSetMutating;
                return true;
            }
            bool crossed = hasCrossedBarrierForScope(originScopeIdx);
            if (requireWritable) {
                if (lb->isParam && !(expr.name == "this" && !m_state.enclosingThisStack.empty() && m_state.enclosingThisStack.back().isMutating && !crossed)) {
                    outErrReason = "cannot reassign function parameter '" + expr.name + "'";
                    return false;
                }
                if (lb->isVal) {
                    outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                    return false;
                }
                if (crossed && !lb->isBoxed) {
                    outErrReason = "captured mutable variable '" + expr.name + "' must be boxed";
                    return false;
                }
            }
            CaptureOrigin origin = makeLocalCaptureOrigin(expr.name, *lb, originScopeIdx);
            if (lb->isBoxed) {
                auto boxExpr = buildCapturedStorageReadExpr(origin, expr.loc);
                if (boxExpr->kind == HirExpr::Kind::LocalRef || boxExpr->kind == HirExpr::Kind::ParamRef) {
                    out.rootKind = HirLValue::RootKind::Local;
                    out.rootId = boxExpr->symbolId;
                } else {
                    out.rootKind = HirLValue::RootKind::Expr;
                    out.rootExpr = std::move(boxExpr);
                }
                out.rootType = origin.storageType;
                HirLValueStep step;
                step.kind = HirLValueStep::Kind::ClassField;
                step.loc = expr.loc;
                step.fieldIndex = 0u;
                step.resultType = lb->type;
                out.steps.push_back(std::move(step));
                return true;
            }
            if (crossed) {
                out.rootKind = HirLValue::RootKind::Expr;
                out.rootExpr = buildCapturedStorageReadExpr(origin, expr.loc);
                out.rootType = lb->type;
                return true;
            }
            out.rootKind = (expr.name == "this" && m_types.isValid(m_state.currentStructType)) ? HirLValue::RootKind::This : HirLValue::RootKind::Local;
            out.rootId = lb->id;
            out.rootType = lb->type;
            return true;
        }
        if (!m_state.enclosingThisStack.empty()) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const auto& tctx = m_state.enclosingThisStack[ti - 1];
                if (m_types.get(tctx.structType).kind == TypeKind::Interface) {
                    const PropMeta* ipm = nullptr;
                    const auto& im = m_interfaces[tctx.structType];
                    auto pit = im.abstractProps.find(expr.name);
                    if (pit != im.abstractProps.end()) {
                        ipm = &pit->second;
                    } else {
                        for (TypeId sup : im.allSupers) {
                            auto spit = m_interfaces[sup].abstractProps.find(expr.name);
                            if (spit != m_interfaces[sup].abstractProps.end()) {
                                ipm = &spit->second;
                                break;
                            }
                        }
                    }
                    if (ipm != nullptr) {
                        if (isReceiverBlockedByDslMarker(ti - 1)) {
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                        }
                        if (requireWritable && ipm->isVal) {
                            outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                            return false;
                        }
                        out.rootKind = HirLValue::RootKind::Expr;
                        out.rootExpr = buildThisRefExpr(tctx, expr.loc);
                        out.rootType = tctx.structType;
                        HirLValueStep st;
                        st.kind = HirLValueStep::Kind::PropAccessor;
                        st.loc = expr.loc;
                        st.isVirtual = true;
                        st.vcallIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
                        st.getterSlotIdx = ipm->slotIdxGet;
                        st.setterSlotIdx = ipm->slotIdxSet;
                        st.resultType = ipm->type;
                        out.steps.push_back(std::move(st));
                        out.symType = memberSym(*ipm, ipm->declaringInterface, tctx.symType, ipm->type);
                        return true;
                    }
                    continue;
                }
                auto sit = m_structs.find(tctx.structType);
                if (sit != m_structs.end() && sit->second.props.find(expr.name) != sit->second.props.end()) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    bool ok = resolveOwnProp(sit->second, tctx);
                    return ok && outErrReason.empty();
                }
            }
            if (auto backSit = m_structs.find(m_state.enclosingThisStack.back().structType); backSit != m_structs.end()) {
                const auto& meta = backSit->second;
                if (m_types.isValid(meta.companionTypeId)) {
                    const auto& cmeta = m_structs[meta.companionTypeId];
                    auto cpit = cmeta.props.find(expr.name);
                    if (cpit != cmeta.props.end()) {
                        const auto& pm = cpit->second;
                        if (pm.isConst) {
                            if (requireWritable) {
                                outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                            }
                            return false;
                        }
                        if (requireWritable) {
                            if (pm.isVal) {
                                outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                                return false;
                            }
                            if (pm.setterVisibility == AstVisibility::Private && m_state.currentStructType != meta.companionTypeId) {
                                outErrReason = "cannot assign to property '" + expr.name + "' because its setter is private";
                                return false;
                            }
                        }
                        auto sing = std::make_unique<HirExpr>();
                        sing->kind = HirExpr::Kind::GetSingleton;
                        sing->loc = expr.loc;
                        sing->symbolId = cmeta.singletonId;
                        sing->type = meta.companionTypeId;
                        out.rootKind = HirLValue::RootKind::Expr;
                        out.rootType = meta.companionTypeId;
                        out.rootExpr = std::move(sing);
                        out.symType = memberSym(pm, meta.companionTypeId, INVALID_SYM_TYPE_ID, pm.type);
                        HirLValueStep st;
                        st.loc = expr.loc;
                        st.resultType = pm.type;
                        if (pm.hasCustomSetter || pm.hasCustomGetter) {
                            st.kind = HirLValueStep::Kind::PropAccessor;
                            st.fieldIndex = pm.physicalFieldIndex;
                            st.getterFuncId = pm.getterFuncId;
                            st.setterFuncId = pm.setterFuncId;
                        } else {
                            st.kind = HirLValueStep::Kind::ClassField;
                            st.fieldIndex = pm.physicalFieldIndex;
                        }
                        out.steps.push_back(std::move(st));
                        return true;
                    }
                }
            }
        }
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            ensureGlobalTypeResolved(gb, expr.loc);
            out.symType = m_symTypeActive ? concreteSym(gb->type) : INVALID_SYM_TYPE_ID;
            if (gb->isConst) {
                if (requireWritable) {
                    outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                }
                return false;
            }
            if (requireWritable && gb->isVal) {
                outErrReason = "'val' variable '" + expr.name + "' cannot be reassigned";
                return false;
            }
            if (gb->isDelegated) {
                out.rootKind = HirLValue::RootKind::DelegatedGlobal;
                out.rootId = gb->id;
                out.rootType = gb->type;
                out.delegateGetFuncId = gb->getterFuncId;
                out.delegateSetFuncId = gb->setterFuncId;
                out.delegateSetIsMutating = gb->setterIsMutating;
                return true;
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
        if (!expr.object) {
            outErrReason = "invalid member access";
            return false;
        }
        std::string prefixErr;
        if (!checkLValue(*expr.object, out, false, prefixErr)) {
            // 若前缀不是左值（如 Config、函数调用返回值），但求值结果是 Class 或 Interface，仍允许修改其成员
            auto objExprHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
            TypeId ot = objExprHir->type;
            if (!m_types.isValid(ot) || (m_types.get(ot).kind != TypeKind::Class && m_types.get(ot).kind != TypeKind::Interface)) {
                outErrReason = prefixErr.empty() ? "cannot mutate member on temporary value" : prefixErr;
                return false;
            }
            out.rootKind = HirLValue::RootKind::Expr;
            out.rootType = ot;
            out.symType = m_symTypeActive ? symTypeOf(*objExprHir) : INVALID_SYM_TYPE_ID;
            out.rootExpr = std::move(objExprHir);
            out.steps.clear();
        }
        TypeId baseType = out.steps.empty() ? out.rootType : out.steps.back().resultType;
        TypeKind bk = m_types.get(baseType).kind;
        auto tryTopExtPropLValue = [&]() -> bool {
            ExtPropMatch em = lookupExtensionProp(baseType, expr.name, expr.loc);
            if (!em.found || em.isMemberExt || em.prop == nullptr) {
                return false;
            }
            if (requireWritable && (em.prop->isVal || em.prop->setterFuncId == INVALID_LIR_ID)) {
                outErrReason = "'val' extension property '" + expr.name + "' cannot be reassigned";
                return false;
            }
            HirLValueStep st;
            st.kind = HirLValueStep::Kind::PropAccessor;
            st.loc = expr.loc;
            st.getterFuncId = em.prop->getterFuncId;
            st.setterFuncId = em.prop->setterFuncId;
            st.resultType = em.prop->propType;
            out.steps.push_back(std::move(st));
            out.symType = extPropSymType(em, out.symType);
            return true;
        };
        if (bk != TypeKind::Struct && bk != TypeKind::Class && bk != TypeKind::Interface) {
            if (tryTopExtPropLValue()) {
                return true;
            }
            outErrReason = "cannot mutate member '" + expr.name + "' on type '" + m_types.nameOf(baseType) + "'";
            return false;
        }
        if (bk == TypeKind::Struct && requireWritable) {
            // 值类型路径要求根及外层结构体都可写（经由堆装箱 ClassField 的捕获 struct 也是可写的）
            std::string wErr;
            if (out.rootKind == HirLValue::RootKind::Expr && out.steps.empty()) {
                outErrReason = "cannot mutate property on temporary struct value";
                return false;
            }
            HirLValue dummy;
            if (!checkLValue(*expr.object, dummy, true, wErr)) {
                outErrReason = wErr;
                return false;
            }
        }
        if (bk == TypeKind::Interface) {
            const auto& im = m_interfaces[baseType];
            auto findIfaceProp = [&](TypeId iid) -> const PropMeta* {
                auto pit = m_interfaces[iid].abstractProps.find(expr.name);
                if (pit != m_interfaces[iid].abstractProps.end()) {
                    return &pit->second;
                }
                for (TypeId sup : m_interfaces[iid].allSupers) {
                    auto spit = m_interfaces[sup].abstractProps.find(expr.name);
                    if (spit != m_interfaces[sup].abstractProps.end()) {
                        return &spit->second;
                    }
                }
                return nullptr;
            };
            (void)im;
            const PropMeta* ipm = findIfaceProp(baseType);
            if (ipm == nullptr) {
                if (tryTopExtPropLValue()) {
                    return true;
                }
                outErrReason = "interface '" + m_types.nameOf(baseType) + "' has no property '" + expr.name + "'";
                return false;
            }
            if (requireWritable && ipm->isVal) {
                outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                return false;
            }
            HirLValueStep st;
            st.kind = HirLValueStep::Kind::PropAccessor;
            st.loc = expr.loc;
            st.isVirtual = true;
            st.vcallIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
            st.getterSlotIdx = ipm->slotIdxGet;
            st.setterSlotIdx = ipm->slotIdxSet;
            st.resultType = ipm->type;
            out.steps.push_back(std::move(st));
            out.symType = memberSym(*ipm, ipm->declaringInterface, out.symType, ipm->type);
            return true;
        }

        const auto& meta = m_structs[baseType];
        auto pit = meta.props.find(expr.name);
        if (pit == meta.props.end()) {
            if (tryTopExtPropLValue()) {
                return true;
            }
            outErrReason = "type '" + m_types.nameOf(baseType) + "' has no property '" + expr.name + "'";
            return false;
        }
        const auto& pm = pit->second;
        if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(baseType)) {
            outErrReason = "cannot access private property '" + expr.name + "'";
            return false;
        }
        if (pm.isConst) {
            if (requireWritable) {
                outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
            }
            return false;
        }
        if (requireWritable) {
            if (pm.isVal) {
                outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                return false;
            }
            if (pm.setterVisibility == AstVisibility::Private && !isSameOrNestedTypeAccess(baseType)) {
                outErrReason = "cannot assign to property '" + expr.name + "': setter is private";
                return false;
            }
        }
        HirLValueStep st;
        st.loc = expr.loc;
        st.resultType = meta.logicalFieldType(expr.name, pm.type);
        if (pm.hasCustomSetter || pm.hasCustomGetter) {
            st.kind = HirLValueStep::Kind::PropAccessor;
            st.fieldIndex = pm.physicalFieldIndex;
            st.getterFuncId = pm.getterFuncId;
            st.setterFuncId = pm.setterFuncId;
        } else {
            st.kind = (bk == TypeKind::Class) ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;
            st.fieldIndex = pm.physicalFieldIndex;
        }
        out.symType = memberSym(pm, baseType, out.symType, st.resultType);
        out.steps.push_back(std::move(st));
        return true;
    }
    case AstExpr::Kind::IndexAccess: {
        if (!expr.object) {
            outErrReason = "invalid index target";
            return false;
        }
        // 收集所有下标 AST 表达式（单下标在 indexExpr，多下标在 indexArgs）
        std::vector<const AstExpr*> rawIdxAsts;
        if (!expr.indexArgs.empty()) {
            for (const auto& ia : expr.indexArgs) {
                rawIdxAsts.push_back(ia.get());
            }
        } else if (expr.indexExpr) {
            rawIdxAsts.push_back(expr.indexExpr.get());
        }

        // 先尝试作为左值（InlineArray 或 struct 容器），否则作为普通表达式（class/interface 容器）
        HirLValue baseLv;
        std::string baseErr;
        bool baseIsLv = checkLValue(*expr.object, baseLv, false, baseErr);
        TypeId baseType = INVALID_TYPE_ID;
        if (baseIsLv) {
            baseType = baseLv.steps.empty() ? baseLv.rootType : baseLv.steps.back().resultType;
        }
        std::unique_ptr<HirExpr> baseExprHir;
        if (!baseIsLv || !m_types.isValid(baseType)) {
            baseExprHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
            baseType = baseExprHir->type;
        }
        if (!m_types.isValid(baseType)) {
            outErrReason = "invalid index target";
            return false;
        }
        if (m_types.get(baseType).kind == TypeKind::InlineArray) {
            if (!checkLValue(*expr.object, out, requireWritable, outErrReason)) {
                return false;
            }
            if (rawIdxAsts.size() != 1) {
                outErrReason = "InlineArray indexing expects exactly 1 index";
                return false;
            }
            auto idxHir = checkExpr(*rawIdxAsts[0], m_types.intType(), false);
            if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
                diagError(m_currentFile, rawIdxAsts[0]->loc, "array index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
            }
            HirLValueStep st;
            st.kind = HirLValueStep::Kind::Index;
            st.loc = expr.loc;
            st.indexExpr = std::move(idxHir);
            st.resultType = m_types.get(baseType).elemType;
            out.steps.push_back(std::move(st));
            out.symType = m_symTypeActive ? elemSymType(out.symType) : INVALID_SYM_TYPE_ID;
            return true;
        }
        if (m_types.get(baseType).kind == TypeKind::RawArray || (m_types.get(baseType).kind == TypeKind::Class && m_types.get(baseType).isBuiltinArray)) {
            if (rawIdxAsts.size() != 1) {
                outErrReason = "array indexing expects exactly 1 index";
                return false;
            }
            if (baseIsLv) {
                out = std::move(baseLv);
            } else {
                if (!baseExprHir) {
                    baseExprHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
                }
                out.rootKind = HirLValue::RootKind::Expr;
                out.loc = expr.object->loc;
                out.rootType = baseType;
                out.symType = m_symTypeActive ? symTypeOf(*baseExprHir) : INVALID_SYM_TYPE_ID;
                out.rootExpr = std::move(baseExprHir);
            }
            auto idxHir = checkExpr(*rawIdxAsts[0], m_types.intType(), false);
            if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
                diagError(m_currentFile, rawIdxAsts[0]->loc, "array index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
            }
            HirLValueStep st;
            st.kind = HirLValueStep::Kind::RawArrayIndex;
            st.loc = expr.loc;
            st.indexExpr = std::move(idxHir);
            st.resultType = (m_types.get(baseType).kind == TypeKind::RawArray) ? m_types.get(baseType).elemType : m_types.builtinArrayElemType(baseType);
            out.steps.push_back(std::move(st));
            out.symType = m_symTypeActive ? elemSymType(out.symType) : INVALID_SYM_TYPE_ID;
            return true;
        }

        // 自定义 operator fun get(...) / set(..., value)
        std::vector<std::unique_ptr<HirExpr>> idxHirs;
        std::vector<TypeId> idxTypes;
        for (const AstExpr* ia : rawIdxAsts) {
            auto h = checkExpr(*ia, INVALID_TYPE_ID, false);
            idxTypes.push_back(h->type);
            idxHirs.push_back(std::move(h));
        }
        OperatorMatch getM = lookupOperatorMethod(baseType, "get", idxTypes, false);
        TypeId elemType = getM.found ? getM.returnType : INVALID_TYPE_ID;
        std::vector<TypeId> setArgTypes = idxTypes;
        setArgTypes.push_back(elemType);
        OperatorMatch setM = lookupOperatorMethod(baseType, "set", setArgTypes, true);
        if (!setM.found && m_types.isValid(elemType)) {
            std::vector<TypeId> wildSetArgs = idxTypes;
            wildSetArgs.push_back(INVALID_TYPE_ID);
            setM = lookupOperatorMethod(baseType, "set", wildSetArgs, true);
        }
        if (!setM.found && !getM.found) {
            outErrReason = "type '" + m_types.nameOf(baseType) + "' does not define 'operator fun set'";
            return false;
        }
        if (requireWritable && !setM.found) {
            outErrReason = "type '" + m_types.nameOf(baseType) + "' does not define 'operator fun set'";
            return false;
        }
        TypeId setValType = INVALID_TYPE_ID;
        if (setM.found) {
            size_t valParamIdx = setM.isVirtual ? idxTypes.size() : (1u + idxTypes.size());
            if (valParamIdx < setM.paramTypes.size()) {
                setValType = setM.paramTypes[valParamIdx];
            }
        }
        if (!m_types.isValid(elemType) && m_types.isValid(setValType)) {
            elemType = setValType;
        }
        if (m_types.get(baseType).kind == TypeKind::Struct && (!setM.found || setM.isMutating)) {
            if (!checkLValue(*expr.object, out, requireWritable && setM.isMutating, outErrReason)) {
                return false;
            }
        } else if (baseIsLv) {
            out = std::move(baseLv);
        } else {
            out.rootKind = HirLValue::RootKind::Expr;
            out.symType = m_symTypeActive ? symTypeOf(*baseExprHir) : INVALID_SYM_TYPE_ID;
            out.rootExpr = std::move(baseExprHir);
            out.rootType = baseType;
        }
        if (m_symTypeActive) {
            const OperatorMatch& idxOp = setM.found ? setM : getM;
            for (size_t ii = 0; ii < idxHirs.size(); ++ii) {
                if (idxHirs[ii]) {
                    const size_t ci = idxOp.isVirtual ? ii : (ii + 1u);
                    const TypeId expIdxT = ci < idxOp.paramTypes.size() ? idxOp.paramTypes[ci] : INVALID_TYPE_ID;
                    checkExprSymRelation(*idxHirs[ii], operatorParamSymType(idxOp, out.symType, ii), expIdxT);
                }
            }
            out.symType = setM.found ? operatorParamSymType(setM, out.symType, idxTypes.size()) : operatorResultSymType(getM, out.symType);
        }
        HirLValueStep st;
        st.kind = HirLValueStep::Kind::OperatorIndex;
        st.loc = expr.loc;
        st.isVirtual = setM.found ? setM.isVirtual : getM.isVirtual;
        st.vcallIfaceHash = setM.found ? setM.ifaceHash : getM.ifaceHash;
        st.getterFuncId = getM.funcId;
        st.setterFuncId = setM.funcId;
        st.getterSlotIdx = getM.slotIdx;
        st.setterSlotIdx = setM.slotIdx;
        st.indexArgs = std::move(idxHirs);
        st.resultType = elemType;
        st.setterResultType = m_types.isValid(setValType) ? setValType : elemType;
        out.steps.push_back(std::move(st));
        return true;
    }
    default:
        outErrReason = "invalid assignment target";
        return false;
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx,
                                                           const std::vector<SymTypeId>& paramSyms) {
    // 为默认参数提供极简参数上下文：允许引用前面声明的参数（含隐式/显式 this）及全局常量/函数
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    m_state.forbidPrivateDeps = saved.forbidPrivateDeps;
    m_state.privateDepContext = saved.privateDepContext;
    m_state.inPublicInline = saved.inPublicInline;
    auto symOfParam = [&](size_t i) { return i < paramSyms.size() && m_symTypes.isValid(paramSyms[i]) ? paramSyms[i] : (m_symTypeActive ? m_symTypes.unknown() : INVALID_SYM_TYPE_ID); };
    pushScope();
    for (size_t i = 0; i < maxParamIdx && i < paramNames.size(); ++i) {
        if (paramNames[i] == "$dispatch_this") {
            bool dispIsCls = m_types.isValid(paramTypes[i]) && !m_types.isNullable(paramTypes[i]) && m_types.get(paramTypes[i]).kind == TypeKind::Class;
            m_state.enclosingThisStack.push_back(
                EnclosingThisCtx{paramTypes[i], m_state.scopes.size() - 1, static_cast<uint32_t>(i), true, dispIsCls, false, false, m_types.nameOf(paramTypes[i]), "", false, collectDslMarkersForType(paramTypes[i]), symOfParam(i)});
            continue;
        }
        LocalBinding lb;
        lb.id = static_cast<uint32_t>(i);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = paramTypes[i];
        lb.symType = symOfParam(i);
        declareLocal(paramNames[i], lb, expr.loc);
        if (paramNames[i] == "this") {
            bool thisIsCls = m_types.isValid(paramTypes[i]) && !m_types.isNullable(paramTypes[i]) && m_types.get(paramTypes[i]).kind == TypeKind::Class;
            m_state.enclosingThisStack.push_back(
                EnclosingThisCtx{paramTypes[i], m_state.scopes.size() - 1, static_cast<uint32_t>(i), true, thisIsCls, false, false, m_types.nameOf(paramTypes[i]), "", false, collectDslMarkersForType(paramTypes[i]), symOfParam(i)});
        }
    }
    auto res = checkExpr(expr, expectedType, false, symOfParam(maxParamIdx));
    // 把 ParamRef / ThisRef 转为 CallArgParamRef 供调用点读取对应参数槽
    if (res) {
        rewriteDefaultRefs(*res, [](HirExpr& node) {
            if (node.kind == HirExpr::Kind::ThisRef)
                node.symbolId = 0u;
            node.kind = HirExpr::Kind::CallArgParamRef;
        });
    }
    popScope();
    m_state = std::move(saved);
    return res;
}

std::vector<TypeChecker::AstCallArgView> TypeChecker::buildCallArgViews(const std::vector<AstCallArg>& callArgs, const AstExpr* trailingLambda, const std::string& implicitLabel) const {
    std::vector<AstCallArgView> out;
    out.reserve(callArgs.size() + (trailingLambda != nullptr ? 1u : 0u));
    for (const auto& ca : callArgs) {
        out.push_back(AstCallArgView{ca.loc, ca.name, ca.isSpread, ca.value.get(), ""});
    }
    if (trailingLambda != nullptr) {
        out.push_back(AstCallArgView{trailingLambda->loc, "", false, trailingLambda, implicitLabel});
    }
    return out;
}

// 候选筛选与最终绑定共用签名规则，筛选阶段不生成闭包或触发类型推断
static bool matchesReference(const TypeTable& types, std::span<const TypeId> params, TypeId result, bool suspend, const std::vector<TypeId>& expected, TypeId expectedResult, bool expectedSuspend) {
    if (suspend != expectedSuspend || !std::ranges::equal(params, expected))
        return false;
    if (!types.isValid(expectedResult) || !types.isValid(result))
        return true;
    if (expectedResult == types.unitType())
        return result == types.unitType() || result == types.nothingType();
    return result == expectedResult || types.isSubtype(result, expectedResult);
}

bool TypeChecker::canMatchLambdaOrFuncRef(const AstExpr& argAst, TypeId expectedType, int& outMatchScore) const {
    if (!m_types.isValid(expectedType)) {
        return false;
    }
    TypeId expBase = m_types.unwrapNullable(expectedType);
    TypeKind ek = m_types.get(expBase).kind;
    bool isSam = false;
    InterfaceMethodSig samSig;
    const std::vector<TypeId>* expParams = nullptr;
    if (ek == TypeKind::Function) {
        expParams = &m_types.get(expBase).funcParamTypes;
    } else if (ek == TypeKind::Interface) {
        if (!extractFunInterfaceMethodSig(expBase, samSig)) {
            return false;
        }
        isSam = true;
        expParams = &samSig.paramTypes;
    } else {
        return false;
    }

    if (argAst.kind == AstExpr::Kind::Lambda) {
        size_t explicitExpCount = expParams->size();
        if (ek == TypeKind::Function && m_types.get(expBase).isReceiverFunc && explicitExpCount > 0) {
            explicitExpCount -= 1;
        }
        if (!argAst.hasExplicitArrow && argAst.lambdaParams.empty()) {
            if (explicitExpCount > 1) {
                return false;
            }
        } else if (argAst.hasExplicitArrow && argAst.lambdaParams.empty()) {
            if (explicitExpCount != 0) {
                return false;
            }
        } else {
            if (argAst.lambdaParams.size() != explicitExpCount) {
                return false;
            }
        }
        outMatchScore = isSam ? 18 : 20;
        return true;
    }

    if (argAst.kind == AstExpr::Kind::FuncRef) {
        outMatchScore = isSam ? 18 : 20;
        const auto& name = argAst.name;
        const TypeId ret = isSam ? samSig.returnType : m_types.get(expBase).funcReturnType;
        const bool suspend = isSam ? samSig.isSuspend : m_types.get(expBase).isSuspend;
        auto matches = [&](std::span<const TypeId> params, TypeId result, bool suspends) { return matchesReference(m_types, params, result, suspends, *expParams, ret, suspend); };
        auto matchesMethod = [&](const StructMeta& meta) {
            auto it = meta.methodOverloads.find(name);
            if (it == meta.methodOverloads.end())
                return true;
            return std::ranges::any_of(it->second, [&](uint32_t id) {
                const auto sig = logicalMethod(meta, id);
                return !sig.paramTypes.empty() && matches(std::span(sig.paramTypes).subspan(1), sig.returnType, sig.isSuspend);
            });
        };
        // 复杂接收器留到最终绑定求值，避免在试配时重复检查表达式
        if (argAst.hasQualifier) {
            if (argAst.object && argAst.object->kind == AstExpr::Kind::Ident) {
                if (const auto* receiver = lookupLocal(argAst.object->name)) {
                    auto it = m_structs.find(receiver->type);
                    if (it != m_structs.end())
                        return matchesMethod(it->second);
                }
            }
            return true;
        }
        if (const auto* locals = lookupLocalFuncOverloads(name)) {
            return std::ranges::any_of(*locals, [&](uint32_t id) {
                const auto& sig = *m_localFuncs[id];
                return matches(sig.paramTypes, sig.returnType, m_hirMod->localContracts[id].isSuspend);
            });
        }
        for (auto it = m_state.enclosingThisStack.rbegin(); it != m_state.enclosingThisStack.rend(); ++it) {
            auto meta = m_structs.find(it->structType);
            if (meta != m_structs.end() && (meta->second.methodOverloads.contains(name) || meta->second.genericMethods.contains(name)))
                return matchesMethod(meta->second);
        }
        const auto* scope = currentFileScope();
        const auto candidates = visibleFunctions(name, scope);
        if (std::ranges::any_of(candidates, [&](uint32_t id) {
                const auto& sig = m_funcSigs[id];
                return matches(sig.paramTypes, sig.returnType, sig.isSuspend);
            }))
            return true;
        // 泛型实参在最终绑定时推断，先核对声明的挂起能力
        const auto& lookup = scope && scope->exactImports.contains(name) ? scope->exactImports.at(name).second : name;
        for (const auto* key : {&lookup, &name}) {
            auto it = m_genericFuncs.find(*key);
            if (it == m_genericFuncs.end())
                continue;
            for (const auto& tmpl : it->second) {
                const auto* decl = tmpl.astDecl;
                if (decl && decl->isSuspend == suspend && matchSymbolInCurrentFile(decl->name, tmpl.ownerModule, tmpl.ownerNamespace, tmpl.ownerFileId, decl->visibility, tmpl.isPublishedApi, name) > 0)
                    return true;
            }
        }
        return candidates.empty() && !m_genericFuncs.contains(lookup) && !m_genericFuncs.contains(name);
    }
    return false;
}

int TypeChecker::matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>* precheckedArgTypes, uint32_t& outMatchedId, std::vector<uint32_t>& outEvalOrderParamIdx,
                               const SourceLoc& callLoc, const std::string& funcDisplayName, const StructMeta* ownerMeta) {
    struct CandFit {
        uint32_t id = 0;
        int score = 0;
        int defaultsUsed = 0;
        std::vector<uint32_t> paramMap;
    };

    std::vector<CandFit> shapeMatches;
    for (uint32_t cid : candidates) {
        const auto& sig = m_funcSigs[cid];
        size_t paramOffset = (sig.isStructMethod || sig.isClassMethod) ? 1u : 0u;
        size_t captureTail = sig.captureTailCount;
        size_t userParamCount = (sig.paramTypes.size() >= paramOffset + captureTail) ? (sig.paramTypes.size() - paramOffset - captureTail) : 0u;
        std::vector<bool> assigned(userParamCount, false);
        std::vector<uint32_t> pmap;
        pmap.reserve(callArgs.size());

        bool ok = true;
        int32_t varargUserIdx = (sig.varargParamIndex >= 0 && static_cast<size_t>(sig.varargParamIndex) >= paramOffset) ? static_cast<int32_t>(static_cast<size_t>(sig.varargParamIndex) - paramOffset) : -1;
        bool hasTrailingAfterVararg = (varargUserIdx >= 0 && static_cast<size_t>(varargUserIdx) + 1u == userParamCount - 1u);
        size_t posArgLimit = callArgs.size();
        bool lastIsTrailingForVararg = false;
        if (hasTrailingAfterVararg && !callArgs.empty() && callArgs.back().name.empty() && !callArgs.back().isSpread && callArgs.back().value != nullptr &&
            (callArgs.back().value->kind == AstExpr::Kind::Lambda || callArgs.back().value->kind == AstExpr::Kind::FuncRef)) {
            lastIsTrailingForVararg = true;
            posArgLimit = callArgs.size() - 1u;
        }
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            const auto& ca = callArgs[ai];
            if (lastIsTrailingForVararg && ai == posArgLimit) {
                assigned[userParamCount - 1u] = true;
                pmap.push_back(static_cast<uint32_t>(paramOffset + userParamCount - 1u));
                continue;
            }
            if (ca.name.empty()) {
                if (varargUserIdx >= 0 && static_cast<int32_t>(ai) >= varargUserIdx) {
                    assigned[static_cast<size_t>(varargUserIdx)] = true;
                    pmap.push_back(static_cast<uint32_t>(paramOffset + static_cast<size_t>(varargUserIdx)));
                    continue;
                }
                if (ca.isSpread) {
                    ok = false;
                    break;
                }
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
                if (ca.isSpread && static_cast<int32_t>(found) != varargUserIdx) {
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
                if (static_cast<int32_t>(pi) == varargUserIdx) {
                    continue; // vararg 允许 0 个实参
                }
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
            const auto* v = callArgs[ai].value;
            if (v && v->kind != AstExpr::Kind::IntLit && v->kind != AstExpr::Kind::FloatLit && v->kind != AstExpr::Kind::Lambda && v->kind != AstExpr::Kind::FuncRef) {
                auto tmpHir = checkExpr(*v, INVALID_TYPE_ID, false);
                localPrechecked[ai] = tmpHir->type;
            }
        }
        precheckedArgTypes = &localPrechecked;
    }

    std::vector<CandFit> typeMatches;
    for (auto& cand : shapeMatches) {
        const auto& sig = m_funcSigs[cand.id];
        const std::vector<TypeId>* logicalPT = nullptr;
        if (ownerMeta != nullptr) {
            auto lpit = ownerMeta->logicalMethodParamTypes.find(cand.id);
            if (lpit != ownerMeta->logicalMethodParamTypes.end()) {
                logicalPT = &lpit->second;
            }
        }
        bool ok = true;
        int totalScore = 0;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            uint32_t pidx = cand.paramMap[ai];
            TypeId expected = (logicalPT != nullptr && pidx < logicalPT->size()) ? (*logicalPT)[pidx] : sig.paramTypes[pidx];
            const AstExpr& argAst = *callArgs[ai].value;
            if (argAst.kind == AstExpr::Kind::IntLit || argAst.kind == AstExpr::Kind::FloatLit) {
                uint64_t dummyBits = 0;
                std::string dummyErr;
                if (!checkLiteralFitsType(argAst, expected, dummyBits, dummyErr)) {
                    ok = false;
                    break;
                }
                totalScore += scoreLiteralSpecificity(argAst, expected);
            } else if (argAst.kind == AstExpr::Kind::Lambda || argAst.kind == AstExpr::Kind::FuncRef) {
                int lfScore = 0;
                if (!canMatchLambdaOrFuncRef(argAst, expected, lfScore)) {
                    ok = false;
                    break;
                }
                totalScore += lfScore;
            } else {
                TypeId at = (*precheckedArgTypes)[ai];
                if (m_types.isValid(at) && m_types.isValid(expected) && !m_types.isSubtype(at, expected)) {
                    ok = false;
                    break;
                }
                if (at == expected) {
                    totalScore += 20;
                } else if (expected == m_types.anyRefType()) {
                    totalScore += 6;
                } else {
                    totalScore += 12;
                }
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

const TypeChecker::InterfaceMethodSig* TypeChecker::matchInterfaceMethodOverload(const std::vector<const InterfaceMethodSig*>& candidates, const std::vector<AstCallArgView>& callArgs, const SourceLoc& callLoc,
                                                                                 const std::string& funcDisplayName) {
    struct CandFit {
        const InterfaceMethodSig* sig = nullptr;
        int score = 0;
        int defaultsUsed = 0;
        std::vector<size_t> paramMap;
    };

    std::vector<CandFit> shapeMatches;
    for (const auto* ms : candidates) {
        if (ms == nullptr) {
            continue;
        }
        size_t userParamCount = ms->paramTypes.size();
        std::vector<bool> assigned(userParamCount, false);
        std::vector<size_t> pmap;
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
                pmap.push_back(ai);
            } else {
                size_t found = userParamCount;
                for (size_t pi = 0; pi < userParamCount; ++pi) {
                    if (ms->paramNames[pi] == ca.name) {
                        found = pi;
                        break;
                    }
                }
                if (found >= userParamCount || assigned[found]) {
                    ok = false;
                    break;
                }
                assigned[found] = true;
                pmap.push_back(found);
            }
        }
        if (!ok) {
            continue;
        }
        int defaultsUsed = 0;
        for (size_t pi = 0; pi < userParamCount; ++pi) {
            if (!assigned[pi]) {
                if (pi >= ms->paramDefaults.size() || ms->paramDefaults[pi] == nullptr) {
                    ok = false;
                    break;
                }
                ++defaultsUsed;
            }
        }
        if (ok) {
            shapeMatches.push_back(CandFit{ms, 0, defaultsUsed, std::move(pmap)});
        }
    }

    if (shapeMatches.empty()) {
        diagError(m_currentFile, callLoc, "no overload of interface method '" + funcDisplayName + "' matches the provided arguments");
        return nullptr;
    }
    if (shapeMatches.size() == 1) {
        return shapeMatches[0].sig;
    }

    std::vector<TypeId> prechecked(callArgs.size(), INVALID_TYPE_ID);
    for (size_t ai = 0; ai < callArgs.size(); ++ai) {
        const auto* v = callArgs[ai].value;
        if (v && v->kind != AstExpr::Kind::IntLit && v->kind != AstExpr::Kind::FloatLit && v->kind != AstExpr::Kind::Lambda && v->kind != AstExpr::Kind::FuncRef) {
            auto tmpHir = checkExpr(*v, INVALID_TYPE_ID, false);
            prechecked[ai] = tmpHir->type;
        }
    }

    std::vector<CandFit> typeMatches;
    for (auto& cand : shapeMatches) {
        bool ok = true;
        int totalScore = 0;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            TypeId expected = cand.sig->paramTypes[cand.paramMap[ai]];
            const AstExpr& argAst = *callArgs[ai].value;
            if (argAst.kind == AstExpr::Kind::IntLit || argAst.kind == AstExpr::Kind::FloatLit) {
                uint64_t dummyBits = 0;
                std::string dummyErr;
                if (!checkLiteralFitsType(argAst, expected, dummyBits, dummyErr)) {
                    ok = false;
                    break;
                }
                totalScore += scoreLiteralSpecificity(argAst, expected);
            } else if (argAst.kind == AstExpr::Kind::Lambda || argAst.kind == AstExpr::Kind::FuncRef) {
                int lfScore = 0;
                if (!canMatchLambdaOrFuncRef(argAst, expected, lfScore)) {
                    ok = false;
                    break;
                }
                totalScore += lfScore;
            } else {
                TypeId at = prechecked[ai];
                if (m_types.isValid(at) && m_types.isValid(expected) && !m_types.isSubtype(at, expected)) {
                    ok = false;
                    break;
                }
                if (at == expected) {
                    totalScore += 20;
                } else if (expected == m_types.anyRefType()) {
                    totalScore += 6;
                } else {
                    totalScore += 12;
                }
            }
        }
        if (ok) {
            cand.score = totalScore - cand.defaultsUsed;
            typeMatches.push_back(cand);
        }
    }

    if (typeMatches.empty()) {
        diagError(m_currentFile, callLoc, "argument type mismatch in call to interface method '" + funcDisplayName + "'");
        return nullptr;
    }

    int bestScore = typeMatches[0].score;
    for (size_t i = 1; i < typeMatches.size(); ++i) {
        if (typeMatches[i].score > bestScore) {
            bestScore = typeMatches[i].score;
        }
    }
    std::vector<const InterfaceMethodSig*> bests;
    for (const auto& c : typeMatches) {
        if (c.score == bestScore) {
            bests.push_back(c.sig);
        }
    }
    if (bests.size() > 1) {
        diagError(m_currentFile, callLoc, "overload resolution ambiguity for '" + funcDisplayName + "'");
        return nullptr;
    }
    return bests[0];
}

std::vector<HirCallArgInit> TypeChecker::checkAndOrderCallArgs(const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>& inParamTypes, const std::vector<std::string>& inParamNames,
                                                               const std::vector<const AstExpr*>& inParamDefaults, size_t paramOffset, const std::vector<ExternalParamMode>* inExternalParamModes, const FuncSig* inlineCalleeSig,
                                                               const CallArgSyms& argSyms) {
    // 拷贝参数签名，防止求值参数（如 SAM 包装生成注册函数）触发 m_funcSigs 扩容导致引用悬空
    const std::vector<TypeId> paramTypes = inParamTypes;
    const std::vector<std::string> paramNames = inParamNames;
    const std::vector<const AstExpr*> paramDefaults = inParamDefaults;
    const std::vector<ExternalParamMode> extModes = inExternalParamModes ? *inExternalParamModes : std::vector<ExternalParamMode>{};
    bool hasDefaults = std::ranges::any_of(paramDefaults, [](auto expr) { return expr != nullptr; });
    auto calleeFile = hasDefaults && inlineCalleeSig ? inlineCalleeSig->sourceFile : std::string{};
    auto defaultOwner = inlineCalleeSig ? inlineCalleeSig->ownerModule : std::string{};
    GenericTypeArgScope defaultScope;
    if (hasDefaults && inlineCalleeSig)
        defaultScope.bindings = inlineCalleeSig->typeParamBindings;
    if (hasDefaults && paramOffset && !inParamTypes.empty()) {
        if (auto owner = m_structs.find(inParamTypes.front()); owner != m_structs.end()) {
            const auto& origins = owner->second.inheritedMembers;
            if (inlineCalleeSig && origins.contains(inlineCalleeSig->id)) {
                const auto iface = origins.at(inlineCalleeSig->id).iface;
                defaultScope = interfaceTypeScope(iface);
                calleeFile = m_interfaces.at(iface).sourceFile;
                defaultOwner = m_interfaces.at(iface).ownerModule;
            } else {
                defaultScope.bindings.insert(owner->second.typeParamBindings.begin(), owner->second.typeParamBindings.end());
            }
        }
        if (!inlineCalleeSig)
            if (auto iface = m_interfaces.find(inParamTypes.front()); iface != m_interfaces.end()) {
                calleeFile = iface->second.sourceFile;
                defaultOwner = iface->second.ownerModule;
                defaultScope = interfaceTypeScope(iface->first);
            }
    }
    const bool calleeIsInline = (inlineCalleeSig != nullptr && inlineCalleeSig->isInline);
    const std::vector<bool> calleeParamNoinline = calleeIsInline ? inlineCalleeSig->paramIsNoinline : std::vector<bool>{};
    const std::vector<bool> calleeParamCrossinline = calleeIsInline ? inlineCalleeSig->paramIsCrossinline : std::vector<bool>{};
    const int32_t varargFullIdx = (inlineCalleeSig != nullptr) ? inlineCalleeSig->varargParamIndex : -1;
    const TypeId varargElemType = (inlineCalleeSig != nullptr) ? inlineCalleeSig->varargElemType : INVALID_TYPE_ID;
    const int32_t varargUserIdx = (varargFullIdx >= 0 && static_cast<size_t>(varargFullIdx) >= paramOffset) ? static_cast<int32_t>(static_cast<size_t>(varargFullIdx) - paramOffset) : -1;
    size_t userCount = paramTypes.size() - paramOffset;
    auto expectedSymAt = [&](size_t fullPi) { return fullPi < argSyms.params.size() ? argSyms.params[fullPi] : INVALID_SYM_TYPE_ID; };
    std::vector<bool> provided(userCount, false);
    std::vector<HirCallArgInit> result;
    result.reserve(userCount);

    std::vector<AstCallArgView> varargViews;
    bool hasTrailingAfterVararg = (varargUserIdx >= 0 && static_cast<size_t>(varargUserIdx) + 1u == userCount - 1u);
    bool lastIsTrailingForVararg = hasTrailingAfterVararg && !callArgs.empty() && callArgs.back().name.empty() && !callArgs.back().isSpread && callArgs.back().value != nullptr &&
                                   (callArgs.back().value->kind == AstExpr::Kind::Lambda || callArgs.back().value->kind == AstExpr::Kind::FuncRef);
    SourceLoc varargLoc = !callArgs.empty() ? callArgs[0].loc : SourceLoc{1, 1, 0, 0};

    for (size_t ai = 0; ai < callArgs.size(); ++ai) {
        const auto& ca = callArgs[ai];
        size_t targetPi = ai;
        if (lastIsTrailingForVararg && ai + 1u == callArgs.size()) {
            targetPi = userCount - 1u;
        } else if (!ca.name.empty()) {
            targetPi = userCount;
            for (size_t pi = 0; pi < userCount; ++pi) {
                if (paramNames[paramOffset + pi] == ca.name) {
                    targetPi = pi;
                    break;
                }
            }
        } else if (varargUserIdx >= 0 && static_cast<int32_t>(ai) >= varargUserIdx) {
            targetPi = static_cast<size_t>(varargUserIdx);
        }
        if (varargUserIdx >= 0 && static_cast<int32_t>(targetPi) == varargUserIdx) {
            varargViews.push_back(ca);
            provided[targetPi] = true;
            continue;
        }
        if (ca.isSpread) {
            diagError(m_currentFile, ca.loc, "spread operator '*' can only be used for a 'vararg' parameter");
        }
        if (targetPi >= userCount) {
            continue;
        }
        provided[targetPi] = true;
        TypeId expected = paramTypes[paramOffset + targetPi];
        const SymTypeId expectedSym = expectedSymAt(paramOffset + targetPi);
        bool isMutPtrParam = (paramOffset == 0u && targetPi < extModes.size() && extModes[targetPi] == ExternalParamMode::MutPtr);
        if (isMutPtrParam) {
            HirLValue lv;
            std::string lvErr;
            if (!ca.value || !checkLValue(*ca.value, lv, true, lvErr)) {
                diagError(m_currentFile, ca.loc, "argument for @MutablePointer parameter '" + paramNames[paramOffset + targetPi] + "' must be a writable lvalue" + (lvErr.empty() ? "" : (": " + lvErr)));
                std::unique_ptr<HirExpr> fallback = ca.value ? checkExpr(*ca.value, expected, false) : std::make_unique<HirExpr>();
                result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + targetPi), std::move(fallback)});
                continue;
            }
            TypeId lvType = lv.steps.empty() ? lv.rootType : lv.steps.back().resultType;
            if (m_types.isValid(expected) && m_types.isValid(lvType) && lvType != expected) {
                diagError(m_currentFile, ca.loc, "argument type mismatch for @MutablePointer parameter '" + paramNames[paramOffset + targetPi] + "': expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(lvType) + "'");
            } else if (m_types.isValid(expected) && m_types.isValid(lvType) && hasErasedSymParamInScope()) {
                const SymTypeId expSym = m_symTypes.isValid(expectedSym) ? expectedSym : independentConcreteSym(expected);
                if (!symTypesEqual(lv.symType, expSym)) {
                    markCurrentBodyUnproven();
                }
            }
            HirCallArgInit init;
            init.paramIndex = static_cast<uint32_t>(paramOffset + targetPi);
            init.isMutPtr = true;
            init.mutPtrLValue = std::move(lv);
            result.push_back(std::move(init));
            continue;
        }
        std::unique_ptr<HirExpr> valHir;
        TypeId expBase = m_types.isValid(expected) ? m_types.unwrapNullable(expected) : INVALID_TYPE_ID;
        bool isInlinedParam = false;
        bool isCrossinlineParam = false;
        if (calleeIsInline) {
            size_t fullPi = paramOffset + targetPi;
            bool isNo = (fullPi < calleeParamNoinline.size()) && calleeParamNoinline[fullPi];
            isCrossinlineParam = (fullPi < calleeParamCrossinline.size()) && calleeParamCrossinline[fullPi];
            isInlinedParam = !isNo && m_types.isValid(expBase) && m_types.get(expBase).kind == TypeKind::Function;
        }
        if ((ca.value->kind == AstExpr::Kind::Lambda || ca.value->kind == AstExpr::Kind::FuncRef) && m_types.isValid(expBase) && m_types.get(expBase).kind == TypeKind::Interface && m_interfaces[expBase].isFunInterface) {
            valHir = wrapSamLambdaOrFuncRef(expBase, *ca.value, ca.loc, ca.implicitLabel, m_symTypes.unwrapNullable(expectedSym));
            valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
        } else if (ca.value->kind == AstExpr::Kind::Lambda && (isInlinedParam || !ca.implicitLabel.empty())) {
            ExpectedSymScope symScope(*this, expectedSym);
            valHir = checkLambdaExpr(*ca.value, expected, ca.implicitLabel, isInlinedParam, isCrossinlineParam);
        } else {
            bool savedAllowForward = m_state.allowingInlineParamForward;
            if (isInlinedParam && ca.value->kind == AstExpr::Kind::Ident) {
                if (const LocalBinding* fwdLb = lookupLocal(ca.value->name)) {
                    if (fwdLb->isInlinedFuncParam && isCrossinlineParam && !fwdLb->isCrossinlineFuncParam) {
                        diagError(m_currentFile, ca.loc, "cannot pass non-crossinline inline parameter '" + ca.value->name + "' to a 'crossinline' parameter");
                    }
                }
                m_state.allowingInlineParamForward = true;
            }
            valHir = checkExpr(*ca.value, expected, false, expectedSym);
            m_state.allowingInlineParamForward = savedAllowForward;
        }
        if (m_types.isValid(expected) && m_types.isValid(valHir->type) && !m_types.isSubtype(valHir->type, expected)) {
            diagError(m_currentFile, ca.loc, "argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(valHir->type) + "'");
        } else if (m_types.isValid(expected)) {
            checkExprSymRelation(*valHir, expectedSym, expected);
        }
        valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
        result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + targetPi), std::move(valHir)});
    }

    if (varargUserIdx >= 0) {
        SymTypeId varargElemSym = expectedSymAt(static_cast<size_t>(varargFullIdx));
        if (m_symTypes.isValid(varargElemSym)) {
            const SymTypeNode& listNode = m_symTypes.get(varargElemSym);
            varargElemSym = listNode.kind == SymTypeKind::Generic && listNode.args.size() == 1u ? listNode.args[0] : m_symTypes.unknown();
        }
        auto listExpr = buildVarargListExpr(varargElemType, varargViews, varargLoc, varargElemSym);
        TypeId expectedList = paramTypes[paramOffset + static_cast<size_t>(varargUserIdx)];
        listExpr = coerceExprToType(std::move(listExpr), expectedList, varargLoc, nullptr);
        result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + static_cast<size_t>(varargUserIdx)), std::move(listExpr)});
        provided[static_cast<size_t>(varargUserIdx)] = true;
    }

    // 默认实参按被调声明的名字书写，却在调用方环境中求值：保留调用方仍有效的声明，只让被调形参可按名引用
    auto defaultSymScopes = [&]() {
        std::vector<SymTypeParamScope> scopes;
        if (!m_symTypeActive) {
            return scopes;
        }
        for (const auto& sc : m_symTypeParamStack) {
            scopes.emplace_back().frame = sc.frame;
        }
        auto& callee = scopes.emplace_back();
        callee.bindings = argSyms.typeParams;
        callee.hidesOuterParams = argSyms.openDecl;
        return scopes;
    };
    for (size_t pi = 0; pi < userCount; ++pi) {
        if (!provided[pi] && paramDefaults[paramOffset + pi] != nullptr) {
            TypeId expected = paramTypes[paramOffset + pi];
            // 依赖声明的默认值须在隔离上下文中绑定，契约按实际展开的代码另行登记
            if (!m_suppressImportRecording && !defaultOwner.empty() && defaultOwner != m_moduleName)
                m_defaultUses.insert(paramDefaults[paramOffset + pi]);
            auto callerFile = m_currentFile;
            if (!calleeFile.empty())
                m_currentFile = calleeFile;
            auto callerTypes = std::move(m_typeParamStack);
            m_typeParamStack.push_back(defaultScope);
            std::unique_ptr<HirExpr> defHir;
            {
                SymEnvironment calleeEnv(*this, defaultSymScopes(), m_symTypeActive);
                defHir = checkDefaultExprImpl(*paramDefaults[paramOffset + pi], expected, paramTypes, paramNames, paramOffset + pi, argSyms.params);
            }
            m_typeParamStack = std::move(callerTypes);
            m_currentFile = callerFile;
            if (m_types.isValid(expected) && m_types.isValid(defHir->type) && !m_types.isSubtype(defHir->type, expected)) {
                diagError(m_currentFile, paramDefaults[paramOffset + pi]->loc, "default argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(defHir->type) + "'");
            } else if (m_types.isValid(expected)) {
                checkExprSymRelation(*defHir, expectedSymAt(paramOffset + pi), expected);
            }
            defHir = coerceExprToType(std::move(defHir), expected, paramDefaults[paramOffset + pi]->loc, nullptr);
            auto slot = static_cast<uint32_t>(paramOffset + pi);
            result.push_back(HirCallArgInit{slot, std::move(defHir), slot});
        }
    }
    return result;
}

std::unique_ptr<HirStmt> TypeChecker::checkLocalFuncStmt(const AstFuncDecl& decl) {
    ScopedLexicalTag lfnTag(m_state, "lfn");
    auto out = std::make_unique<HirStmt>();
    out->kind = HirStmt::Kind::LocalFunc;
    out->loc = decl.loc;

    if (decl.isMutating || decl.isInfix) {
        diagError(m_currentFile, decl.loc, "local function cannot be marked 'mutating' or 'infix'");
    }
    validateSuspendFuncDecl(decl, m_currentFile, true);

    rejectAlignAnnotation(decl.annotations, m_currentFile);
    rejectInteropAnnotations(decl.annotations, m_currentFile);
    uint32_t lfId = static_cast<uint32_t>(m_hirMod->localContracts.size());
    m_hirMod->localContracts.push_back({decl.isSuspend});
    auto lf = std::make_unique<LocalFuncInfo>();
    lf->id = lfId;
    lf->name = decl.name;
    lf->barrierScopeDepth = m_state.scopes.size();

    auto hirFn = makeNestedFunction(lfId, decl.loc);
    hirFn->name = decl.name;
    hirFn->isExprBody = decl.isExprBody;
    hirFn->isSuspend = m_hirMod->localContracts[lfId].isSuspend;

    for (size_t pi = 0; pi < decl.params.size(); ++pi) {
        rejectAlignAnnotation(decl.params[pi].annotations, m_currentFile);
        rejectInteropAnnotations(decl.params[pi].annotations, m_currentFile);
        TypeId pt = resolveTypeName(decl.params[pi].type, m_currentFile);
        lf->paramNames.push_back(decl.params[pi].name);
        lf->paramTypes.push_back(pt);
        lf->paramSymTypes.push_back(m_symTypeActive ? resolveSymTypeName(decl.params[pi].type, m_currentFile) : concreteSym(pt));
        lf->paramDefaults.push_back(decl.params[pi].defaultValue.get());
        hirFn->params.push_back(HirParam{static_cast<uint32_t>(pi), decl.params[pi].loc, decl.params[pi].name, pt});
    }
    lf->nextLocalId = static_cast<uint32_t>(decl.params.size());

    if (decl.hasReturnType) {
        lf->returnType = resolveTypeName(decl.returnType, m_currentFile);
        lf->returnSymType = m_symTypeActive ? resolveSymTypeName(decl.returnType, m_currentFile) : concreteSym(lf->returnType);
        lf->returnTypeKnown = true;
    } else if (!decl.isExprBody) {
        lf->returnType = m_types.unitType();
        lf->returnSymType = concreteSym(lf->returnType);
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
    const SymTypeId savedRetSym = m_state.currentReturnSym;
    auto savedLoops = std::move(m_state.loops);
    int savedDefer = m_state.deferDepth;
    auto savedDeferBases = std::move(m_state.deferLoopBases);
    bool savedInCtor = m_state.inStructCtorOrInit;
    bool savedMut = m_state.inStructMutating;
    bool savedAccessor = m_state.inAccessor;
    bool savedInGlobalInit = m_state.inGlobalInit;
    bool savedInSuspend = m_state.inSuspend;
    bool savedDeferBoundary = m_state.inDeferBoundary;
    SmartCastEnv savedSmartCasts = std::move(m_state.smartCasts);
    uint32_t savedDeclToken = m_state.declScopeToken;
    auto savedRelations = std::exchange(m_state.bodyRelations, {});
    m_state.declScopeToken = m_state.nextDeclScopeToken++;

    m_state.loops.clear();
    m_state.deferDepth = 0;
    m_state.deferLoopBases.clear();
    m_state.inStructCtorOrInit = false;
    m_state.inStructMutating = false;
    m_state.inAccessor = false;
    m_state.inGlobalInit = false;
    m_state.inSuspend = decl.isSuspend;
    m_state.inDeferBoundary = false;
    m_state.smartCasts.entries.clear();
    m_state.activeLocalFuncs.push_back(ActiveLocalFuncCtx{lfId, lfPtr->barrierScopeDepth});
    m_state.captureBarriers.push_back(CaptureBarrier{CaptureBarrierKind::LocalFunc, lfPtr->barrierScopeDepth, m_state.activeLocalFuncs.size() - 1});
    m_state.currentReturnType = lfPtr->returnTypeKnown ? lfPtr->returnType : m_types.invalidType();
    m_state.currentReturnSym = lfPtr->returnTypeKnown ? lfPtr->returnSymType : INVALID_SYM_TYPE_ID;

    pushScope();
    for (size_t pi = 0; pi < decl.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = static_cast<uint32_t>(pi);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = lfPtr->paramTypes[pi];
        lb.symType = (pi < lfPtr->paramSymTypes.size()) ? lfPtr->paramSymTypes[pi] : independentConcreteSym(lb.type);
        declareLocal(decl.params[pi].name, lb, decl.params[pi].loc);
    }

    if (decl.isExprBody && decl.body) {
        TypeId expected = lfPtr->returnTypeKnown ? lfPtr->returnType : INVALID_TYPE_ID;
        auto bodyHir = checkExpr(*decl.body, expected, false, m_state.currentReturnSym);
        if (!lfPtr->returnTypeKnown) {
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                lfPtr->returnType = bodyHir->type;
                lfPtr->returnSymType = m_symTypes.isValid(bodyHir->symType) ? bodyHir->symType : (m_symTypeActive ? m_symTypes.unknown() : concreteSym(bodyHir->type));
            } else if (bodyHir->type == m_types.nothingType()) {
                diagError(m_currentFile, decl.loc, "cannot infer return type of local function from 'Nothing'");
            }
            lfPtr->returnTypeKnown = true;
        } else if (m_types.isValid(bodyHir->type) && m_types.isValid(lfPtr->returnType) && lfPtr->returnType != m_types.unitType()) {
            if (!m_types.isSubtype(bodyHir->type, lfPtr->returnType) && bodyHir->type != m_types.nothingType()) {
                diagError(m_currentFile, decl.body->loc, "return type mismatch: expected '" + m_types.nameOf(lfPtr->returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            } else {
                checkExprSymRelation(*bodyHir, lfPtr->returnSymType, lfPtr->returnType);
            }
            bodyHir = coerceExprToType(std::move(bodyHir), lfPtr->returnType, decl.body->loc, nullptr);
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
    m_state.captureBarriers.pop_back();
    m_state.activeLocalFuncs.pop_back();
    m_state.currentReturnType = savedRet;
    m_state.currentReturnSym = savedRetSym;
    m_state.loops = std::move(savedLoops);
    m_state.deferDepth = savedDefer;
    m_state.deferLoopBases = std::move(savedDeferBases);
    m_state.inStructCtorOrInit = savedInCtor;
    m_state.inStructMutating = savedMut;
    m_state.inAccessor = savedAccessor;
    m_state.inGlobalInit = savedInGlobalInit;
    m_state.inSuspend = savedInSuspend;
    m_state.inDeferBoundary = savedDeferBoundary;
    m_state.smartCasts = std::move(savedSmartCasts);
    m_state.declScopeToken = savedDeclToken;
    finishBodyProof(*hirFn);
    m_state.bodyRelations = std::move(savedRelations);

    if (m_symTypeActive) {
        fillFuncLogicalKeysFromSym(*hirFn, lfPtr->paramSymTypes, lfPtr->returnSymType, false);
    }
    hirFn->localCount = lfPtr->nextLocalId;
    lfPtr->hirFunc = nullptr;
    out->localFunc = std::move(hirFn);
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkVarDeclStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    rejectAlignAnnotation(stmt.annotations, m_currentFile);
    rejectInteropAnnotations(stmt.annotations, m_currentFile);
    out->kind = HirStmt::Kind::VarDecl;
    out->isVal = stmt.isVal;
    out->isLateinit = stmt.isLateinit;
    out->varName = stmt.varName;
    TypeId annotType = stmt.hasTypeAnnot ? resolveTypeName(stmt.typeAnnot, m_currentFile) : m_types.invalidType();
    SymTypeId annotSymType = (stmt.hasTypeAnnot && m_symTypeActive) ? resolveSymTypeName(stmt.typeAnnot, m_currentFile) : concreteSym(annotType);
    TypeId finalType = annotType;
    SymTypeId finalSymType = annotSymType;

    if (stmt.isLateinit) {
        if (stmt.isVal) {
            diagError(m_currentFile, stmt.loc, "'lateinit' modifier is allowed only on mutable 'var' declarations");
        }
        if (stmt.initExpr) {
            diagError(m_currentFile, stmt.initExpr->loc, "'lateinit' variable '" + stmt.varName + "' cannot have an initializer");
        }
        if (!stmt.hasTypeAnnot) {
            diagError(m_currentFile, stmt.loc, "'lateinit' variable '" + stmt.varName + "' must declare an explicit type");
        } else if (m_types.isValid(annotType)) {
            if (m_types.isNullable(annotType)) {
                diagError(m_currentFile, stmt.loc, "'lateinit' modifier is not allowed on nullable type '" + m_types.nameOf(annotType) + "'");
            } else if (!m_types.isReference(annotType) || annotType == m_types.nothingType()) {
                diagError(m_currentFile, stmt.loc, "'lateinit' modifier is not allowed on primitive or value type '" + m_types.nameOf(annotType) + "'");
            }
        }
    }

    if (stmt.delegateExpr) {
        auto delHir = checkExpr(*stmt.delegateExpr, INVALID_TYPE_ID, false);
        TypeId delType = delHir->type;
        uint32_t getFn = INVALID_LIR_ID;
        uint32_t setFn = INVALID_LIR_ID;
        bool setMut = false;
        TypeId propType = INVALID_TYPE_ID;
        resolvePropertyDelegate(delType, stmt.isVal, annotType, stmt.loc, m_currentFile, getFn, setFn, setMut, propType);

        uint32_t delLocalId = allocLocalId();
        LocalBinding lb;
        lb.id = allocLocalId();
        lb.isParam = false;
        lb.isVal = stmt.isVal;
        lb.type = propType;
        lb.isDelegated = true;
        lb.delegateLocalId = delLocalId;
        lb.delegateType = delType;
        lb.delegateGetFuncId = getFn;
        lb.delegateSetFuncId = setFn;
        lb.delegateSetMutating = setMut;
        if (m_symTypeActive) {
            lb.delegateSymType = symTypeOf(*delHir);
            lb.symType = m_symTypes.isValid(annotSymType) ? annotSymType : (getFn != INVALID_LIR_ID ? funcResultSymType(getFn, symTypeOf(*delHir), propType) : m_symTypes.unknown());
        }

        if (!stmt.isVal && setMut && m_state.boxedVarDecls.count(&stmt) != 0 && m_types.isValid(delType) && m_types.isValid(propType) && getFn != INVALID_LIR_ID && setFn != INVALID_LIR_ID) {
            TypeId boxCls = getOrCreateVarBoxClass(delType);
            uint32_t boxId = allocLocalId();
            lb.isBoxed = true;
            lb.boxLocalId = boxId;
            lb.boxClassType = boxCls;

            auto registerBoxHelper = [&](FuncSig sig, HirFunction hf) -> uint32_t {
                uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
                sig.id = id;
                hf.id = id;
                m_funcSigs.push_back(std::move(sig));
                m_hirMod->functions.push_back(std::move(hf));
                if (m_funcChecked.size() <= id) {
                    m_funcChecked.resize(id + 1, false);
                }
                m_funcChecked[id] = true;
                return id;
            };

            {
                FuncSig gsig;
                gsig.name = m_types.get(boxCls).mangleName + ".<box_del_get_" + std::to_string(boxId) + ">";
                gsig.sourceFile = m_currentFile;
                gsig.isClassMethod = true;
                gsig.ownerStructType = boxCls;
                gsig.loc = stmt.loc;
                gsig.paramNames = {"this"};
                gsig.paramTypes = {boxCls};
                gsig.paramDefaults = {nullptr};
                gsig.returnType = propType;
                gsig.returnTypeKnown = true;

                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = stmt.loc;
                thisRef->type = boxCls;
                thisRef->symbolId = 0u;
                auto delGet = std::make_unique<HirExpr>();
                delGet->kind = HirExpr::Kind::ClassFieldAccess;
                delGet->loc = stmt.loc;
                delGet->type = delType;
                delGet->object = std::move(thisRef);
                delGet->fieldIndex = 0u;
                auto callGet = std::make_unique<HirExpr>();
                callGet->kind = HirExpr::Kind::MethodCall;
                callGet->loc = stmt.loc;
                callGet->symbolId = getFn;
                callGet->type = m_funcSigs[getFn].returnType;
                callGet->object = std::move(delGet);
                auto ret = std::make_unique<HirExpr>();
                ret->kind = HirExpr::Kind::Return;
                ret->loc = stmt.loc;
                ret->type = m_types.nothingType();
                ret->returnValue = coerceExprToType(std::move(callGet), propType, stmt.loc, nullptr);
                auto stExpr = std::make_unique<HirStmt>();
                stExpr->kind = HirStmt::Kind::Expr;
                stExpr->loc = stmt.loc;
                stExpr->expr = std::move(ret);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->loc = stmt.loc;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(stExpr));

                HirFunction ghf;
                ghf.loc = stmt.loc;
                ghf.sourceFile = m_currentFile;
                ghf.name = gsig.name;
                ghf.isClassMethod = true;
                ghf.ownerStructType = boxCls;
                ghf.params = {HirParam{0u, stmt.loc, "this", boxCls}};
                ghf.returnType = propType;
                ghf.body = std::move(blk);
                ghf.localCount = 1u;
                lb.boxGetFuncId = registerBoxHelper(std::move(gsig), std::move(ghf));
            }
            {
                FuncSig ssig;
                ssig.name = m_types.get(boxCls).mangleName + ".<box_del_set_" + std::to_string(boxId) + ">";
                ssig.sourceFile = m_currentFile;
                ssig.isClassMethod = true;
                ssig.ownerStructType = boxCls;
                ssig.loc = stmt.loc;
                ssig.paramNames = {"this", "value"};
                ssig.paramTypes = {boxCls, propType};
                ssig.paramDefaults = {nullptr, nullptr};
                ssig.returnType = m_types.unitType();
                ssig.returnTypeKnown = true;

                auto callSet = std::make_unique<HirExpr>();
                callSet->kind = HirExpr::Kind::MethodCall;
                callSet->loc = stmt.loc;
                callSet->symbolId = setFn;
                callSet->type = m_types.unitType();
                callSet->isMutatingCall = true;
                callSet->mutatingLValue.rootKind = HirLValue::RootKind::Local;
                callSet->mutatingLValue.rootId = 0u;
                callSet->mutatingLValue.rootType = boxCls;
                HirLValueStep step;
                step.kind = HirLValueStep::Kind::ClassField;
                step.loc = stmt.loc;
                step.fieldIndex = 0u;
                step.resultType = delType;
                callSet->mutatingLValue.steps.push_back(std::move(step));
                auto valRef = std::make_unique<HirExpr>();
                valRef->kind = HirExpr::Kind::ParamRef;
                valRef->loc = stmt.loc;
                valRef->type = propType;
                valRef->symbolId = 1u;
                callSet->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(valRef), m_funcSigs[setFn].paramTypes[1], stmt.loc, nullptr)});
                auto stExpr = std::make_unique<HirStmt>();
                stExpr->kind = HirStmt::Kind::Expr;
                stExpr->loc = stmt.loc;
                stExpr->expr = std::move(callSet);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->loc = stmt.loc;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(stExpr));

                HirFunction shf;
                shf.loc = stmt.loc;
                shf.sourceFile = m_currentFile;
                shf.name = ssig.name;
                shf.isClassMethod = true;
                shf.ownerStructType = boxCls;
                shf.params = {HirParam{0u, stmt.loc, "this", boxCls}, HirParam{1u, stmt.loc, "value", propType}};
                shf.returnType = m_types.unitType();
                shf.body = std::move(blk);
                shf.localCount = 2u;
                lb.boxSetFuncId = registerBoxHelper(std::move(ssig), std::move(shf));
            }

            declareLocal(stmt.varName, lb, stmt.loc);

            out->varId = boxId;
            out->isVal = true;
            out->isLateinit = false;
            out->varType = boxCls;
            out->varName = "__box_del_" + stmt.varName;

            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = stmt.loc;
            blk->type = boxCls;

            auto rawDecl = std::make_unique<HirStmt>();
            rawDecl->kind = HirStmt::Kind::VarDecl;
            rawDecl->loc = stmt.loc;
            rawDecl->varId = delLocalId;
            rawDecl->isVal = true;
            rawDecl->varType = delType;
            rawDecl->varName = "$delegate_init_" + stmt.varName;
            rawDecl->value = std::move(delHir);
            blk->stmts.push_back(std::move(rawDecl));

            uint32_t tmpBoxId = allocLocalId();
            auto tmpBoxDecl = std::make_unique<HirStmt>();
            tmpBoxDecl->kind = HirStmt::Kind::VarDecl;
            tmpBoxDecl->loc = stmt.loc;
            tmpBoxDecl->varId = tmpBoxId;
            tmpBoxDecl->isVal = true;
            tmpBoxDecl->varType = boxCls;
            tmpBoxDecl->varName = "__tmpbox";
            auto alloc = std::make_unique<HirExpr>();
            alloc->kind = HirExpr::Kind::ClassAlloc;
            alloc->loc = stmt.loc;
            alloc->type = boxCls;
            tmpBoxDecl->value = std::move(alloc);
            blk->stmts.push_back(std::move(tmpBoxDecl));

            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = stmt.loc;
            assign->assignOp = AssignOp::Assign;
            assign->varType = delType;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = tmpBoxId;
            assign->lvalue.rootType = boxCls;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::ClassField;
            step.loc = stmt.loc;
            step.fieldIndex = 0u;
            step.resultType = delType;
            assign->lvalue.steps.push_back(std::move(step));
            auto rRef = std::make_unique<HirExpr>();
            rRef->kind = HirExpr::Kind::LocalRef;
            rRef->loc = stmt.loc;
            rRef->symbolId = delLocalId;
            rRef->type = delType;
            assign->value = std::move(rRef);
            blk->stmts.push_back(std::move(assign));

            auto tail = std::make_unique<HirExpr>();
            tail->kind = HirExpr::Kind::LocalRef;
            tail->loc = stmt.loc;
            tail->symbolId = tmpBoxId;
            tail->type = boxCls;
            blk->tailExpr = std::move(tail);

            out->value = std::move(blk);
            return out;
        }

        declareLocal(stmt.varName, lb, stmt.loc);

        out->varId = delLocalId;
        out->isVal = false;
        out->isLateinit = false;
        out->varType = delType;
        out->varName = "$delegate_" + stmt.varName;
        out->value = std::move(delHir);
        return out;
    }

    if (stmt.initExpr) {
        auto initHir = checkExpr(*stmt.initExpr, annotType, false, annotSymType);
        if (!m_types.isValid(annotType)) {
            finalType = initHir->type;
            finalSymType = m_symTypes.isValid(initHir->symType) ? initHir->symType : (m_symTypeActive ? m_symTypes.unknown() : concreteSym(finalType));
            if (finalType == m_types.nothingType()) {
                diagError(m_currentFile, stmt.loc, "cannot infer variable type from 'Nothing'");
                finalType = m_types.invalidType();
            } else if (!checkNotMaterializedNullableNothing(finalType, stmt.loc, m_currentFile, "a variable type")) {
                finalType = m_types.invalidType();
            }
        } else if (m_types.isValid(initHir->type) && !m_types.isSubtype(initHir->type, annotType)) {
            diagError(m_currentFile, stmt.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
        } else {
            checkExprSymRelation(*initHir, annotSymType, annotType);
        }
        initHir = coerceExprToType(std::move(initHir), finalType, stmt.initExpr->loc, nullptr);
        out->value = std::move(initHir);
    }

    LocalBinding lb;
    lb.id = allocLocalId();
    lb.isParam = false;
    lb.isVal = stmt.isVal;
    lb.isLateinit = stmt.isLateinit;
    lb.type = finalType;
    lb.symType = m_symTypes.isValid(finalSymType) ? finalSymType : independentConcreteSym(finalType);
    if (!stmt.isVal && m_state.boxedVarDecls.count(&stmt) != 0 && m_types.isValid(finalType)) {
        TypeId boxCls = getOrCreateVarBoxClass(finalType);
        uint32_t boxId = allocLocalId();
        lb.isBoxed = true;
        lb.readOnlyCapture = !m_state.boxedVarDecls.at(&stmt);
        lb.boxLocalId = boxId;
        lb.boxClassType = boxCls;
        declareLocal(stmt.varName, lb, stmt.loc);

        out->varId = boxId;
        out->isVal = true;
        out->isLateinit = false;
        out->varType = boxCls;
        out->varName = "__box_" + stmt.varName;

        if (out->value) {
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = stmt.loc;
            blk->type = boxCls;

            uint32_t rawId = lb.id;
            auto rawDecl = std::make_unique<HirStmt>();
            rawDecl->kind = HirStmt::Kind::VarDecl;
            rawDecl->loc = stmt.loc;
            rawDecl->varId = rawId;
            rawDecl->isVal = true;
            rawDecl->varType = finalType;
            rawDecl->varName = stmt.varName + "_init";
            rawDecl->value = std::move(out->value);
            blk->stmts.push_back(std::move(rawDecl));

            uint32_t tmpBoxId = allocLocalId();
            auto tmpBoxDecl = std::make_unique<HirStmt>();
            tmpBoxDecl->kind = HirStmt::Kind::VarDecl;
            tmpBoxDecl->loc = stmt.loc;
            tmpBoxDecl->varId = tmpBoxId;
            tmpBoxDecl->isVal = true;
            tmpBoxDecl->varType = boxCls;
            tmpBoxDecl->varName = "__tmpbox";
            auto alloc = std::make_unique<HirExpr>();
            alloc->kind = HirExpr::Kind::ClassAlloc;
            alloc->loc = stmt.loc;
            alloc->type = boxCls;
            tmpBoxDecl->value = std::move(alloc);
            blk->stmts.push_back(std::move(tmpBoxDecl));

            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = stmt.loc;
            assign->assignOp = AssignOp::Assign;
            assign->varType = finalType;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = tmpBoxId;
            assign->lvalue.rootType = boxCls;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::ClassField;
            step.loc = stmt.loc;
            step.fieldIndex = 0u;
            step.resultType = finalType;
            assign->lvalue.steps.push_back(std::move(step));
            auto rRef = std::make_unique<HirExpr>();
            rRef->kind = HirExpr::Kind::LocalRef;
            rRef->loc = stmt.loc;
            rRef->symbolId = rawId;
            rRef->type = finalType;
            assign->value = std::move(rRef);
            blk->stmts.push_back(std::move(assign));

            auto tail = std::make_unique<HirExpr>();
            tail->kind = HirExpr::Kind::LocalRef;
            tail->loc = stmt.loc;
            tail->symbolId = tmpBoxId;
            tail->type = boxCls;
            blk->tailExpr = std::move(tail);
            out->value = std::move(blk);
        } else {
            auto alloc = std::make_unique<HirExpr>();
            alloc->kind = HirExpr::Kind::ClassAlloc;
            alloc->loc = stmt.loc;
            alloc->type = boxCls;
            out->value = std::move(alloc);
        }
        return out;
    }
    declareLocal(stmt.varName, lb, stmt.loc);
    out->varId = lb.id;
    out->varType = finalType;
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkDestructureDeclStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    rejectAlignAnnotation(stmt.annotations, m_currentFile);
    rejectInteropAnnotations(stmt.annotations, m_currentFile);
    out->kind = HirStmt::Kind::DestructureDecl;
    out->isVal = stmt.isVal;
    out->value = checkExpr(*stmt.initExpr, INVALID_TYPE_ID, false);
    TypeId srcType = out->value->type;
    const SymTypeId srcSym = m_symTypeActive ? symTypeOf(*out->value) : INVALID_SYM_TYPE_ID;

    std::vector<std::unique_ptr<HirStmt>> postBoxDecls;
    for (size_t i = 0; i < stmt.destructureItems.size(); ++i) {
        const auto& item = stmt.destructureItems[i];
        HirDestructureBinding hb;
        hb.loc = item.loc;
        hb.varName = item.name;
        hb.isWildcard = item.isWildcard;
        TypeId annot = item.hasTypeAnnot ? resolveTypeName(item.typeAnnot, m_currentFile) : INVALID_TYPE_ID;
        SymTypeId compSym = INVALID_SYM_TYPE_ID;

        if (m_types.isValid(srcType) && (m_types.get(srcType).kind == TypeKind::Struct || m_types.get(srcType).kind == TypeKind::Class)) {
            compSym = bindDestructureComponent(srcType, srcSym, i, item.loc, hb);
        } else if (m_types.isValid(srcType)) {
            diagError(m_currentFile, stmt.loc, "destructuring requires a struct or data class providing 'componentN()' (got '" + m_types.nameOf(srcType) + "')");
        }

        if (m_types.isValid(annot) && m_types.isValid(hb.varType) && !m_types.isSubtype(hb.varType, annot)) {
            diagError(m_currentFile, item.loc, "destructuring type mismatch: expected '" + m_types.nameOf(annot) + "', got '" + m_types.nameOf(hb.varType) + "'");
        } else if (m_types.isValid(annot) && m_types.isValid(hb.varType) && item.hasTypeAnnot) {
            checkSymAssignRelation(compSym, m_symTypeActive ? resolveSymTypeName(item.typeAnnot, m_currentFile) : INVALID_SYM_TYPE_ID, hb.varType, annot);
        }
        if (!item.isWildcard) {
            LocalBinding lb;
            lb.id = allocLocalId();
            lb.isParam = false;
            lb.isVal = stmt.isVal;
            lb.type = m_types.isValid(annot) ? annot : hb.varType;
            lb.symType = bindingSymType(item.hasTypeAnnot ? &item.typeAnnot : nullptr, compSym);
            if (!stmt.isVal && m_state.boxedVarDecls.count(&item) != 0 && m_types.isValid(lb.type)) {
                TypeId boxCls = getOrCreateVarBoxClass(lb.type);
                uint32_t boxId = allocLocalId();
                lb.isBoxed = true;
                lb.readOnlyCapture = !m_state.boxedVarDecls.at(&item);
                lb.boxLocalId = boxId;
                lb.boxClassType = boxCls;

                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->loc = item.loc;
                blk->type = boxCls;

                uint32_t tmpBoxId = allocLocalId();
                auto tmpBoxDecl = std::make_unique<HirStmt>();
                tmpBoxDecl->kind = HirStmt::Kind::VarDecl;
                tmpBoxDecl->loc = item.loc;
                tmpBoxDecl->varId = tmpBoxId;
                tmpBoxDecl->isVal = true;
                tmpBoxDecl->varType = boxCls;
                tmpBoxDecl->varName = "__tmpbox";
                auto alloc = std::make_unique<HirExpr>();
                alloc->kind = HirExpr::Kind::ClassAlloc;
                alloc->loc = item.loc;
                alloc->type = boxCls;
                tmpBoxDecl->value = std::move(alloc);
                blk->stmts.push_back(std::move(tmpBoxDecl));

                auto assign = std::make_unique<HirStmt>();
                assign->kind = HirStmt::Kind::Assign;
                assign->loc = item.loc;
                assign->assignOp = AssignOp::Assign;
                assign->varType = lb.type;
                assign->lvalue.rootKind = HirLValue::RootKind::Local;
                assign->lvalue.rootId = tmpBoxId;
                assign->lvalue.rootType = boxCls;
                HirLValueStep step;
                step.kind = HirLValueStep::Kind::ClassField;
                step.loc = item.loc;
                step.fieldIndex = 0u;
                step.resultType = lb.type;
                assign->lvalue.steps.push_back(std::move(step));
                auto rRef = std::make_unique<HirExpr>();
                rRef->kind = HirExpr::Kind::LocalRef;
                rRef->loc = item.loc;
                rRef->symbolId = lb.id;
                rRef->type = lb.type;
                assign->value = std::move(rRef);
                blk->stmts.push_back(std::move(assign));

                auto tail = std::make_unique<HirExpr>();
                tail->kind = HirExpr::Kind::LocalRef;
                tail->loc = item.loc;
                tail->symbolId = tmpBoxId;
                tail->type = boxCls;
                blk->tailExpr = std::move(tail);

                auto boxDecl = std::make_unique<HirStmt>();
                boxDecl->kind = HirStmt::Kind::VarDecl;
                boxDecl->loc = item.loc;
                boxDecl->varId = boxId;
                boxDecl->isVal = true;
                boxDecl->varType = boxCls;
                boxDecl->varName = "__box_" + item.name;
                boxDecl->value = std::move(blk);
                postBoxDecls.push_back(std::move(boxDecl));
            }
            declareLocal(item.name, lb, item.loc);
            hb.varId = lb.id;
        }
        out->destructureItems.push_back(std::move(hb));
    }
    if (!postBoxDecls.empty()) {
        auto wrapBlk = std::make_unique<HirExpr>();
        wrapBlk->kind = HirExpr::Kind::Block;
        wrapBlk->loc = stmt.loc;
        wrapBlk->type = m_types.unitType();
        wrapBlk->stmts.push_back(std::move(out));
        for (auto& bd : postBoxDecls) {
            wrapBlk->stmts.push_back(std::move(bd));
        }
        auto wrapStmt = std::make_unique<HirStmt>();
        wrapStmt->kind = HirStmt::Kind::Expr;
        wrapStmt->loc = stmt.loc;
        wrapStmt->expr = std::move(wrapBlk);
        return wrapStmt;
    }
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkAssignStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::Assign;
    out->assignOp = stmt.assignOp;
    std::string errReason;
    if (!stmt.target || !checkLValue(*stmt.target, out->lvalue, true, errReason)) {
        // 支持成员扩展属性赋值：obj.extProp = v -> <ext_set>(dispatchThis, obj, v)
        if (stmt.target && stmt.target->kind == AstExpr::Kind::MemberAccess && stmt.target->object && stmt.assignOp == AssignOp::Assign && stmt.value) {
            auto objHir = checkExpr(*stmt.target->object, INVALID_TYPE_ID, false);
            ExtPropMatch em = lookupExtensionProp(objHir->type, stmt.target->name, stmt.target->loc);
            if (em.found && em.isMemberExt && em.prop != nullptr) {
                if (em.prop->isVal || em.prop->setterFuncId == INVALID_LIR_ID) {
                    diagError(m_currentFile, stmt.loc, "'val' extension property '" + stmt.target->name + "' cannot be reassigned");
                } else {
                    const SymTypeId extPropSym = extPropSymType(em, INVALID_SYM_TYPE_ID);
                    auto rhsHir = checkExpr(*stmt.value, em.prop->propType, false, extPropSym);
                    if (m_types.isValid(em.prop->propType) && m_types.isValid(rhsHir->type) && !m_types.isSubtype(rhsHir->type, em.prop->propType) && rhsHir->type != m_types.nothingType()) {
                        diagError(m_currentFile, stmt.value->loc, "type mismatch in assignment: expected '" + m_types.nameOf(em.prop->propType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
                    } else if (m_types.isValid(em.prop->propType)) {
                        checkExprSymRelation(*rhsHir, extPropSym, em.prop->propType);
                    }
                    if (em.prop->setterFuncId < m_funcSigs.size()) {
                        const CallArgSyms setSyms = callArgSymsOf(m_funcSigs[em.prop->setterFuncId], m_state.enclosingThisStack[em.dispatchThisIdx].symType, m_funcSigs[em.prop->setterFuncId].paramTypes);
                        if (setSyms.params.size() > 1u) {
                            checkExprSymRelation(*objHir, setSyms.params[1], em.prop->receiverType);
                        }
                    }
                    auto call = std::make_unique<HirExpr>();
                    call->kind = HirExpr::Kind::Call;
                    call->loc = stmt.loc;
                    call->symbolId = em.prop->setterFuncId;
                    call->type = m_types.unitType();
                    call->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[em.dispatchThisIdx], stmt.loc)});
                    call->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(objHir), em.prop->receiverType, stmt.target->loc, nullptr)});
                    call->callArgs.push_back(HirCallArgInit{2u, coerceExprToType(std::move(rhsHir), em.prop->propType, stmt.value->loc, nullptr)});
                    out->kind = HirStmt::Kind::Expr;
                    out->expr = std::move(call);
                    return out;
                }
            }
        }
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
    if (stmt.assignOp == AssignOp::Assign && !out->lvalue.steps.empty()) {
        const auto& backStep = out->lvalue.steps.back();
        if (backStep.kind == HirLValueStep::Kind::OperatorIndex && m_types.isValid(backStep.setterResultType)) {
            targetType = backStep.setterResultType;
        }
    }
    out->varType = targetType;

    auto rhsHir = checkExpr(*stmt.value, (stmt.assignOp == AssignOp::Assign || m_types.isNumeric(targetType)) ? targetType : INVALID_TYPE_ID, false, out->lvalue.symType);
    const SymTypeId rawRhsSym = m_symTypeActive ? symTypeOf(*rhsHir) : INVALID_SYM_TYPE_ID;
    if (stmt.assignOp != AssignOp::Assign) {
        if (m_types.isValid(targetType) && !m_types.isNumeric(targetType)) {
            std::string opName = (stmt.assignOp == AssignOp::AddAssign) ? "plus" : (stmt.assignOp == AssignOp::SubAssign ? "minus" : (stmt.assignOp == AssignOp::MulAssign ? "times" : (stmt.assignOp == AssignOp::DivAssign ? "div" : "rem")));
            OperatorMatch opM = lookupOperatorMethod(targetType, opName, {rhsHir->type}, false);
            if (opM.found) {
                if (m_types.isValid(opM.returnType) && !m_types.isSubtype(opM.returnType, targetType)) {
                    diagError(m_currentFile, stmt.loc, "operator '" + opName + "' return type '" + m_types.nameOf(opM.returnType) + "' is not assignable to '" + m_types.nameOf(targetType) + "'");
                } else if (m_types.isValid(opM.returnType)) {
                    checkSymAssignRelation(operatorResultSymType(opM, out->lvalue.symType), out->lvalue.symType, opM.returnType, targetType);
                }
                out->operatorFuncId = opM.funcId;
                out->operatorIsVirtual = opM.isVirtual;
                out->operatorIfaceHash = opM.ifaceHash;
                out->operatorSlotIdx = opM.slotIdx;
                size_t rhsParamIdx = opM.isVirtual ? 0u : 1u;
                if (rhsParamIdx < opM.paramTypes.size()) {
                    checkExprSymRelation(*rhsHir, operatorParamSymType(opM, out->lvalue.symType, 0u), opM.paramTypes[rhsParamIdx]);
                    rhsHir = coerceExprToType(std::move(rhsHir), opM.paramTypes[rhsParamIdx], stmt.value->loc, nullptr);
                }
            } else {
                diagError(m_currentFile, stmt.loc, "compound assignment requires numeric operand or 'operator fun " + opName + "', got '" + m_types.nameOf(targetType) + "'");
            }
        } else if (m_types.isValid(rhsHir->type) && m_types.isValid(targetType) && rhsHir->type != targetType && rhsHir->type != m_types.nothingType()) {
            diagError(m_currentFile, stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
        }
    } else {
        if (m_types.isValid(targetType) && m_types.isValid(rhsHir->type) && !m_types.isSubtype(rhsHir->type, targetType)) {
            diagError(m_currentFile, stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
        } else if (m_types.isValid(targetType)) {
            checkExprSymRelation(*rhsHir, out->lvalue.symType, targetType);
        }
    }
    TypeId rawRhsType = rhsHir->type;
    if (stmt.assignOp == AssignOp::Assign || m_types.isNumeric(targetType)) {
        rhsHir = coerceExprToType(std::move(rhsHir), targetType, stmt.value->loc, nullptr);
    }
    if (out->lvalue.rootKind == HirLValue::RootKind::Local) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->lvalue.rootId);
        const bool isPlainAssign = out->lvalue.steps.empty() && stmt.assignOp == AssignOp::Assign && m_types.isValid(targetType) && m_types.isValid(rawRhsType);
        if (isPlainAssign && rawRhsType != m_types.nothingType() && rawRhsType != m_types.nullableNothingType()) {
            // 本实例的类型按语言规则收窄；来源按声明级结论另行登记，两者不必同时变化
            const SymTypeId declaredSym = m_symTypeActive && m_symTypes.isValid(out->lvalue.symType) ? out->lvalue.symType : m_symTypes.unknown();
            SmartCastFact assignFact;
            assignFact.narrowedType = m_types.isNullable(targetType) && !m_types.isNullable(rawRhsType) ? rawRhsType : INVALID_TYPE_ID;
            assignFact.narrowedSym = m_symTypeActive ? assignedSymType(declaredSym, rawRhsSym) : INVALID_SYM_TYPE_ID;
            if (m_types.isValid(assignFact.narrowedType) || assignFact.narrowedSym != (m_symTypeActive ? declaredSym : INVALID_SYM_TYPE_ID)) {
                applyFactToEnv(m_state.smartCasts, SmartCastKey{SmartCastKey::RootKind::Local, out->lvalue.rootId, {}}, assignFact);
            }
        }
    } else if (out->lvalue.rootKind == HirLValue::RootKind::This) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
    }
    out->value = std::move(rhsHir);
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkIncDecStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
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
    if (stmt.assignOp == AssignOp::Assign && !out->lvalue.steps.empty()) {
        const auto& backStep = out->lvalue.steps.back();
        if (backStep.kind == HirLValueStep::Kind::OperatorIndex && m_types.isValid(backStep.setterResultType)) {
            targetType = backStep.setterResultType;
        }
    }
    out->varType = targetType;
    if (m_types.isValid(targetType) && !m_types.isNumeric(targetType) && targetType != m_types.charType()) {
        std::string opName = stmt.isIncrement ? "inc" : "dec";
        OperatorMatch opM = lookupOperatorMethod(targetType, opName, {}, false);
        if (opM.found) {
            if (m_types.isValid(opM.returnType) && !m_types.isSubtype(opM.returnType, targetType)) {
                diagError(m_currentFile, stmt.loc, "'operator fun " + opName + "' must return '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(opM.returnType) + "'");
            } else if (m_types.isValid(opM.returnType)) {
                checkSymAssignRelation(operatorResultSymType(opM, out->lvalue.symType), out->lvalue.symType, opM.returnType, targetType);
            }
            out->operatorFuncId = opM.funcId;
            out->operatorIsVirtual = opM.isVirtual;
            out->operatorIfaceHash = opM.ifaceHash;
            out->operatorSlotIdx = opM.slotIdx;
        } else {
            diagError(m_currentFile, stmt.loc, "'++'/'--' requires numeric, 'Char', or 'operator fun " + opName + "()', got '" + m_types.nameOf(targetType) + "'");
        }
    }
    if (out->lvalue.rootKind == HirLValue::RootKind::Local) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->lvalue.rootId);
    } else if (out->lvalue.rootKind == HirLValue::RootKind::This) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
    }
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkWhileStmt(const AstStmt& stmt) {
    ScopedLexicalTag whTag(m_state, "wh");
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::While;
    out->loopId = nextLoopId();
    std::vector<uint32_t> loopAssigned;
    collectAssignedLocalsInExpr(stmt.cond.get(), loopAssigned);
    collectAssignedLocalsInExpr(stmt.body.get(), loopAssigned);
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    SmartCastEnv preLoopEnv = m_state.smartCasts;
    out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false);
    if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
        diagError(m_currentFile, stmt.cond->loc, "while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
    }
    ConditionFacts cf = extractConditionFacts(out->cond.get(), m_state.smartCasts);
    m_state.smartCasts = std::move(cf.whenTrue);
    m_state.loops.push_back(LoopCtx{out->loopId, stmt.label});
    out->body = checkBlock(*stmt.body, m_types.unitType(), true);
    m_state.loops.pop_back();
    if (exprContainsBreakOrContinue(stmt.body.get())) {
        m_state.smartCasts = std::move(preLoopEnv);
    } else {
        m_state.smartCasts = std::move(cf.whenFalse);
    }
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkDoWhileStmt(const AstStmt& stmt) {
    ScopedLexicalTag dwTag(m_state, "dw");
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::DoWhile;
    out->loopId = nextLoopId();
    std::vector<uint32_t> loopAssigned;
    collectAssignedLocalsInExpr(stmt.body.get(), loopAssigned);
    collectAssignedLocalsInExpr(stmt.cond.get(), loopAssigned);
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    SmartCastEnv preLoopEnv = m_state.smartCasts;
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
    m_state.smartCasts = std::move(preLoopEnv);
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkForStmt(const AstStmt& stmt) {
    ScopedLexicalTag forTag(m_state, "for");
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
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
        } else if (k == TypeKind::Class && m_types.get(iterType).isBuiltinArray) {
            out->forIsIndexedArray = true;
            elemType = m_types.builtinArrayElemType(iterType);
        } else if (k == TypeKind::Struct && (m_types.get(iterType).genericBaseName == "Slice" || m_types.get(iterType).genericBaseName == "MutableSlice") && !m_types.get(iterType).genericDisplayArgs.empty()) {
            auto sit = m_structs.find(iterType);
            if (sit != m_structs.end() && sit->second.ownerModule == "std") {
                out->forIsIndexedSlice = true;
                elemType = m_types.get(iterType).genericDisplayArgs[0];
            } else {
                goto check_for_list_or_iter;
            }
        } else if (k == TypeKind::String) {
            elemType = m_types.charType();
        } else {
        check_for_list_or_iter:;
            bool matchedArrayList = false;
            if (k == TypeKind::Class) {
                TypeId canonIter = m_types.canonicalOf(iterType);
                const auto& canonTi = m_types.get(canonIter);
                auto sit = m_structs.find(iterType);
                if (canonTi.genericBaseName == "ArrayList" && sit != m_structs.end() && sit->second.ownerModule == "std") {
                    const auto& viewMeta = sit->second;
                    uint32_t sizeGetterFn = INVALID_LIR_ID;
                    if (auto spIt = viewMeta.props.find("size"); spIt != viewMeta.props.end()) {
                        sizeGetterFn = spIt->second.getterFuncId;
                    }
                    uint32_t getFn = INVALID_LIR_ID;
                    if (auto git = viewMeta.methodOverloads.find("get"); git != viewMeta.methodOverloads.end()) {
                        for (uint32_t mid : git->second) {
                            if (m_funcSigs[mid].paramTypes.size() == 2u && m_funcSigs[mid].paramTypes[1] == m_types.intType()) {
                                getFn = mid;
                                break;
                            }
                        }
                    }
                    if (sizeGetterFn != INVALID_LIR_ID && getFn != INVALID_LIR_ID) {
                        matchedArrayList = true;
                        out->forIsIndexedList = true;
                        out->forListSizeGetterFn = sizeGetterFn;
                        out->forListGetFn = getFn;
                        elemType = m_funcSigs[getFn].returnType;
                        if (auto lrit = viewMeta.logicalMethodRetTypes.find(getFn); lrit != viewMeta.logicalMethodRetTypes.end() && m_types.isValid(lrit->second)) {
                            elemType = lrit->second;
                        }
                    }
                }
            }
            if (!matchedArrayList) {
                OperatorMatch itM = lookupOperatorMethod(iterType, "iterator", {}, false);
                if (itM.found && m_types.isValid(itM.returnType)) {
                    TypeId itObjType = itM.returnType;
                    OperatorMatch hasM = lookupOperatorMethod(itObjType, "hasNext", {}, false);
                    OperatorMatch nextM = lookupOperatorMethod(itObjType, "next", {}, true);
                    if (hasM.found && hasM.returnType == m_types.booleanType() && nextM.found && m_types.isValid(nextM.returnType)) {
                        out->forIsIterator = true;
                        out->forIterObjType = itObjType;
                        out->forIteratorFn = itM.funcId;
                        out->forIteratorVirtual = itM.isVirtual;
                        out->forIteratorIfaceHash = itM.ifaceHash;
                        out->forIteratorSlotIdx = itM.slotIdx;
                        out->forHasNextFn = hasM.funcId;
                        out->forHasNextVirtual = hasM.isVirtual;
                        out->forHasNextIfaceHash = hasM.ifaceHash;
                        out->forHasNextSlotIdx = hasM.slotIdx;
                        out->forNextFn = nextM.funcId;
                        out->forNextVirtual = nextM.isVirtual;
                        out->forNextIfaceHash = nextM.ifaceHash;
                        out->forNextSlotIdx = nextM.slotIdx;
                        out->forNextIsMutating = nextM.isMutating;
                        elemType = nextM.returnType;
                    } else {
                        diagError(m_currentFile, stmt.iterable->loc, "iterator type '" + m_types.nameOf(itObjType) + "' must define 'operator fun hasNext(): Boolean' and 'operator fun next()'");
                    }
                } else {
                    diagError(m_currentFile, stmt.iterable->loc, "type '" + m_types.nameOf(iterType) + "' is not iterable in 'for' loop");
                }
            }
        }
    }
    out->forElemType = elemType;
    const SymTypeId elemSym = m_symTypeActive ? forElemSymType(*out, symTypeOf(*out->iterable), elemType) : INVALID_SYM_TYPE_ID;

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
        lb.symType = bindingSymType(stmt.hasTypeAnnot ? &stmt.typeAnnot : nullptr, elemSym);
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
            SymTypeId compSym = INVALID_SYM_TYPE_ID;
            if (m_types.isValid(elemType) && (m_types.get(elemType).kind == TypeKind::Struct || m_types.get(elemType).kind == TypeKind::Class)) {
                compSym = bindDestructureComponent(elemType, elemSym, i, item.loc, hb);
            } else if (m_types.isValid(elemType)) {
                diagError(m_currentFile, stmt.loc, "destructuring loop requires struct or data class element type");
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
                lb.symType = bindingSymType(item.hasTypeAnnot ? &item.typeAnnot : nullptr, compSym);
                declareLocal(item.name, lb, item.loc);
                hb.varId = lb.id;
            }
            out->destructureItems.push_back(std::move(hb));
        }
    }

    // 在同一作用域内检查块体（不额外套作用域或直接 checkBlock 亦可）
    std::vector<uint32_t> loopAssigned;
    collectAssignedLocalsInExpr(stmt.body.get(), loopAssigned);
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    SmartCastEnv preLoopEnv = m_state.smartCasts;
    out->body = checkBlock(*stmt.body, m_types.unitType(), true);
    m_state.smartCasts = std::move(preLoopEnv);
    for (uint32_t lid : loopAssigned) {
        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lid);
    }
    popScope();
    m_state.loops.pop_back();
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkDeferStmt(const AstStmt& stmt) {
    ScopedLexicalTag defTag(m_state, "def");
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::Defer;
    ++m_state.deferDepth;
    m_state.deferLoopBases.push_back(m_state.loops.size());
    out->body = checkBlock(*stmt.body, m_types.unitType(), true);
    m_state.deferLoopBases.pop_back();
    --m_state.deferDepth;
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkLocalTypeStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    if (stmt.localType) {
        checkLocalOrAnonType(*stmt.localType, false, INVALID_TYPE_ID);
    }
    out->kind = HirStmt::Kind::Expr;
    out->expr = std::make_unique<HirExpr>();
    out->expr->kind = HirExpr::Kind::UnitLit;
    out->expr->loc = stmt.loc;
    out->expr->type = m_types.unitType();
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkExprStmt(const AstStmt& stmt) {
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::Expr;
    out->expr = checkExpr(*stmt.expr, m_types.unitType(), true);
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkStmt(const AstStmt& stmt) {
    switch (stmt.kind) {
    case AstStmt::Kind::VarDecl:
        return checkVarDeclStmt(stmt);
    case AstStmt::Kind::DestructureDecl:
        return checkDestructureDeclStmt(stmt);
    case AstStmt::Kind::Assign:
        return checkAssignStmt(stmt);
    case AstStmt::Kind::IncDec:
        return checkIncDecStmt(stmt);
    case AstStmt::Kind::While:
        return checkWhileStmt(stmt);
    case AstStmt::Kind::DoWhile:
        return checkDoWhileStmt(stmt);
    case AstStmt::Kind::For:
        return checkForStmt(stmt);
    case AstStmt::Kind::Defer:
        return checkDeferStmt(stmt);
    case AstStmt::Kind::LocalFunc:
        return checkLocalFuncStmt(*stmt.localFunc);
    case AstStmt::Kind::LocalType:
        return checkLocalTypeStmt(stmt);
    case AstStmt::Kind::Expr:
    default:
        return checkExprStmt(stmt);
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition) {
    ScopedLexicalTag blkTag(m_state, "blk");
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Block;
    out->loc = blockExpr.loc;
    pushScope();

    for (const auto& st : blockExpr.stmts) {
        out->stmts.push_back(checkStmt(*st));
    }

    if (blockExpr.tailExpr) {
        out->tailExpr = checkExpr(*blockExpr.tailExpr, expectedType, isStmtPosition, isStmtPosition ? INVALID_SYM_TYPE_ID : m_state.expectedSym);
        out->type = isStmtPosition ? m_types.unitType() : out->tailExpr->type;
        if (m_symTypeActive) {
            out->symType = isStmtPosition ? concreteSym(m_types.unitType()) : (m_symTypes.isValid(out->tailExpr->symType) ? out->tailExpr->symType : m_symTypes.unknown());
        }
    } else {
        out->type = m_types.unitType();
        if (m_symTypeActive) {
            out->symType = concreteSym(m_types.unitType());
        }
    }

    if (exprAlwaysDiverges(*out)) {
        out->type = m_types.nothingType();
        if (m_symTypeActive) {
            out->symType = concreteSym(m_types.nothingType());
        }
    } else {
        auto invalidateLValue = [&](const HirLValue& lv) {
            if (lv.rootKind == HirLValue::RootKind::Local) {
                m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lv.rootId);
            } else if (lv.rootKind == HirLValue::RootKind::This) {
                m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
            }
        };
        auto scanDeferExpr = [&](auto& selfExpr, const auto& selfStmt, const HirExpr* he) -> void {
            if (he == nullptr) {
                return;
            }
            if (he->isMutatingCall) {
                invalidateLValue(he->mutatingLValue);
            }
            selfExpr(selfExpr, selfStmt, he->object.get());
            selfExpr(selfExpr, selfStmt, he->indexExpr.get());
            selfExpr(selfExpr, selfStmt, he->safeAction.get());
            selfExpr(selfExpr, selfStmt, he->fallbackExpr.get());
            for (const auto& pa : he->enumPayloadArgs) {
                selfExpr(selfExpr, selfStmt, pa.get());
            }
            selfExpr(selfExpr, selfStmt, he->operand.get());
            selfExpr(selfExpr, selfStmt, he->lhs.get());
            selfExpr(selfExpr, selfStmt, he->rhs.get());
            for (const auto& ca : he->callArgs) {
                selfExpr(selfExpr, selfStmt, ca.value.get());
            }
            selfExpr(selfExpr, selfStmt, he->arrayInitBody.get());
            for (const auto& ae : he->arrayElems) {
                selfExpr(selfExpr, selfStmt, ae.get());
            }
            if (he->closureFunc) {
                selfExpr(selfExpr, selfStmt, he->closureFunc->body.get());
            }
            for (const auto& ce : he->closureCaptureExprs) {
                selfExpr(selfExpr, selfStmt, ce.get());
            }
            for (const auto& te : he->templateExprs) {
                selfExpr(selfExpr, selfStmt, te.get());
            }
            selfExpr(selfExpr, selfStmt, he->cond.get());
            selfExpr(selfExpr, selfStmt, he->thenBranch.get());
            selfExpr(selfExpr, selfStmt, he->elseBranch.get());
            selfExpr(selfExpr, selfStmt, he->whenSubject.get());
            for (const auto& we : he->whenEntries) {
                for (const auto& wc : we.conditions) {
                    selfExpr(selfExpr, selfStmt, wc.expr.get());
                }
                selfExpr(selfExpr, selfStmt, we.body.get());
            }
            for (const auto& subSt : he->stmts) {
                selfStmt(selfStmt, selfExpr, subSt.get());
            }
            selfExpr(selfExpr, selfStmt, he->tailExpr.get());
            selfExpr(selfExpr, selfStmt, he->returnValue.get());
        };
        auto scanDeferStmt = [&](auto& selfStmt, auto& selfExpr, const HirStmt* hs) -> void {
            if (hs == nullptr) {
                return;
            }
            if (hs->kind == HirStmt::Kind::Assign || hs->kind == HirStmt::Kind::IncDec) {
                invalidateLValue(hs->lvalue);
            }
            selfExpr(selfExpr, selfStmt, hs->value.get());
            selfExpr(selfExpr, selfStmt, hs->cond.get());
            selfExpr(selfExpr, selfStmt, hs->body.get());
            selfExpr(selfExpr, selfStmt, hs->iterable.get());
            if (hs->localFunc) {
                selfExpr(selfExpr, selfStmt, hs->localFunc->body.get());
            }
            selfExpr(selfExpr, selfStmt, hs->expr.get());
        };
        for (const auto& st : out->stmts) {
            if (st && st->kind == HirStmt::Kind::Defer) {
                scanDeferExpr(scanDeferExpr, scanDeferStmt, st->body.get());
            }
        }
    }

    popScope();
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkWhenExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    ScopedLexicalTag whenTag(m_state, "w");
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::When;
    out->loc = expr.loc;
    out->hasWhenSubject = expr.hasWhenSubject;
    out->hasWhenSubjectVal = expr.hasWhenSubjectVal;
    const SymTypeId expectedSym = m_state.expectedSym;

    pushScope();
    TypeId subjType = m_types.booleanType();
    SmartCastKey subjKey;
    bool hasSubjKey = false;
    SmartCastKey valSubjKey;
    bool hasValSubjKey = false;

    if (expr.hasWhenSubject) {
        out->whenSubject = checkExpr(*expr.whenSubject, INVALID_TYPE_ID, false);
        subjType = out->whenSubject->type;
        bool mutSubj = false;
        hasSubjKey = tryBuildSmartCastKey(out->whenSubject.get(), subjKey, mutSubj);
        if (expr.hasWhenSubjectVal) {
            LocalBinding lb;
            lb.id = allocLocalId();
            lb.isParam = false;
            lb.isVal = true;
            lb.type = subjType;
            lb.symType = bindingSymType(nullptr, m_symTypeActive ? symTypeOf(*out->whenSubject) : INVALID_SYM_TYPE_ID);
            declareLocal(expr.whenSubjectValName, lb, expr.loc);
            out->whenSubjectLocalId = lb.id;
            valSubjKey = SmartCastKey{SmartCastKey::RootKind::Local, lb.id, {}};
            hasValSubjKey = true;
        }
    }

    TypeId baseSubj = m_types.isValid(subjType) ? m_types.unwrapNullable(subjType) : INVALID_TYPE_ID;
    bool isEnumSubj = m_types.isValid(baseSubj) && m_types.get(baseSubj).kind == TypeKind::Enum;
    bool isSealedSubj = m_types.isValid(baseSubj) && m_types.get(baseSubj).kind == TypeKind::Interface && m_types.get(baseSubj).isSealed;

    bool hasElse = false;
    bool sawTrue = false;
    bool sawFalse = false;
    bool coveredNull = false;
    bool coveredUnit = false;
    bool coveredAllViaType = false;
    std::unordered_map<TypeId, bool> coveredSealedTypes;
    std::unordered_map<uint32_t, bool> coveredEnumVariants;
    TypeId resultType = INVALID_TYPE_ID;
    SymTypeId resultSymType = INVALID_SYM_TYPE_ID;

    SmartCastEnv entryBaseEnv = m_state.smartCasts;
    SmartCastEnv cumNegEnv = m_state.smartCasts;
    std::vector<SmartCastEnv> branchExitEnvs;
    std::vector<bool> branchDiverges;

    auto applyWhenFact = [&](SmartCastEnv& env, const SmartCastFact& fact) {
        if (hasSubjKey) {
            applyFactToEnv(env, subjKey, fact);
        }
        if (hasValSubjKey) {
            applyFactToEnv(env, valSubjKey, fact);
        }
    };

    for (size_t ei = 0; ei < expr.whenEntries.size(); ++ei) {
        const auto& ae = expr.whenEntries[ei];
        HirWhenEntry he;
        he.loc = ae.loc;
        he.isElse = ae.isElse;
        m_state.smartCasts = cumNegEnv;
        SmartCastEnv branchEnv = cumNegEnv;
        SmartCastEnv nextNegEnv = cumNegEnv;

        if (ae.isElse) {
            hasElse = true;
            if (ei + 1 < expr.whenEntries.size()) {
                diagError(m_currentFile, ae.loc, "'else' branch must be the last branch in 'when'");
            }
        } else {
            bool singleCond = (ae.conditions.size() == 1);
            for (const auto& ac : ae.conditions) {
                HirWhenCondition hc;
                hc.loc = ac.loc;
                if (ac.kind == AstWhenCondition::Kind::IsType || ac.kind == AstWhenCondition::Kind::NotIsType) {
                    if (!expr.hasWhenSubject) {
                        diagError(m_currentFile, ac.loc, "'is'/'!is' branch condition requires a 'when' subject");
                    }
                    bool isNeg = (ac.kind == AstWhenCondition::Kind::NotIsType);
                    hc.kind = isNeg ? HirWhenCondition::Kind::NotIsType : HirWhenCondition::Kind::IsType;
                    TypeId targetT = INVALID_TYPE_ID;
                    int32_t varOrd = -1;
                    bool asVariant = false;
                    HirGenericArgBinding wb;
                    if (resolveTypeOrEnumVariant(ac.typeAnnot, subjType, m_currentFile, targetT, varOrd, asVariant)) {
                        if (varOrd < 0 && !asVariant) {
                            if (m_collectDemandBindings) {
                                wb = classifySymbolicType(targetT);
                                m_symWhenCondBindings[&ac] = wb;
                            } else if (auto sit = m_symWhenCondBindings.find(&ac); sit != m_symWhenCondBindings.end()) {
                                wb = sit->second;
                            } else {
                                wb = classifyCurrentFuncTypeName(ac.typeAnnot);
                            }
                            if (wb.callerTypeParamIndex >= 0) {
                                hc.witnessTypeParamIndex = wb.callerTypeParamIndex;
                                hc.witnessSiteNullable = wb.derivedNullable;
                            }
                        }
                        checkTypeCheckAndCastTargetAllowed(targetT, ac.loc, isNeg ? "!is" : "is");
                        if (!checkStaticTypeRelation(subjType, targetT, varOrd)) {
                            bool allowGenericRefWitness =
                                m_inGenericInstantiation && varOrd < 0 && (wb.callerTypeParamIndex >= 0 || wb.isCompound) && (m_types.isReference(subjType) || subjType == m_types.nullableNothingType()) && m_types.isReference(targetT);
                            if (!allowGenericRefWitness) {
                                diagError(m_currentFile, ac.loc, "incompatible 'is' condition in 'when': '" + m_types.nameOf(subjType) + "' and '" + ac.typeAnnot.name + "'");
                            }
                        }
                    }
                    hc.targetType = targetT;
                    hc.enumVariantOrdinal = varOrd;
                    if (!isNeg && m_types.isValid(targetT)) {
                        if (isEnumSubj && varOrd >= 0) {
                            coveredEnumVariants[static_cast<uint32_t>(varOrd)] = true;
                        } else if (isEnumSubj && varOrd < 0 && m_types.isSubtype(baseSubj, m_types.unwrapNullable(targetT))) {
                            coveredAllViaType = true;
                            if (m_types.isNullable(targetT)) {
                                coveredNull = true;
                            }
                        } else if (isSealedSubj && m_types.isSubtype(m_types.unwrapNullable(targetT), baseSubj)) {
                            coveredSealedTypes[m_types.unwrapNullable(targetT)] = true;
                            if (m_types.isNullable(targetT)) {
                                coveredNull = true;
                            }
                        } else if (wb.callerTypeParamIndex < 0 && m_types.isSubtype(baseSubj, m_types.unwrapNullable(targetT))) {
                            coveredAllViaType = true;
                            if (m_types.isNullable(targetT)) {
                                coveredNull = true;
                            }
                        }
                        if (singleCond) {
                            SmartCastFact pf;
                            pf.narrowedType = targetT;
                            pf.narrowedSym = checkTargetSymType(ac.typeAnnot, targetT, varOrd >= 0 || asVariant);
                            pf.enumVariantOrdinal = varOrd;
                            applyWhenFact(branchEnv, pf);
                        }
                    }
                } else if (ac.kind == AstWhenCondition::Kind::Expr) {
                    bool handledEnumShorthand = false;
                    if (expr.hasWhenSubject && isEnumSubj && ac.expr) {
                        std::string candVar;
                        bool matchCandidate = false;
                        if (ac.expr->kind == AstExpr::Kind::Ident) {
                            candVar = ac.expr->name;
                            matchCandidate = (lookupLocal(candVar) == nullptr && lookupGlobal(candVar) == nullptr && m_structs[baseSubj].enumVariantByName.find(candVar) != m_structs[baseSubj].enumVariantByName.end());
                        } else if (ac.expr->kind == AstExpr::Kind::MemberAccess) {
                            std::string qualPath;
                            const AstExpr* curPath = ac.expr->object.get();
                            while (curPath != nullptr) {
                                if (curPath->kind == AstExpr::Kind::Ident) {
                                    qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
                                    break;
                                }
                                if (curPath->kind == AstExpr::Kind::MemberAccess) {
                                    qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
                                    curPath = curPath->object.get();
                                } else {
                                    qualPath.clear();
                                    break;
                                }
                            }
                            size_t dotPos = qualPath.find('.');
                            std::string rootName = (dotPos == std::string::npos) ? qualPath : qualPath.substr(0, dotPos);
                            bool shadowed = rootName.empty() || lookupLocal(rootName) != nullptr || lookupGlobal(rootName) != nullptr;
                            if (!shadowed) {
                                TypeId qualEnum = lookupNamedType(qualPath);
                                if (qualEnum == baseSubj && m_structs[baseSubj].enumVariantByName.find(ac.expr->name) != m_structs[baseSubj].enumVariantByName.end()) {
                                    candVar = ac.expr->name;
                                    matchCandidate = true;
                                }
                            }
                        }
                        if (matchCandidate) {
                            uint32_t vIdx = m_structs[baseSubj].enumVariantByName[candVar];
                            hc.kind = HirWhenCondition::Kind::IsType;
                            hc.targetType = baseSubj;
                            hc.enumVariantOrdinal = static_cast<int32_t>(vIdx);
                            coveredEnumVariants[vIdx] = true;
                            if (singleCond) {
                                SmartCastFact pf;
                                pf.narrowedType = baseSubj;
                                pf.enumVariantOrdinal = static_cast<int32_t>(vIdx);
                                applyWhenFact(branchEnv, pf);
                            }
                            handledEnumShorthand = true;
                        }
                    }
                    if (!handledEnumShorthand) {
                        hc.kind = HirWhenCondition::Kind::Expr;
                        if (expr.hasWhenSubject) {
                            hc.expr = checkExpr(*ac.expr, subjType, false);
                            TypeId ct = hc.expr->type;
                            if (!checkStaticTypeRelation(subjType, ct)) {
                                diagError(m_currentFile, ac.loc, "incompatible condition type in 'when': expected '" + m_types.nameOf(subjType) + "', got '" + m_types.nameOf(ct) + "'");
                            }
                            if (baseSubj == m_types.booleanType() && hc.expr->kind == HirExpr::Kind::BoolLit) {
                                if (hc.expr->boolValue) {
                                    sawTrue = true;
                                } else {
                                    sawFalse = true;
                                }
                            }
                            if (baseSubj == m_types.unitType() && hc.expr->kind == HirExpr::Kind::UnitLit) {
                                coveredUnit = true;
                            }
                            if (isSealedSubj && hc.expr->kind == HirExpr::Kind::GetSingleton && m_types.isSubtype(ct, baseSubj)) {
                                coveredSealedTypes[ct] = true;
                            }
                            if (hc.expr->kind == HirExpr::Kind::NullLit || ct == m_types.nullableNothingType()) {
                                coveredNull = true;
                                const SymTypeId subjSym = m_symTypeActive ? symTypeOf(*out->whenSubject) : INVALID_SYM_TYPE_ID;
                                if (singleCond && subjType != m_types.nullableNothingType() && mayBeNullable(subjType, subjSym)) {
                                    SmartCastFact nf;
                                    nf.narrowedType = m_types.unwrapNullable(subjType);
                                    nf.narrowedSym = m_symTypeActive ? m_symTypes.nonNull(subjSym) : INVALID_SYM_TYPE_ID;
                                    applyWhenFact(nextNegEnv, nf);
                                }
                                if (m_types.isNullable(subjType) && subjType != m_types.nullableNothingType()) {
                                    hc.expr = coerceExprToType(std::move(hc.expr), subjType, ac.loc, nullptr);
                                }
                            } else if (m_types.isNullable(subjType) && m_types.isSubtype(ct, m_types.unwrapNullable(subjType))) {
                                hc.expr = coerceExprToType(std::move(hc.expr), subjType, ac.loc, nullptr);
                            }
                        } else {
                            hc.expr = checkExpr(*ac.expr, m_types.booleanType(), false);
                            if (m_types.isValid(hc.expr->type) && hc.expr->type != m_types.booleanType() && hc.expr->type != m_types.nothingType()) {
                                diagError(m_currentFile, ac.loc, "'when' condition must have type 'Boolean', got '" + m_types.nameOf(hc.expr->type) + "'");
                            }
                            if (singleCond) {
                                ConditionFacts cf = extractConditionFacts(hc.expr.get(), branchEnv);
                                branchEnv = std::move(cf.whenTrue);
                                nextNegEnv = std::move(cf.whenFalse);
                            }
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

        m_state.smartCasts = std::move(branchEnv);
        std::string armTag = ae.isElse ? "else" : "arm";
        {
            ScopedLexicalTag armLexTag(m_state, std::move(armTag));
            he.body = checkExpr(*ae.body, expectedType, isStmtPosition, expectedSym);
        }
        branchExitEnvs.push_back(m_state.smartCasts);
        branchDiverges.push_back(exprAlwaysDiverges(*he.body));
        cumNegEnv = std::move(nextNegEnv);

        if (!isStmtPosition) {
            TypeId bt = he.body->type;
            SymTypeId bSym = m_symTypeActive ? (m_symTypes.isValid(he.body->symType) ? he.body->symType : m_symTypes.unknown()) : INVALID_SYM_TYPE_ID;
            if (m_types.isValid(bt) && bt != m_types.nothingType()) {
                if (!m_types.isValid(resultType)) {
                    resultType = bt;
                    if (m_symTypeActive) {
                        resultSymType = bSym;
                    }
                } else if (resultType != bt) {
                    if (m_types.isValid(expectedType) && m_types.isSubtype(resultType, expectedType) && m_types.isSubtype(bt, expectedType)) {
                        resultType = expectedType;
                        if (m_symTypeActive) {
                            resultSymType = commonBranchSymType(resultSymType, bSym, expectedType);
                        }
                    } else {
                        TypeId common = commonBranchType(resultType, bt);
                        if (m_types.isValid(common)) {
                            resultType = common;
                            if (m_symTypeActive) {
                                resultSymType = commonBranchSymType(resultSymType, bSym, common);
                            }
                        } else {
                            diagError(m_currentFile, ae.body->loc, "incompatible 'when' branch types: '" + m_types.nameOf(resultType) + "' and '" + m_types.nameOf(bt) + "'");
                        }
                    }
                } else if (m_symTypeActive) {
                    resultSymType = commonBranchSymType(resultSymType, bSym, resultType);
                }
            }
        }
        out->whenEntries.push_back(std::move(he));
    }

    popScope();

    bool sealedExhaustive = false;
    if (expr.hasWhenSubject && isSealedSubj) {
        sealedExhaustive = isSealedSubtreeCovered(baseSubj, coveredSealedTypes) && (!m_types.isNullable(subjType) || coveredNull || coveredAllViaType);
    }
    bool enumExhaustive = false;
    if (expr.hasWhenSubject && isEnumSubj) {
        bool allVars = coveredAllViaType;
        if (!allVars && !m_structs[baseSubj].enumVariants.empty()) {
            allVars = true;
            for (size_t vi = 0; vi < m_structs[baseSubj].enumVariants.size(); ++vi) {
                if (!coveredEnumVariants[static_cast<uint32_t>(vi)]) {
                    allVars = false;
                    break;
                }
            }
        }
        enumExhaustive = allVars && (!m_types.isNullable(subjType) || coveredNull || coveredAllViaType);
    }
    bool boolExhaustive = expr.hasWhenSubject && baseSubj == m_types.booleanType() && ((sawTrue && sawFalse) || coveredAllViaType) && (!m_types.isNullable(subjType) || coveredNull || coveredAllViaType);
    bool unitExhaustive = expr.hasWhenSubject && baseSubj == m_types.unitType() && (coveredUnit || coveredAllViaType) && (!m_types.isNullable(subjType) || coveredNull || coveredAllViaType);
    bool nothingNullExhaustive = expr.hasWhenSubject && subjType == m_types.nullableNothingType() && coveredNull;
    bool exhaustive = hasElse || boolExhaustive || unitExhaustive || sealedExhaustive || enumExhaustive || nothingNullExhaustive;

    // 合并各非发散分支的智能转换退出环境
    if (exhaustive && !branchExitEnvs.empty()) {
        bool anyLive = false;
        SmartCastEnv mergedExit;
        for (size_t i = 0; i < branchExitEnvs.size(); ++i) {
            if (branchDiverges[i]) {
                continue;
            }
            if (!anyLive) {
                mergedExit = branchExitEnvs[i];
                anyLive = true;
            } else {
                mergedExit = intersectEnvs(mergedExit, branchExitEnvs[i]);
            }
        }
        if (anyLive) {
            m_state.smartCasts = std::move(mergedExit);
        } else {
            m_state.smartCasts = std::move(entryBaseEnv);
        }
    } else {
        m_state.smartCasts = std::move(entryBaseEnv);
        for (const auto& be : branchExitEnvs) {
            m_state.smartCasts = intersectEnvs(m_state.smartCasts, be);
        }
    }

    if (isStmtPosition) {
        out->type = exprAlwaysDiverges(*out) ? m_types.nothingType() : m_types.unitType();
        return out;
    }

    if (!exhaustive) {
        diagError(m_currentFile, expr.loc, "non-exhaustive 'when' expression; add remaining branches or 'else'");
    }

    if (!m_types.isValid(resultType)) {
        out->type = exprAlwaysDiverges(*out) ? m_types.nothingType() : m_types.unitType();
        if (m_symTypeActive) {
            out->symType = concreteSym(out->type);
        }
    } else {
        out->type = resultType;
        if (m_symTypeActive) {
            out->symType = m_symTypes.isValid(resultSymType) ? resultSymType : m_symTypes.unknown();
        }
        for (size_t ei = 0; ei < out->whenEntries.size(); ++ei) {
            auto& he = out->whenEntries[ei];
            if (he.body && !exprAlwaysDiverges(*he.body)) {
                const auto bodyLoc = he.body->loc;
                he.body = coerceExprToType(std::move(he.body), out->type, bodyLoc, nullptr);
            }
        }
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkZeroedCall(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ZeroInit;
    out->loc = expr.loc;
    out->type = m_types.invalidType();

    if (expr.trailingLambda != nullptr) {
        diagError(m_currentFile, expr.trailingLambda->loc, "'zeroed' does not accept a trailing lambda");
    }
    if (!expr.callArgs.empty()) {
        diagError(m_currentFile, expr.callArgs[0].loc, "'zeroed<T>()' expects 0 arguments");
    }

    TypeId targetType = INVALID_TYPE_ID;
    if (!m_typeParamStack.empty() && expr.callTypeArgs.size() == 1u) {
        std::unordered_set<std::string> activeTps;
        for (const auto& scope : m_typeParamStack) {
            for (const auto& kv : scope.bindings) {
                activeTps.insert(kv.first);
            }
        }
        std::string badTp;
        if (astTypeUsesUnwrappedTypeParam(expr.callTypeArgs[0], activeTps, badTp)) {
            diagError(m_currentFile, expr.loc, "cannot call 'zeroed' with unconstrained type parameter '" + badTp + "'; require a concrete zero-initializable type");
            return out;
        }
    }
    if (expr.callTypeArgs.size() == 1) {
        targetType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
        if (m_types.isValid(targetType)) {
            checkNotMaterializedNullableNothing(targetType, expr.callTypeArgs[0].loc, m_currentFile, "'zeroed'");
        }
    } else if (expr.callTypeArgs.empty() && m_types.isValid(expectedType) && checkNotMaterializedNullableNothing(expectedType, expr.loc, m_currentFile, "'zeroed'")) {
        targetType = expectedType;
    } else if (expr.callTypeArgs.size() > 1) {
        diagError(m_currentFile, expr.loc, "'zeroed' expects exactly 1 type argument: zeroed<T>()");
        return out;
    } else {
        diagError(m_currentFile, expr.loc, "cannot infer type argument for 'zeroed<T>()'; specify it explicitly");
        return out;
    }

    if (!m_types.isValid(targetType) || targetType == m_types.nothingType() || targetType == m_types.nullableNothingType()) {
        return out;
    }

    checkTypePrivateDepLeak(targetType, expr.loc, m_currentFile);
    if (auto sit = m_structs.find(targetType); sit != m_structs.end()) {
        checkPublicInlineAccess(sit->second.visibility, sit->second.isPublishedApi, m_types.nameOf(targetType), expr.loc);
    }

    std::string zeroErr;
    if (!isZeroInitializableType(targetType, m_currentFile, &zeroErr)) {
        diagError(m_currentFile, expr.loc, "type '" + m_types.nameOf(targetType) + "' cannot be zero-initialized via 'zeroed'" + (zeroErr.empty() ? "" : (": " + zeroErr)));
        return out;
    }
    out->type = targetType;
    out->symType = m_symTypeActive ? bindingSymType(expr.callTypeArgs.empty() ? nullptr : &expr.callTypeArgs[0], expectedSymOf(expectedType)) : INVALID_SYM_TYPE_ID;
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkInlineArrayCtor(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ArrayInitLambda;
    out->loc = expr.loc;

    if (expr.callTypeArgs.size() != 1 || !expr.callArrayLenExpr) {
        diagError(m_currentFile, expr.loc, "InlineArray expects InlineArray<T, N>() or InlineArray<T, N> { i -> ... }");
        out->type = m_types.invalidType();
        return out;
    }
    if (!expr.callArgs.empty()) {
        diagError(m_currentFile, expr.callArgs[0].loc, "InlineArray constructor does not accept value arguments");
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
    if (!m_types.isValid(elemType) || elemType == m_types.unitType() || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
        diagError(m_currentFile, expr.loc, "invalid InlineArray element type");
        out->type = m_types.invalidType();
        return out;
    }

    TypeId arrType = m_types.internArray(elemType, static_cast<uint32_t>(n));
    out->type = arrType;
    const SymTypeId elemSym = declaredElemSymType(expr, INVALID_TYPE_ID);
    if (m_symTypeActive) {
        out->symType = m_symTypes.internInlineArray(elemSym, static_cast<uint32_t>(n));
    }

    if (!expr.trailingLambda) {
        if (!m_typeParamStack.empty() && expr.callTypeArgs.size() == 1u) {
            std::unordered_set<std::string> activeTps;
            for (const auto& scope : m_typeParamStack) {
                for (const auto& kv : scope.bindings) {
                    activeTps.insert(kv.first);
                }
            }
            std::string badTp;
            if (astTypeUsesUnwrappedTypeParam(expr.callTypeArgs[0], activeTps, badTp)) {
                diagError(m_currentFile, expr.loc, "cannot construct zero-initialized 'InlineArray' with unconstrained type parameter '" + badTp + "'; require a concrete zero-initializable type");
            }
        }
        std::string zeroErr;
        if (!isZeroInitializableType(elemType, m_currentFile, &zeroErr)) {
            diagError(m_currentFile, expr.loc, "InlineArray<T, N>() requires a zero-initializable element type, got '" + m_types.nameOf(elemType) + "'" + (zeroErr.empty() ? "" : (": " + zeroErr)));
        }
        out->kind = HirExpr::Kind::ZeroInit;
        (void)expectedType;
        return out;
    }

    pushScope();
    std::string idxName = "it";
    const auto& tl = *expr.trailingLambda;
    if (tl.hasExplicitArrow) {
        if (tl.lambdaParams.size() != 1 || tl.lambdaParams[0].isDestructure || tl.lambdaParams[0].hasTypeAnnot) {
            diagError(m_currentFile, tl.loc, "InlineArray initializer lambda expects at most 1 untyped index parameter");
        } else {
            idxName = tl.lambdaParams[0].name;
        }
    } else if (!tl.lambdaParams.empty()) {
        idxName = tl.lambdaParams[0].name;
    }
    LocalBinding idxLb;
    idxLb.id = allocLocalId();
    idxLb.isParam = false;
    idxLb.isVal = true;
    idxLb.type = m_types.intType();
    if (idxName != "_") {
        declareLocal(idxName, idxLb, tl.loc);
    }
    out->arrayIdxLocalId = idxLb.id;

    // 内联初始化 Lambda，允许捕获任意外层 val 与 var
    out->arrayInitBody = checkExpr(*tl.lambdaBody, elemType, false, elemSym);
    if (m_types.isValid(out->arrayInitBody->type) && !m_types.isSubtype(out->arrayInitBody->type, elemType) && out->arrayInitBody->type != m_types.nothingType()) {
        diagError(m_currentFile, tl.loc, "InlineArray initializer type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(out->arrayInitBody->type) + "'");
    } else {
        checkExprSymRelation(*out->arrayInitBody, elemSym, elemType);
    }
    out->arrayInitBody = coerceExprToType(std::move(out->arrayInitBody), elemType, tl.loc, nullptr);
    popScope();
    if (isPureZeroInitExpr(out->arrayInitBody.get()) && isZeroInitializableType(elemType, m_currentFile)) {
        out->kind = HirExpr::Kind::ZeroInit;
        out->arrayInitBody.reset();
    }
    (void)expectedType;
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkInlineArrayOf(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ArrayInitList;
    out->loc = expr.loc;

    if (expr.trailingLambda != nullptr) {
        diagError(m_currentFile, expr.trailingLambda->loc, "'inlineArrayOf' does not accept a trailing lambda");
    }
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

    bool explicitElemType = m_types.isValid(elemType);
    SymTypeId elemSym = explicitElemType ? declaredElemSymType(expr, expectedType) : INVALID_SYM_TYPE_ID;
    for (size_t i = 0; i < expr.callArgs.size(); ++i) {
        if (!expr.callArgs[i].name.empty()) {
            diagError(m_currentFile, expr.callArgs[i].loc, "named arguments are not allowed in 'inlineArrayOf'");
        }
        auto elemHir = checkExpr(*expr.callArgs[i].value, explicitElemType ? elemType : INVALID_TYPE_ID, false, elemSym);
        const TypeId prevElemType = elemType;
        if (!explicitElemType && m_types.isValid(elemHir->type) && elemHir->type != m_types.nothingType()) {
            if (!m_types.isValid(elemType)) {
                elemType = elemHir->type;
            } else {
                TypeId common = commonBranchType(elemType, elemHir->type);
                if (m_types.isValid(common)) {
                    elemType = common;
                } else {
                    diagError(m_currentFile, expr.callArgs[i].loc, "element type mismatch in 'inlineArrayOf': expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(elemHir->type) + "'");
                }
            }
        } else if (m_types.isValid(elemType) && m_types.isValid(elemHir->type) && !m_types.isSubtype(elemHir->type, elemType)) {
            diagError(m_currentFile, expr.callArgs[i].loc, "element type mismatch in 'inlineArrayOf': expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(elemHir->type) + "'");
        } else if (explicitElemType && m_types.isValid(elemType)) {
            checkExprSymRelation(*elemHir, elemSym, elemType);
        }
        if (m_symTypeActive && !explicitElemType && elemHir->type != m_types.nothingType()) {
            elemSym = m_types.isValid(prevElemType) ? commonBranchSymType(elemSym, symTypeOf(*elemHir), elemType) : symTypeOf(*elemHir);
        }
        out->arrayElems.push_back(std::move(elemHir));
    }

    if (!m_types.isValid(elemType) || elemType == m_types.unitType() || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
        diagError(m_currentFile, expr.loc, "cannot infer valid element type for 'inlineArrayOf'");
        out->type = m_types.invalidType();
        return out;
    }
    for (size_t i = 0; i < out->arrayElems.size(); ++i) {
        out->arrayElems[i] = coerceExprToType(std::move(out->arrayElems[i]), elemType, expr.callArgs[i].loc, nullptr);
    }

    out->type = m_types.internArray(elemType, static_cast<uint32_t>(out->arrayElems.size()));
    if (m_symTypeActive) {
        out->symType = m_symTypes.internInlineArray(m_symTypes.isValid(elemSym) ? elemSym : m_symTypes.unknown(), static_cast<uint32_t>(out->arrayElems.size()));
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkArrayCtor(const AstExpr& expr, TypeId expectedType) {
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };
    if (expr.callArrayLenExpr != nullptr) {
        diagError(m_currentFile, expr.loc, "Array<T> takes runtime length argument 'Array<T>(size)', not compile-time 'Array<T, N>'");
        return errOut();
    }
    auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), "Array");
    for (const auto& av : argViews) {
        if (av.isSpread) {
            diagError(m_currentFile, av.loc, "spread operator '*' is not allowed in 'Array' constructor");
            return errOut();
        }
    }
    if (argViews.empty() || argViews.size() > 2u) {
        diagError(m_currentFile, expr.loc, "Array constructor expects 'Array<T>(size)' or 'Array<T>(size) { i -> ... }'");
        return errOut();
    }

    TypeId elemType = INVALID_TYPE_ID;
    if (expr.callTypeArgs.size() == 1u) {
        elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
        if (m_types.isValid(elemType) && !checkNotMaterializedNullableNothing(elemType, expr.callTypeArgs[0].loc, m_currentFile, "'Array'")) {
            return errOut();
        }
    } else if (expr.callTypeArgs.size() > 1u) {
        diagError(m_currentFile, expr.loc, "'Array' expects at most 1 type argument: Array<T>");
        return errOut();
    } else if (m_types.isValid(expectedType)) {
        TypeId expBase = m_types.unwrapNullable(expectedType);
        if (m_types.get(expBase).kind == TypeKind::Class && m_types.get(expBase).isBuiltinArray) {
            elemType = m_types.builtinArrayElemType(expBase);
        }
    }

    SymTypeId elemSym = declaredElemSymType(expr, expectedType);
    auto withArraySym = [&](std::unique_ptr<HirExpr> arr) {
        if (m_symTypeActive && arr != nullptr) {
            arr->symType = m_symTypes.internBuiltinArray(m_symTypes.isValid(elemSym) ? elemSym : m_symTypes.unknown());
        }
        return arr;
    };

    if (!argViews[0].name.empty() && argViews[0].name != "size") {
        diagError(m_currentFile, argViews[0].loc, "unexpected named argument '" + argViews[0].name + "' in 'Array' constructor");
    }
    auto sizeHir = checkExpr(*argViews[0].value, m_types.intType(), false);
    if (m_types.isValid(sizeHir->type) && sizeHir->type != m_types.intType() && sizeHir->type != m_types.nothingType()) {
        diagError(m_currentFile, argViews[0].loc, "'Array' size must have type 'Int', got '" + m_types.nameOf(sizeHir->type) + "'");
    }
    sizeHir = coerceExprToType(std::move(sizeHir), m_types.intType(), argViews[0].loc, nullptr);

    if (argViews.size() == 1u) {
        if (!m_typeParamStack.empty() && expr.callTypeArgs.size() == 1u) {
            std::unordered_set<std::string> activeTps;
            for (const auto& scope : m_typeParamStack) {
                for (const auto& kv : scope.bindings) {
                    activeTps.insert(kv.first);
                }
            }
            std::string badTp;
            if (astTypeUsesUnwrappedTypeParam(expr.callTypeArgs[0], activeTps, badTp)) {
                diagError(m_currentFile, expr.loc, "cannot construct zero-initialized 'Array' with unconstrained type parameter '" + badTp + "'; require a concrete zero-initializable type");
                return errOut();
            }
        }
        if (!m_types.isValid(elemType)) {
            diagError(m_currentFile, expr.loc, "cannot infer element type for 'Array<T>(size)'; specify type argument explicitly");
            return errOut();
        }
        if (elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
            diagError(m_currentFile, expr.loc, "invalid Array element type '" + m_types.nameOf(elemType) + "'");
            return errOut();
        }
        checkTypePrivateDepLeak(elemType, expr.loc, m_currentFile);
        std::string zeroErr;
        if (!isZeroInitializableType(elemType, m_currentFile, &zeroErr)) {
            diagError(m_currentFile, expr.loc, "Array<T>(size) requires a zero-initializable element type, got '" + m_types.nameOf(elemType) + "'" + (zeroErr.empty() ? "" : (": " + zeroErr)));
            return errOut();
        }
        TypeId arrTid = instantiateGenericType("Array", {elemType}, expr.loc, m_currentFile);
        if (!m_types.isValid(arrTid)) {
            return errOut();
        }
        return withArraySym(buildArrayAllocHir(arrTid, std::move(sizeHir), expr.loc));
    }

    if (!argViews[1].name.empty() && argViews[1].name != "init") {
        diagError(m_currentFile, argViews[1].loc, "unexpected named argument '" + argViews[1].name + "' in 'Array' constructor");
    }

    auto makeIntLit = [&](uint64_t v, const SourceLoc& loc) {
        auto lit = std::make_unique<HirExpr>();
        lit->kind = HirExpr::Kind::IntLit;
        lit->loc = loc;
        lit->type = m_types.intType();
        lit->rawIntBits = v;
        return lit;
    };
    auto makeLocalRef = [&](uint32_t lid, TypeId ty, const SourceLoc& loc) {
        auto r = std::make_unique<HirExpr>();
        r->kind = HirExpr::Kind::LocalRef;
        r->loc = loc;
        r->symbolId = lid;
        r->type = ty;
        return r;
    };
    auto makeVarDecl = [&](uint32_t lid, const std::string& vname, TypeId ty, bool isVal, std::unique_ptr<HirExpr> init, const SourceLoc& loc) {
        auto vd = std::make_unique<HirStmt>();
        vd->kind = HirStmt::Kind::VarDecl;
        vd->loc = loc;
        vd->varId = lid;
        vd->varName = vname;
        vd->varType = ty;
        vd->isVal = isVal;
        vd->value = std::move(init);
        return vd;
    };

    const AstExpr& initAst = *argViews[1].value;
    if (initAst.kind == AstExpr::Kind::Lambda) {
        pushScope();
        std::string idxName = "it";
        if (initAst.hasExplicitArrow) {
            if (initAst.lambdaParams.size() != 1u || initAst.lambdaParams[0].isDestructure) {
                diagError(m_currentFile, initAst.loc, "Array initializer lambda expects 1 index parameter");
            } else {
                if (initAst.lambdaParams[0].hasTypeAnnot) {
                    TypeId pt = resolveTypeName(initAst.lambdaParams[0].typeAnnot, m_currentFile);
                    if (m_types.isValid(pt) && pt != m_types.intType()) {
                        diagError(m_currentFile, initAst.loc, "Array initializer lambda parameter must have type 'Int', got '" + m_types.nameOf(pt) + "'");
                    }
                }
                idxName = initAst.lambdaParams[0].name;
            }
        } else if (!initAst.lambdaParams.empty()) {
            idxName = initAst.lambdaParams[0].name;
        }
        LocalBinding idxLb;
        idxLb.id = allocLocalId();
        idxLb.isParam = false;
        idxLb.isVal = true;
        idxLb.type = m_types.intType();
        if (idxName != "_") {
            declareLocal(idxName, idxLb, initAst.loc);
        }

        auto lamBody = checkExpr(*initAst.lambdaBody, elemType, false, elemSym);
        popScope();
        if (m_symTypeActive && !m_types.isValid(elemType)) {
            elemSym = symTypeOf(*lamBody);
        }

        if (!m_types.isValid(elemType) && m_types.isValid(lamBody->type) && lamBody->type != m_types.nothingType() && lamBody->type != m_types.nullableNothingType()) {
            elemType = lamBody->type;
        }
        if (!m_types.isValid(elemType) || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
            diagError(m_currentFile, expr.loc, "cannot infer valid element type for 'Array'");
            return errOut();
        }
        if (m_types.isValid(lamBody->type) && !m_types.isSubtype(lamBody->type, elemType) && lamBody->type != m_types.nothingType()) {
            diagError(m_currentFile, initAst.loc, "Array initializer type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(lamBody->type) + "'");
        } else if (m_symTypes.isValid(elemSym)) {
            checkExprSymRelation(*lamBody, elemSym, elemType);
        }
        lamBody = coerceExprToType(std::move(lamBody), elemType, initAst.loc, nullptr);

        TypeId arrTid = instantiateGenericType("Array", {elemType}, expr.loc, m_currentFile);
        if (!m_types.isValid(arrTid)) {
            return errOut();
        }
        if (isPureZeroInitExpr(lamBody.get()) && isZeroInitializableType(elemType, m_currentFile)) {
            return withArraySym(buildArrayAllocHir(arrTid, std::move(sizeHir), expr.loc));
        }

        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = expr.loc;
        blk->type = arrTid;

        uint32_t nLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(nLocal, "__arr_n", m_types.intType(), true, std::move(sizeHir), expr.loc));
        uint32_t arrLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(arrLocal, "__arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(nLocal, m_types.intType(), expr.loc), expr.loc), expr.loc));
        uint32_t idxLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(idxLocal, "__arr_i", m_types.intType(), false, makeIntLit(0ULL, expr.loc), expr.loc));

        auto cond = std::make_unique<HirExpr>();
        cond->kind = HirExpr::Kind::Binary;
        cond->loc = expr.loc;
        cond->binaryOp = HirBinaryOp::Lt;
        cond->type = m_types.booleanType();
        cond->lhs = makeLocalRef(idxLocal, m_types.intType(), expr.loc);
        cond->rhs = makeLocalRef(nLocal, m_types.intType(), expr.loc);

        auto loopBody = std::make_unique<HirExpr>();
        loopBody->kind = HirExpr::Kind::Block;
        loopBody->loc = initAst.loc;
        loopBody->type = m_types.unitType();
        loopBody->stmts.push_back(makeVarDecl(idxLb.id, idxName, m_types.intType(), true, makeLocalRef(idxLocal, m_types.intType(), initAst.loc), initAst.loc));

        auto storeSt = std::make_unique<HirStmt>();
        storeSt->kind = HirStmt::Kind::Assign;
        storeSt->loc = initAst.loc;
        storeSt->assignOp = AssignOp::Assign;
        storeSt->lvalue.rootKind = HirLValue::RootKind::Local;
        storeSt->lvalue.rootId = arrLocal;
        storeSt->lvalue.rootType = arrTid;
        HirLValueStep step;
        step.kind = HirLValueStep::Kind::RawArrayIndex;
        step.loc = initAst.loc;
        step.indexExpr = makeLocalRef(idxLocal, m_types.intType(), initAst.loc);
        step.resultType = elemType;
        storeSt->lvalue.steps.push_back(std::move(step));
        storeSt->value = std::move(lamBody);
        loopBody->stmts.push_back(std::move(storeSt));

        auto addOne = std::make_unique<HirExpr>();
        addOne->kind = HirExpr::Kind::Binary;
        addOne->loc = expr.loc;
        addOne->binaryOp = HirBinaryOp::Add;
        addOne->type = m_types.intType();
        addOne->lhs = makeLocalRef(idxLocal, m_types.intType(), expr.loc);
        addOne->rhs = makeIntLit(1ULL, expr.loc);
        auto incSt = std::make_unique<HirStmt>();
        incSt->kind = HirStmt::Kind::Assign;
        incSt->loc = expr.loc;
        incSt->assignOp = AssignOp::Assign;
        incSt->lvalue.rootKind = HirLValue::RootKind::Local;
        incSt->lvalue.rootId = idxLocal;
        incSt->lvalue.rootType = m_types.intType();
        incSt->value = std::move(addOne);
        loopBody->stmts.push_back(std::move(incSt));

        auto wh = std::make_unique<HirStmt>();
        wh->kind = HirStmt::Kind::While;
        wh->loc = expr.loc;
        wh->loopId = nextLoopId();
        wh->cond = std::move(cond);
        wh->body = std::move(loopBody);
        blk->stmts.push_back(std::move(wh));
        blk->tailExpr = makeLocalRef(arrLocal, arrTid, expr.loc);
        return withArraySym(std::move(blk));
    }

    TypeId expFnType = m_types.isValid(elemType) ? m_types.internFunction({m_types.intType()}, elemType) : INVALID_TYPE_ID;
    auto fnHir = checkExpr(initAst, expFnType, false, m_symTypes.isValid(elemSym) ? m_symTypes.internFunction(false, {concreteSym(m_types.intType())}, elemSym) : INVALID_SYM_TYPE_ID);
    TypeId fnType = fnHir->type;
    if (!m_types.isValid(fnType) || m_types.get(fnType).kind != TypeKind::Function || m_types.get(fnType).funcParamTypes.size() != 1u || m_types.get(fnType).funcParamTypes[0] != m_types.intType()) {
        diagError(m_currentFile, argViews[1].loc, "Array initializer must be '(Int) -> T'");
        return errOut();
    }
    TypeId retElem = m_types.get(fnType).funcReturnType;
    if (!m_types.isValid(elemType)) {
        elemType = retElem;
        if (m_symTypeActive) {
            const SymTypeNode fnNode = m_symTypes.get(symTypeOf(*fnHir));
            elemSym = fnNode.kind == SymTypeKind::Function ? fnNode.ret : m_symTypes.unknown();
        }
    } else if (!m_types.isSubtype(retElem, elemType)) {
        diagError(m_currentFile, argViews[1].loc, "Array initializer return type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(retElem) + "'");
    } else if (m_symTypes.isValid(elemSym)) {
        const SymTypeNode fnNode = m_symTypes.get(symTypeOf(*fnHir));
        checkSymAssignRelation(fnNode.kind == SymTypeKind::Function ? fnNode.ret : m_symTypes.unknown(), elemSym, retElem, elemType);
    }
    if (!m_types.isValid(elemType) || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
        diagError(m_currentFile, expr.loc, "invalid Array element type");
        return errOut();
    }
    TypeId arrTid = instantiateGenericType("Array", {elemType}, expr.loc, m_currentFile);
    if (!m_types.isValid(arrTid)) {
        return errOut();
    }

    auto blk = std::make_unique<HirExpr>();
    blk->kind = HirExpr::Kind::Block;
    blk->loc = expr.loc;
    blk->type = arrTid;

    uint32_t nLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(nLocal, "__arr_n", m_types.intType(), true, std::move(sizeHir), expr.loc));
    uint32_t arrLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(arrLocal, "__arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(nLocal, m_types.intType(), expr.loc), expr.loc), expr.loc));
    uint32_t fnLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(fnLocal, "__arr_fn", fnType, true, std::move(fnHir), argViews[1].loc));
    uint32_t idxLocal = allocLocalId();
    blk->stmts.push_back(makeVarDecl(idxLocal, "__arr_i", m_types.intType(), false, makeIntLit(0ULL, expr.loc), expr.loc));

    auto cond = std::make_unique<HirExpr>();
    cond->kind = HirExpr::Kind::Binary;
    cond->loc = expr.loc;
    cond->binaryOp = HirBinaryOp::Lt;
    cond->type = m_types.booleanType();
    cond->lhs = makeLocalRef(idxLocal, m_types.intType(), expr.loc);
    cond->rhs = makeLocalRef(nLocal, m_types.intType(), expr.loc);

    auto loopBody = std::make_unique<HirExpr>();
    loopBody->kind = HirExpr::Kind::Block;
    loopBody->loc = argViews[1].loc;
    loopBody->type = m_types.unitType();

    auto call = std::make_unique<HirExpr>();
    call->kind = HirExpr::Kind::ClosureCall;
    call->loc = argViews[1].loc;
    call->type = retElem;
    call->object = makeLocalRef(fnLocal, fnType, argViews[1].loc);
    call->callArgs.push_back(HirCallArgInit{0u, makeLocalRef(idxLocal, m_types.intType(), argViews[1].loc)});

    auto storeSt = std::make_unique<HirStmt>();
    storeSt->kind = HirStmt::Kind::Assign;
    storeSt->loc = argViews[1].loc;
    storeSt->assignOp = AssignOp::Assign;
    storeSt->lvalue.rootKind = HirLValue::RootKind::Local;
    storeSt->lvalue.rootId = arrLocal;
    storeSt->lvalue.rootType = arrTid;
    HirLValueStep step;
    step.kind = HirLValueStep::Kind::RawArrayIndex;
    step.loc = argViews[1].loc;
    step.indexExpr = makeLocalRef(idxLocal, m_types.intType(), argViews[1].loc);
    step.resultType = elemType;
    storeSt->lvalue.steps.push_back(std::move(step));
    storeSt->value = coerceExprToType(std::move(call), elemType, argViews[1].loc, nullptr);
    loopBody->stmts.push_back(std::move(storeSt));

    auto addOne = std::make_unique<HirExpr>();
    addOne->kind = HirExpr::Kind::Binary;
    addOne->loc = expr.loc;
    addOne->binaryOp = HirBinaryOp::Add;
    addOne->type = m_types.intType();
    addOne->lhs = makeLocalRef(idxLocal, m_types.intType(), expr.loc);
    addOne->rhs = makeIntLit(1ULL, expr.loc);
    auto incSt = std::make_unique<HirStmt>();
    incSt->kind = HirStmt::Kind::Assign;
    incSt->loc = expr.loc;
    incSt->assignOp = AssignOp::Assign;
    incSt->lvalue.rootKind = HirLValue::RootKind::Local;
    incSt->lvalue.rootId = idxLocal;
    incSt->lvalue.rootType = m_types.intType();
    incSt->value = std::move(addOne);
    loopBody->stmts.push_back(std::move(incSt));

    auto wh = std::make_unique<HirStmt>();
    wh->kind = HirStmt::Kind::While;
    wh->loc = expr.loc;
    wh->loopId = nextLoopId();
    wh->cond = std::move(cond);
    wh->body = std::move(loopBody);
    blk->stmts.push_back(std::move(wh));
    blk->tailExpr = makeLocalRef(arrLocal, arrTid, expr.loc);
    return withArraySym(std::move(blk));
}

std::unique_ptr<HirExpr> TypeChecker::checkEmptyArrayCall(const AstExpr& expr, TypeId expectedType) {
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };
    if (expr.trailingLambda != nullptr) {
        diagError(m_currentFile, expr.trailingLambda->loc, "'emptyArray' does not accept a trailing lambda");
    }
    if (!expr.callArgs.empty()) {
        diagError(m_currentFile, expr.callArgs[0].loc, "'emptyArray<T>()' expects 0 arguments");
    }
    TypeId elemType = INVALID_TYPE_ID;
    if (expr.callTypeArgs.size() == 1u) {
        elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
        if (m_types.isValid(elemType) && !checkNotMaterializedNullableNothing(elemType, expr.callTypeArgs[0].loc, m_currentFile, "'emptyArray'")) {
            return errOut();
        }
    } else if (expr.callTypeArgs.size() > 1u) {
        diagError(m_currentFile, expr.loc, "'emptyArray' expects 1 type argument");
        return errOut();
    } else if (m_types.isValid(expectedType)) {
        TypeId expBase = m_types.unwrapNullable(expectedType);
        if (m_types.get(expBase).kind == TypeKind::Class && m_types.get(expBase).isBuiltinArray) {
            elemType = m_types.builtinArrayElemType(expBase);
        }
    }
    if (!m_types.isValid(elemType)) {
        diagError(m_currentFile, expr.loc, "cannot infer element type for 'emptyArray<T>()'; specify type argument explicitly");
        return errOut();
    }
    return buildCompactArrayFromElems(elemType, {}, true, expr.loc, declaredElemSymType(expr, expectedType));
}

std::unique_ptr<HirExpr> TypeChecker::checkArrayOf(const AstExpr& expr, TypeId expectedType) {
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->kind = HirExpr::Kind::UnitLit;
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };
    if (expr.trailingLambda != nullptr) {
        diagError(m_currentFile, expr.trailingLambda->loc, "'arrayOf' does not accept a trailing lambda");
    }
    auto argViews = buildCallArgViews(expr.callArgs, nullptr, "arrayOf");
    for (const auto& av : argViews) {
        if (!av.name.empty()) {
            diagError(m_currentFile, av.loc, "named arguments are not allowed in 'arrayOf'");
        }
    }
    TypeId elemType = INVALID_TYPE_ID;
    if (!expr.callTypeArgs.empty()) {
        if (expr.callTypeArgs.size() != 1u) {
            diagError(m_currentFile, expr.loc, "'arrayOf' accepts at most 1 type argument");
        }
        elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
        if (m_types.isValid(elemType) && !checkNotMaterializedNullableNothing(elemType, expr.callTypeArgs[0].loc, m_currentFile, "'arrayOf'")) {
            return errOut();
        }
    } else if (m_types.isValid(expectedType)) {
        TypeId expBase = m_types.unwrapNullable(expectedType);
        if (m_types.get(expBase).kind == TypeKind::Class && m_types.get(expBase).isBuiltinArray) {
            elemType = m_types.builtinArrayElemType(expBase);
        }
    }
    if (!m_types.isValid(elemType)) {
        for (const auto& av : argViews) {
            if (av.value == nullptr || av.value->kind == AstExpr::Kind::Lambda || av.value->kind == AstExpr::Kind::FuncRef || av.value->kind == AstExpr::Kind::NullLit) {
                continue;
            }
            size_t saved = m_diag.items().size();
            auto probe = checkExpr(*av.value, INVALID_TYPE_ID, false);
            TypeId candT = INVALID_TYPE_ID;
            if (m_diag.items().size() == saved && m_types.isValid(probe->type) && probe->type != m_types.nothingType()) {
                if (!av.isSpread) {
                    candT = probe->type;
                } else {
                    const TypeInfo& pti = m_types.get(probe->type);
                    if (pti.kind == TypeKind::InlineArray) {
                        candT = pti.elemType;
                    } else if (pti.kind == TypeKind::Class && pti.isBuiltinArray) {
                        candT = m_types.builtinArrayElemType(probe->type);
                    } else if (pti.genericBaseName == "List" && !pti.genericDisplayArgs.empty()) {
                        candT = pti.genericDisplayArgs[0];
                    } else {
                        for (TypeId iid : pti.implementedInterfaces) {
                            const TypeInfo& iti = m_types.get(iid);
                            if (iti.genericBaseName == "List" && !iti.genericDisplayArgs.empty()) {
                                candT = iti.genericDisplayArgs[0];
                                break;
                            }
                        }
                    }
                }
            } else {
                m_diag.truncate(saved);
            }
            if (m_types.isValid(candT)) {
                if (!m_types.isValid(elemType)) {
                    elemType = candT;
                } else if (TypeId common = commonBranchType(elemType, candT); m_types.isValid(common)) {
                    elemType = common;
                }
            }
        }
    }
    if (!m_types.isValid(elemType)) {
        diagError(m_currentFile, expr.loc, "cannot infer valid element type for 'arrayOf'");
        return errOut();
    }
    return buildCompactArrayFromElems(elemType, argViews, true, expr.loc, declaredElemSymType(expr, expectedType));
}

std::unique_ptr<HirExpr> TypeChecker::wrapSamLambdaOrFuncRef(TypeId samIfaceType, const AstExpr& argAst, const SourceLoc& loc, const std::string& implicitLabel, SymTypeId samIfaceSym) {
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->loc = loc;
        err->type = m_types.invalidType();
        return err;
    };
    const SamWrapperInfo* wrapper = getOrCreateSamWrapper(samIfaceType);
    if (wrapper == nullptr) {
        diagError(m_currentFile, loc, "cannot perform SAM conversion for interface '" + m_types.nameOf(samIfaceType) + "'");
        return errOut();
    }
    SymTypeId fnSym = INVALID_SYM_TYPE_ID;
    if (m_symTypeActive) {
        if (!m_symTypes.isValid(samIfaceSym)) {
            samIfaceSym = independentConcreteSym(samIfaceType);
        }
        InterfaceMethodSig samSig;
        extractFunInterfaceMethodSig(samIfaceType, samSig);
        fnSym = slotRefSymType(samSig, samIfaceSym, false);
    }
    ExpectedSymScope symScope(*this, fnSym);
    std::unique_ptr<HirExpr> fnHir;
    if (argAst.kind == AstExpr::Kind::Lambda) {
        fnHir = checkLambdaExpr(argAst, wrapper->fnType, implicitLabel);
    } else if (argAst.kind == AstExpr::Kind::FuncRef) {
        fnHir = checkFuncRefExpr(argAst, wrapper->fnType);
    } else {
        diagError(m_currentFile, loc, "SAM conversion to '" + m_types.nameOf(samIfaceType) + "' accepts only a lambda literal or function reference");
        return errOut();
    }
    if (m_types.isValid(fnHir->type) && fnHir->type != wrapper->fnType && fnHir->type != m_types.nothingType()) {
        diagError(m_currentFile, argAst.loc, "SAM lambda/function type mismatch: expected '" + m_types.nameOf(wrapper->fnType) + "', got '" + m_types.nameOf(fnHir->type) + "'");
    }
    auto ctorCall = std::make_unique<HirExpr>();
    ctorCall->kind = HirExpr::Kind::StructConstruct;
    ctorCall->loc = loc;
    ctorCall->symbolId = wrapper->ctorFuncId;
    ctorCall->type = samIfaceType;
    ctorCall->symType = samIfaceSym;
    ctorCall->callArgs.push_back(HirCallArgInit{0u, std::move(fnHir)});
    return ctorCall;
}

std::unique_ptr<HirExpr> TypeChecker::checkLambdaExpr(const AstExpr& expr, TypeId expectedType, const std::string& implicitLabel, bool isInlineLambda, bool isCrossinline, const std::vector<TypeId>* overrideParamTypes, bool overrideIsRecvFn,
                                                      SymTypeId overrideSym, bool overrideIsSuspend) {
    ScopedLexicalTag lamTag(m_state, "lam");
    TypeId fnExpected = unwrapFunExpected(expectedType);
    std::string effLabel = !expr.label.empty() ? expr.label : implicitLabel;
    const bool isExpSuspend = m_types.isValid(fnExpected) ? m_types.get(fnExpected).isSuspend : overrideIsSuspend;
    const bool lambdaInSuspend = (isInlineLambda && !isCrossinline) ? (m_state.inSuspend || isExpSuspend) : isExpSuspend;

    std::vector<TypeId> expParamTypes;
    bool hasExpParams = false;
    bool hasExpRet = false;
    bool isRecvFn = false;
    TypeId recvFnType = INVALID_TYPE_ID;
    TypeId expRetType = INVALID_TYPE_ID;
    if (m_types.isValid(fnExpected)) {
        const auto& fInfo = m_types.get(fnExpected);
        isRecvFn = fInfo.isReceiverFunc && !fInfo.funcParamTypes.empty();
        if (isRecvFn) {
            recvFnType = fInfo.funcParamTypes[0];
            expParamTypes.assign(fInfo.funcParamTypes.begin() + 1, fInfo.funcParamTypes.end());
        } else {
            expParamTypes = fInfo.funcParamTypes;
        }
        hasExpParams = true;
        expRetType = fInfo.funcReturnType;
        hasExpRet = m_types.isValid(expRetType);
    } else if (overrideParamTypes != nullptr) {
        isRecvFn = overrideIsRecvFn && !overrideParamTypes->empty();
        if (isRecvFn) {
            recvFnType = (*overrideParamTypes)[0];
            expParamTypes.assign(overrideParamTypes->begin() + 1, overrideParamTypes->end());
        } else {
            expParamTypes = *overrideParamTypes;
        }
        hasExpParams = true;
        hasExpRet = false;
    }

    // 期望函数类型的符号来源，按 [接收者, 形参...] 排列；期望不可用时逐个按具体类型判定
    std::vector<SymTypeId> expParamSyms;
    SymTypeId recvFnSym = INVALID_SYM_TYPE_ID;
    SymTypeId expRetSym = INVALID_SYM_TYPE_ID;
    if (m_symTypeActive) {
        const size_t recvCount = isRecvFn ? 1u : 0u;
        const SymTypeNode expNode = m_symTypes.get(m_types.isValid(fnExpected) ? m_symTypes.unwrapNullable(expectedSymOf(expectedType)) : overrideSym);
        const bool isFnNode = expNode.kind == SymTypeKind::Function && expNode.args.size() == recvCount + expParamTypes.size();
        if (isRecvFn) {
            recvFnSym = isFnNode ? expNode.args[0] : independentConcreteSym(recvFnType);
        }
        for (size_t i = 0; i < expParamTypes.size(); ++i) {
            expParamSyms.push_back(isFnNode ? expNode.args[recvCount + i] : independentConcreteSym(expParamTypes[i]));
        }
        if (hasExpRet) {
            expRetSym = isFnNode ? expNode.ret : independentConcreteSym(expRetType);
        }
    }

    struct ResolvedLambdaParam {
        SourceLoc loc;
        std::string name;
        TypeId type = INVALID_TYPE_ID;
        SymTypeId symType = INVALID_SYM_TYPE_ID;
        bool isDestructure = false;
        const AstLambdaParam* astParam = nullptr;
    };
    std::vector<ResolvedLambdaParam> resolvedParams;
    bool isImplicitIt = false;

    if (expr.hasExplicitArrow && expr.lambdaParams.empty()) {
        if (hasExpParams && !expParamTypes.empty()) {
            diagError(m_currentFile, expr.loc, "expected lambda with " + std::to_string(expParamTypes.size()) + " parameter(s), got 0");
        }
    } else if (!expr.hasExplicitArrow && expr.lambdaParams.empty()) {
        if (hasExpParams) {
            if (expParamTypes.size() == 1) {
                isImplicitIt = true;
                resolvedParams.push_back(ResolvedLambdaParam{expr.loc, "it", expParamTypes[0], m_symTypeActive ? expParamSyms[0] : INVALID_SYM_TYPE_ID, false, nullptr});
            } else if (expParamTypes.size() > 1) {
                diagError(m_currentFile, expr.loc, "lambda expects " + std::to_string(expParamTypes.size()) + " parameters; declare them explicitly before '->'");
            }
        }
    } else {
        if (hasExpParams && expr.lambdaParams.size() != expParamTypes.size()) {
            diagError(m_currentFile, expr.loc, "expected lambda with " + std::to_string(expParamTypes.size()) + " parameter(s), got " + std::to_string(expr.lambdaParams.size()));
        }
        for (size_t pi = 0; pi < expr.lambdaParams.size(); ++pi) {
            const auto& lp = expr.lambdaParams[pi];
            TypeId expP = (hasExpParams && pi < expParamTypes.size()) ? expParamTypes[pi] : INVALID_TYPE_ID;
            TypeId pt = INVALID_TYPE_ID;
            const SymTypeId symPt = bindingSymType(lp.hasTypeAnnot ? &lp.typeAnnot : nullptr, pi < expParamSyms.size() ? expParamSyms[pi] : INVALID_SYM_TYPE_ID);
            if (lp.isDestructure) {
                if (lp.hasTypeAnnot) {
                    pt = resolveTypeName(lp.typeAnnot, m_currentFile);
                } else if (m_types.isValid(expP)) {
                    pt = expP;
                } else {
                    diagError(m_currentFile, lp.loc, "cannot infer type for destructured lambda parameter; specify expected function type");
                }
                if (m_types.isValid(expP) && m_types.isValid(pt) && pt != expP) {
                    diagError(m_currentFile, lp.loc, "lambda parameter type mismatch: expected '" + m_types.nameOf(expP) + "', got '" + m_types.nameOf(pt) + "'");
                }
                resolvedParams.push_back(ResolvedLambdaParam{lp.loc, "__destr_" + std::to_string(pi), pt, symPt, true, &lp});
            } else {
                if (lp.hasTypeAnnot) {
                    pt = resolveTypeName(lp.typeAnnot, m_currentFile);
                    if (m_types.isValid(expP) && m_types.isValid(pt) && pt != expP) {
                        diagError(m_currentFile, lp.loc, "lambda parameter '" + lp.name + "' type mismatch: expected '" + m_types.nameOf(expP) + "', got '" + m_types.nameOf(pt) + "'");
                    }
                } else if (m_types.isValid(expP)) {
                    pt = expP;
                } else {
                    diagError(m_currentFile, lp.loc, "cannot infer type for lambda parameter '" + lp.name + "'");
                }
                resolvedParams.push_back(ResolvedLambdaParam{lp.loc, lp.name, pt, symPt, false, &lp});
            }
        }
    }

    auto fn = makeNestedFunction(0u, expr.loc);
    uint32_t lamNum = m_nextLambdaId++;
    fn->name = "__lambda_" + std::to_string(lamNum);
    fn->isExprBody = true;
    fn->isClosureEntry = true;
    fn->isSuspend = isExpSuspend;

    fn->params.push_back(HirParam{0u, expr.loc, "__env", m_types.anyRefType()});
    std::vector<TypeId> resolvedParamTypes;
    resolvedParamTypes.reserve((isRecvFn ? 1u : 0u) + resolvedParams.size());
    uint32_t userParamBaseId = 1u;
    if (isRecvFn) {
        fn->params.push_back(HirParam{1u, expr.loc, "this", recvFnType});
        resolvedParamTypes.push_back(recvFnType);
        userParamBaseId = 2u;
    }
    for (size_t pi = 0; pi < resolvedParams.size(); ++pi) {
        uint32_t pid = static_cast<uint32_t>(userParamBaseId + pi);
        resolvedParamTypes.push_back(resolvedParams[pi].type);
        std::string pName = resolvedParams[pi].name == "_" ? ("__discard_" + std::to_string(pi)) : resolvedParams[pi].name;
        fn->params.push_back(HirParam{pid, resolvedParams[pi].loc, std::move(pName), resolvedParams[pi].type});
    }

    size_t barrierDepth = m_state.scopes.size();
    ActiveLambdaCtx lctx;
    lctx.barrierScopeDepth = barrierDepth;
    lctx.label = effLabel;
    lctx.hasExpectedReturn = hasExpRet;
    lctx.expectedReturnType = expRetType;
    lctx.expectedReturnSymType = expRetSym;
    lctx.isInlineLambda = isInlineLambda;
    lctx.isCrossinline = isCrossinline;
    lctx.outerReturnType = m_state.currentReturnType;
    lctx.outerReturnSym = m_state.currentReturnSym;
    lctx.nextLocalId = static_cast<uint32_t>(userParamBaseId + resolvedParams.size());
    m_state.activeLambdas.push_back(std::move(lctx));
    m_state.captureBarriers.push_back(CaptureBarrier{CaptureBarrierKind::Lambda, barrierDepth, m_state.activeLambdas.size() - 1});

    TypeId savedRet = m_state.currentReturnType;
    const SymTypeId savedRetSym = m_state.currentReturnSym;
    auto savedLoops = std::move(m_state.loops);
    int savedDefer = m_state.deferDepth;
    auto savedDeferBases = std::move(m_state.deferLoopBases);
    bool savedInCtor = m_state.inStructCtorOrInit;
    bool savedMut = m_state.inStructMutating;
    bool savedAccessor = m_state.inAccessor;
    bool savedInGlobalInit = m_state.inGlobalInit;
    bool savedInSuspend = m_state.inSuspend;
    bool savedDeferBoundary = m_state.inDeferBoundary;
    SmartCastEnv savedSmartCasts = std::move(m_state.smartCasts);
    uint32_t savedDeclToken = m_state.declScopeToken;
    auto savedRelations = std::exchange(m_state.bodyRelations, {});
    if (!isInlineLambda) {
        m_state.declScopeToken = m_state.nextDeclScopeToken++;
    }

    m_state.loops.clear();
    m_state.deferDepth = 0;
    m_state.deferLoopBases.clear();
    m_state.inStructCtorOrInit = false;
    m_state.inStructMutating = false;
    m_state.inAccessor = false;
    m_state.inGlobalInit = false;
    m_state.inSuspend = lambdaInSuspend;
    m_state.inDeferBoundary = isInlineLambda ? (savedDefer > 0 || savedDeferBoundary) : false;
    m_state.smartCasts.entries.clear();
    m_state.currentReturnType = hasExpRet ? expRetType : m_types.invalidType();
    m_state.currentReturnSym = expRetSym;

    pushScope();
    if (isRecvFn) {
        LocalBinding thisLb;
        thisLb.id = 1u;
        thisLb.isParam = true;
        thisLb.isVal = true;
        thisLb.type = recvFnType;
        thisLb.symType = m_symTypeActive ? recvFnSym : concreteSym(recvFnType);
        declareLocal("this", thisLb, expr.loc);
        bool recvIsClass = m_types.isValid(recvFnType) && !m_types.isNullable(recvFnType) && m_types.get(recvFnType).kind == TypeKind::Class;
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{recvFnType, m_state.scopes.size() - 1, 1u, true, recvIsClass, false, false, m_types.nameOf(recvFnType), effLabel, true, collectDslMarkersForType(recvFnType), thisLb.symType,
                                                              currentLexicalPath(), thisLb.declCountKey});
    }
    std::vector<std::unique_ptr<HirStmt>> preambleStmts;
    for (size_t pi = 0; pi < resolvedParams.size(); ++pi) {
        const auto& rp = resolvedParams[pi];
        uint32_t pid = static_cast<uint32_t>(userParamBaseId + pi);
        if (!rp.isDestructure) {
            if (rp.name != "_") {
                LocalBinding lb;
                lb.id = pid;
                lb.isParam = true;
                lb.isVal = true;
                lb.type = rp.type;
                lb.symType = rp.symType;
                declareLocal(rp.name, lb, rp.loc);
            } else if (!isImplicitIt) {
                // 通配符参数 '_' 不加入词法作用域
            }
        } else if (rp.astParam != nullptr) {
            const auto& items = rp.astParam->destructureItems;
            TypeId srcType = rp.type;
            auto destrStmt = std::make_unique<HirStmt>();
            destrStmt->kind = HirStmt::Kind::DestructureDecl;
            destrStmt->loc = rp.loc;
            destrStmt->isVal = true;
            auto pRef = std::make_unique<HirExpr>();
            pRef->kind = HirExpr::Kind::ParamRef;
            pRef->loc = rp.loc;
            pRef->symbolId = pid;
            pRef->type = srcType;
            destrStmt->value = std::move(pRef);

            for (size_t di = 0; di < items.size(); ++di) {
                const auto& item = items[di];
                HirDestructureBinding hb;
                hb.loc = item.loc;
                hb.varName = item.name;
                hb.isWildcard = item.isWildcard;
                TypeId annot = item.hasTypeAnnot ? resolveTypeName(item.typeAnnot, m_currentFile) : INVALID_TYPE_ID;
                SymTypeId compSym = INVALID_SYM_TYPE_ID;

                if (m_types.isValid(srcType) && (m_types.get(srcType).kind == TypeKind::Struct || m_types.get(srcType).kind == TypeKind::Class)) {
                    compSym = bindDestructureComponent(srcType, rp.symType, di, item.loc, hb);
                } else if (m_types.isValid(srcType)) {
                    diagError(m_currentFile, rp.loc, "destructuring lambda parameter requires a struct or data class providing 'componentN()' (got '" + m_types.nameOf(srcType) + "')");
                }

                if (m_types.isValid(annot) && m_types.isValid(hb.varType) && !m_types.isSubtype(hb.varType, annot)) {
                    diagError(m_currentFile, item.loc, "destructuring type mismatch: expected '" + m_types.nameOf(annot) + "', got '" + m_types.nameOf(hb.varType) + "'");
                }
                if (!item.isWildcard) {
                    LocalBinding lb;
                    lb.id = allocLocalId();
                    lb.isParam = false;
                    lb.isVal = true;
                    lb.type = m_types.isValid(annot) ? annot : hb.varType;
                    lb.symType = bindingSymType(item.hasTypeAnnot ? &item.typeAnnot : nullptr, compSym);
                    declareLocal(item.name, lb, item.loc);
                    hb.varId = lb.id;
                }
                destrStmt->destructureItems.push_back(std::move(hb));
            }
            preambleStmts.push_back(std::move(destrStmt));
        }
    }

    bool isUnitExpected = (hasExpRet && expRetType == m_types.unitType());
    TypeId bodyExp = isUnitExpected ? m_types.unitType() : (hasExpRet ? expRetType : INVALID_TYPE_ID);
    std::unique_ptr<HirExpr> bodyHir;
    {
        ExpectedSymScope symScope(*this, expRetSym);
        bodyHir = checkBlock(*expr.lambdaBody, bodyExp, isUnitExpected);
    }
    if (!preambleStmts.empty()) {
        bodyHir->stmts.insert(bodyHir->stmts.begin(), std::make_move_iterator(preambleStmts.begin()), std::make_move_iterator(preambleStmts.end()));
    }

    auto& curLam = m_state.activeLambdas.back();
    TypeId finalRet = m_types.unitType();
    SymTypeId finalRetSym = expRetSym;
    if (hasExpRet) {
        finalRet = expRetType;
        if (m_symTypeActive && m_symTypes.containsUnproven(expRetSym) && bodyHir->type == expRetType && curLam.returnValueSyms.empty()) {
            finalRetSym = bodyHir->symType;
        }
        if (!isUnitExpected && !exprAlwaysDiverges(*bodyHir)) {
            if (m_types.isValid(bodyHir->type) && m_types.isValid(finalRet) && !m_types.isSubtype(bodyHir->type, finalRet)) {
                diagError(m_currentFile, expr.lambdaBody->loc, "lambda return type mismatch: expected '" + m_types.nameOf(finalRet) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            } else if (m_types.isValid(finalRet)) {
                checkExprSymRelation(*bodyHir, finalRetSym, finalRet);
            }
            bodyHir = coerceExprToType(std::move(bodyHir), finalRet, expr.lambdaBody->loc, nullptr);
        }
    } else {
        TypeId acc = INVALID_TYPE_ID;
        std::vector<SymTypeId> retSyms = curLam.returnValueSyms;
        for (TypeId rt : curLam.labeledReturnTypes) {
            if (!m_types.isValid(rt)) {
                continue;
            }
            if (!m_types.isValid(acc)) {
                acc = rt;
            } else {
                TypeId common = commonBranchType(acc, rt);
                if (!m_types.isValid(common)) {
                    diagError(m_currentFile, expr.loc, "incompatible return types in lambda: '" + m_types.nameOf(acc) + "' and '" + m_types.nameOf(rt) + "'");
                    break;
                }
                acc = common;
            }
        }
        bool bodyDiv = exprAlwaysDiverges(*bodyHir);
        if (!bodyDiv) {
            TypeId tailT = expr.lambdaBody->tailExpr ? bodyHir->type : m_types.unitType();
            if (m_types.isValid(tailT)) {
                if (!m_types.isValid(acc)) {
                    acc = tailT;
                } else {
                    TypeId common = commonBranchType(acc, tailT);
                    if (!m_types.isValid(common)) {
                        diagError(m_currentFile, expr.lambdaBody->loc, "incompatible return types in lambda: '" + m_types.nameOf(acc) + "' and '" + m_types.nameOf(tailT) + "'");
                    } else {
                        acc = common;
                    }
                }
            }
        }
        if (!m_types.isValid(acc)) {
            acc = bodyDiv ? m_types.nothingType() : m_types.unitType();
        }
        finalRet = acc;
        if (m_symTypeActive) {
            if (!bodyDiv) {
                retSyms.push_back(expr.lambdaBody->tailExpr ? symTypeOf(*bodyHir) : concreteSym(m_types.unitType()));
            }
            finalRetSym = retSyms.empty() ? concreteSym(finalRet) : retSyms[0];
            for (size_t i = 1; i < retSyms.size(); ++i) {
                finalRetSym = commonBranchSymType(finalRetSym, retSyms[i], finalRet);
            }
        }
        if (!bodyDiv && m_types.isValid(finalRet) && finalRet != m_types.unitType() && finalRet != m_types.nothingType()) {
            bodyHir = coerceExprToType(std::move(bodyHir), finalRet, expr.lambdaBody->loc, nullptr);
        }
        for (HirExpr* retExpr : curLam.labeledReturnExprs) {
            if (retExpr != nullptr && retExpr->returnValue && m_types.isValid(finalRet)) {
                if (finalRet == m_types.unitType() && retExpr->returnValue->type != m_types.unitType() && retExpr->returnValue->type != m_types.nothingType()) {
                    diagError(m_currentFile, retExpr->loc, "cannot return non-Unit value from a 'Unit' lambda");
                } else if (finalRet != m_types.unitType() && finalRet != m_types.nothingType()) {
                    retExpr->returnValue = coerceExprToType(std::move(retExpr->returnValue), finalRet, retExpr->loc, nullptr);
                }
            }
        }
        for (HirExpr* propExpr : curLam.propagateExprs) {
            if (propExpr == nullptr) {
                continue;
            }
            if (!m_types.isValid(finalRet) || !m_types.isNullable(finalRet)) {
                diagError(m_currentFile, propExpr->loc, "postfix '?' requires enclosing function to have a nullable return type");
            } else {
                propExpr->castTargetType = finalRet;
            }
        }
    }

    std::vector<ActiveLambdaCapture> captures = std::move(curLam.captures);
    uint32_t lamLocalCount = curLam.nextLocalId;

    if (isRecvFn) {
        m_state.enclosingThisStack.pop_back();
    }
    popScope();
    m_state.captureBarriers.pop_back();
    m_state.activeLambdas.pop_back();

    m_state.currentReturnType = savedRet;
    m_state.currentReturnSym = savedRetSym;
    m_state.loops = std::move(savedLoops);
    m_state.deferDepth = savedDefer;
    m_state.deferLoopBases = std::move(savedDeferBases);
    m_state.inStructCtorOrInit = savedInCtor;
    m_state.inStructMutating = savedMut;
    m_state.inAccessor = savedAccessor;
    m_state.inGlobalInit = savedInGlobalInit;
    m_state.inSuspend = savedInSuspend;
    m_state.inDeferBoundary = savedDeferBoundary;
    m_state.smartCasts = std::move(savedSmartCasts);
    m_state.declScopeToken = savedDeclToken;
    finishBodyProof(*fn);
    m_state.bodyRelations = std::move(savedRelations);

    TypeId envClsId = INVALID_TYPE_ID;
    std::vector<std::unique_ptr<HirExpr>> capInits;
    if (!captures.empty()) {
        std::string envName = "$Env_" + fn->name;
        std::string envMangle = "__Env_" + std::to_string(lamNum);
        envClsId = m_types.reserveClosureEnv(envName, envMangle);
        std::vector<StructFieldInfo> envFields;
        envFields.reserve(captures.size());
        capInits.reserve(captures.size());
        for (const auto& cap : captures) {
            const auto& o = cap.origin;
            fn->captureIdentities.push_back(makeHirCaptureIdentity(o));
            std::string fName = "__cap_" + o.varName + "_" + std::to_string(cap.fieldIndex);
            envFields.push_back(StructFieldInfo{std::move(fName), o.storageType, 0u, 0u, true, false});
            capInits.push_back(buildCapturedStorageReadExpr(o, cap.loc));
        }
        m_types.finalizeClassLayout(envClsId, std::move(envFields));
        m_types.refreshCompositeLayouts();
        fn->params[0].type = envClsId;
        // 闭包捕获表达式属于外层，嵌套函数体有独立的参数编号。
        if (bodyHir) {
            transformHir(
                *bodyHir, [](auto&) {},
                [&]<class N>(N& node) {
                    if constexpr (std::is_same_v<N, HirExpr>) {
                        if (node.kind == HirExpr::Kind::ParamRef && node.symbolId == 0u)
                            node.type = envClsId;
                    }
                    return !std::is_same_v<N, HirFunction>;
                });
        }
    }

    fn->returnType = finalRet;
    fn->localCount = lamLocalCount;
    fn->body = std::move(bodyHir);

    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ClosureCreate;
    out->loc = expr.loc;
    out->type = m_types.isValid(finalRet) ? m_types.internFunction(resolvedParamTypes, finalRet, isRecvFn, isExpSuspend) : m_types.invalidType();
    if (m_symTypeActive) {
        std::vector<SymTypeId> pSyms;
        pSyms.reserve(resolvedParamTypes.size());
        if (isRecvFn) {
            pSyms.push_back(recvFnSym);
        }
        for (const auto& rp : resolvedParams) {
            pSyms.push_back(rp.symType);
        }
        const SymTypeId retSym = m_symTypes.isValid(finalRetSym) ? finalRetSym : m_symTypes.unknown();
        SymTypeId fnSym = m_symTypes.internFunction(isRecvFn, pSyms, retSym, isExpSuspend);
        out->symType = m_symTypes.isValid(fnSym) ? fnSym : m_symTypes.unknown();
        fillClosureLogicalKeysFromSym(*fn, pSyms, retSym, out->symType);
    }
    out->closureFunc = std::move(fn);
    out->closureEnvType = envClsId;
    out->closureCaptureExprs = std::move(capInits);
    if (m_types.isValid(expectedType) && m_types.isNullable(expectedType) && out->type != expectedType && m_types.isSubtype(out->type, expectedType)) {
        out = coerceExprToType(std::move(out), expectedType, expr.loc, nullptr);
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkFuncRefExpr(const AstExpr& expr, TypeId expectedType) {
    auto errOut = [&]() {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    };

    TypeId fnExpected = unwrapFunExpected(expectedType);
    std::vector<TypeId> expParams;
    TypeId expRet = INVALID_TYPE_ID;
    bool hasFnExp = m_types.isValid(fnExpected);
    bool expIsSuspend = false;
    if (hasFnExp) {
        expParams = m_types.get(fnExpected).funcParamTypes;
        expRet = m_types.get(fnExpected).funcReturnType;
        expIsSuspend = m_types.get(fnExpected).isSuspend;
    }

    auto matchesExpSig = [&](const std::vector<TypeId>& userParams, TypeId retType, bool isSuspend = false) -> bool {
        if (!hasFnExp) {
            return true;
        }
        return matchesReference(m_types, userParams, retType, isSuspend, expParams, expRet, expIsSuspend);
    };

    auto variantRefSym = [&](TypeId enumType, uint32_t ordinal, SymTypeId enumSym, const std::vector<TypeId>& fieldTypes) {
        return m_symTypes.isValid(enumSym) ? m_symTypes.internFunction(false, variantArgSymsOf(enumType, ordinal, enumSym, fieldTypes).params, enumSym) : INVALID_SYM_TYPE_ID;
    };

    auto buildAdapter = [&](const std::vector<TypeId>& userParams, const std::vector<std::string>& userParamNames, TypeId retType, TypeId envClsId, std::vector<std::unique_ptr<HirExpr>> envInits, SymTypeId signatureSym,
                            auto&& buildCallNode, std::vector<HirCaptureIdentity> capIds = {}, bool isSuspend = false) -> std::unique_ptr<HirExpr> {
        auto fn = makeNestedFunction(0u, expr.loc);
        uint32_t lamNum = m_nextLambdaId++;
        fn->name = "__fref_" + std::to_string(lamNum);
        fn->isFunctionReference = true;
        fn->isExprBody = true;
        fn->isClosureEntry = true;
        fn->isSuspend = isSuspend;
        fn->returnType = retType;
        fn->captureIdentities = std::move(capIds);
        fn->localCount = static_cast<uint32_t>(1u + userParams.size());
        fn->params.push_back(HirParam{0u, expr.loc, "__env", m_types.isValid(envClsId) ? envClsId : m_types.anyRefType()});
        for (size_t pi = 0; pi < userParams.size(); ++pi) {
            std::string pn = (pi < userParamNames.size() && !userParamNames[pi].empty()) ? userParamNames[pi] : ("p" + std::to_string(pi));
            fn->params.push_back(HirParam{static_cast<uint32_t>(1u + pi), expr.loc, std::move(pn), userParams[pi]});
        }
        fn->body = buildCallNode(m_types.isValid(envClsId) ? envClsId : m_types.anyRefType());

        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::ClosureCreate;
        out->loc = expr.loc;
        out->type = m_types.internFunction(userParams, retType, false, isSuspend);
        out->closureFunc = std::move(fn);
        out->closureEnvType = envClsId;
        out->closureCaptureExprs = std::move(envInits);
        attachFuncRefSym(*out, signatureSym, expectedType);
        if (m_types.isValid(expectedType) && m_types.isNullable(expectedType) && out->type != expectedType && m_types.isSubtype(out->type, expectedType)) {
            out = coerceExprToType(std::move(out), expectedType, expr.loc, nullptr);
        }
        return out;
    };

    if (!expr.hasQualifier) {
        const std::string& name = expr.name;

        if (const auto* lfList = lookupLocalFuncOverloads(name)) {
            std::vector<uint32_t> matches;
            for (uint32_t candId : *lfList) {
                const auto& lf = *m_localFuncs[candId];
                if (!lf.returnTypeKnown) {
                    continue;
                }
                if (matchesExpSig(lf.paramTypes, lf.returnType, m_hirMod->localContracts[candId].isSuspend)) {
                    matches.push_back(candId);
                }
            }
            if (matches.empty()) {
                diagError(m_currentFile, expr.loc, "no matching overload for local function reference '::" + name + "'");
                return errOut();
            }
            if (matches.size() > 1) {
                diagError(m_currentFile, expr.loc, "overload resolution ambiguity for function reference '::" + name + "'");
                return errOut();
            }
            const auto& lf = *m_localFuncs[matches[0]];
            const bool suspend = m_hirMod->localContracts[lf.id].isSuspend;
            TypeId envClsId = INVALID_TYPE_ID;
            std::vector<std::unique_ptr<HirExpr>> capInits;
            std::vector<HirCaptureIdentity> capIds;
            if (!lf.captureOrigins.empty()) {
                uint32_t envNum = m_nextLambdaId++;
                envClsId = m_types.reserveClosureEnv("$Env_fref_" + std::to_string(envNum), "__Env_fref_" + std::to_string(envNum));
                std::vector<StructFieldInfo> envFields;
                for (size_t ci = 0; ci < lf.captureOrigins.size(); ++ci) {
                    const auto& o = lf.captureOrigins[ci];
                    capIds.push_back(makeHirCaptureIdentity(o));
                    envFields.push_back(StructFieldInfo{"__cap_" + o.varName + "_" + std::to_string(ci), o.storageType, 0u, 0u, true, false});
                    capInits.push_back(buildCapturedStorageReadExpr(o, expr.loc));
                }
                m_types.finalizeClassLayout(envClsId, std::move(envFields));
                m_types.refreshCompositeLayouts();
            }
            return buildAdapter(
                lf.paramTypes, lf.paramNames, lf.returnType, envClsId, std::move(capInits), m_symTypeActive ? m_symTypes.internFunction(false, lf.paramSymTypes, lf.returnSymType, suspend) : INVALID_SYM_TYPE_ID,
                [&](TypeId envParamType) {
                    auto call = std::make_unique<HirExpr>();
                    call->kind = HirExpr::Kind::LocalFuncCall;
                    call->loc = expr.loc;
                    call->symbolId = lf.id;
                    call->type = lf.returnType;
                    for (size_t pi = 0; pi < lf.paramTypes.size(); ++pi) {
                        auto pRef = std::make_unique<HirExpr>();
                        pRef->kind = HirExpr::Kind::ParamRef;
                        pRef->loc = expr.loc;
                        pRef->symbolId = static_cast<uint32_t>(1u + pi);
                        pRef->type = lf.paramTypes[pi];
                        call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(pRef)});
                    }
                    for (size_t ci = 0; ci < lf.captureOrigins.size(); ++ci) {
                        auto envRef = std::make_unique<HirExpr>();
                        envRef->kind = HirExpr::Kind::ParamRef;
                        envRef->loc = expr.loc;
                        envRef->symbolId = 0u;
                        envRef->type = envParamType;
                        auto fld = std::make_unique<HirExpr>();
                        fld->kind = HirExpr::Kind::ClassFieldAccess;
                        fld->loc = expr.loc;
                        fld->object = std::move(envRef);
                        fld->fieldIndex = static_cast<uint32_t>(ci);
                        fld->type = lf.captureOrigins[ci].storageType;
                        call->closureCaptureExprs.push_back(std::move(fld));
                    }
                    return call;
                },
                std::move(capIds), suspend);
        }

        if (!m_state.enclosingThisStack.empty()) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                const auto& meta = m_structs[tctx.structType];
                auto mit = meta.methodOverloads.find(name);
                if (mit == meta.methodOverloads.end()) {
                    if (meta.genericMethods.count(name)) {
                        if (isReceiverBlockedByDslMarker(ti - 1)) {
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                        }
                        auto selfRecv = buildThisRefExpr(tctx, expr.loc);
                        if (auto gmr = resolveGenericMethodRefExpr(expr, tctx.structType, &selfRecv, meta, name, false, expParams, expRet, hasFnExp, expectedType)) {
                            return gmr;
                        }
                    }
                    continue;
                }
                std::vector<uint32_t> matches;
                for (uint32_t mid : mit->second) {
                    if (!m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr) {
                        checkFunction(mid, *m_hirMod);
                    }
                    const auto sig = logicalMethod(meta, mid);
                    std::vector<TypeId> up(sig.paramTypes.begin() + 1, sig.paramTypes.end());
                    if (matchesExpSig(up, sig.returnType, sig.isSuspend)) {
                        matches.push_back(mid);
                    }
                }
                if (matches.empty()) {
                    diagError(m_currentFile, expr.loc, "no matching overload for method reference '::" + name + "'");
                    return errOut();
                }
                if (matches.size() > 1) {
                    diagError(m_currentFile, expr.loc, "overload resolution ambiguity for method reference '::" + name + "'");
                    return errOut();
                }
                const auto sig = logicalMethod(meta, matches[0]);
                checkMemberOrCtorVisibility(meta, sig, "method '" + name + "' on type '" + tctx.typeLabel + "'", expr.loc);
                if (sig.isMutating) {
                    diagError(m_currentFile, expr.loc, "cannot create function reference to 'mutating fun " + name + "'");
                    return errOut();
                }
                uint32_t envNum = m_nextLambdaId++;
                TypeId envClsId = m_types.reserveClosureEnv("$Env_fref_" + std::to_string(envNum), "__Env_fref_" + std::to_string(envNum));
                m_types.finalizeClassLayout(envClsId, {StructFieldInfo{"__recv", tctx.structType, 0u, 0u, true, false}});
                m_types.refreshCompositeLayouts();
                std::vector<std::unique_ptr<HirExpr>> envInits;
                envInits.push_back(buildThisRefExpr(tctx, expr.loc));
                std::vector<HirCaptureIdentity> capIds = {makeHirCaptureIdentity(makeThisCaptureOrigin(tctx))};
                std::vector<TypeId> up(sig.paramTypes.begin() + 1, sig.paramTypes.end());
                std::vector<std::string> upn(sig.paramNames.begin() + 1, sig.paramNames.end());
                return buildAdapter(
                    up, upn, sig.returnType, envClsId, std::move(envInits), funcRefSymType(sig.id, tctx.symType, 1u, up, sig.returnType),
                    [&](TypeId envParamType) {
                        auto envRef = std::make_unique<HirExpr>();
                        envRef->kind = HirExpr::Kind::ParamRef;
                        envRef->loc = expr.loc;
                        envRef->symbolId = 0u;
                        envRef->type = envParamType;
                        auto recvGet = std::make_unique<HirExpr>();
                        recvGet->kind = HirExpr::Kind::ClassFieldAccess;
                        recvGet->loc = expr.loc;
                        recvGet->object = std::move(envRef);
                        recvGet->fieldIndex = 0u;
                        recvGet->type = tctx.structType;

                        auto call = std::make_unique<HirExpr>();
                        call->kind = HirExpr::Kind::MethodCall;
                        call->loc = expr.loc;
                        call->symbolId = sig.id;
                        call->type = m_funcSigs[sig.id].returnType;
                        call->object = std::move(recvGet);
                        for (size_t pi = 0; pi < up.size(); ++pi) {
                            auto pRef = std::make_unique<HirExpr>();
                            pRef->kind = HirExpr::Kind::ParamRef;
                            pRef->loc = expr.loc;
                            pRef->symbolId = static_cast<uint32_t>(1u + pi);
                            pRef->type = up[pi];
                            call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(1u + pi), std::move(pRef)});
                        }
                        return wrapUncheckedRefCastIfNeeded(std::move(call), sig.returnType);
                    },
                    std::move(capIds), sig.isSuspend);
            }
        }

        if (name == "NativeHandle" || name == "std.NativeHandle") {
            diagError(m_currentFile, expr.loc, "type 'NativeHandle' has no accessible constructor");
            return errOut();
        }
        if (name == "print" || name == "println" || name == "InlineArray" || name == "inlineArrayOf" || name == "Array" || name == "arrayOf" || name == "emptyArray" || name == "Char") {
            diagError(m_currentFile, expr.loc, "cannot create function reference to built-in '" + name + "'");
            return errOut();
        }
        // 1. 构造器引用 ::Type（支持非泛型 class/struct、泛型 class/struct 与自动 Boxed）
        {
            TypeId ctorTid = lookupNamedType(name, m_currentFile);
            const auto* gtmpl = lookupGenericTypeTemplate(name, m_currentFile);
            if (ctorTid == INVALID_TYPE_ID && gtmpl != nullptr && isStdFfiNativeCallbackType(*gtmpl) && (currentFileScope() == nullptr || currentFileScope()->moduleName != "std")) {
                diagError(m_currentFile, expr.loc, "type 'NativeCallback' has no accessible constructor");
                return errOut();
            }
            if (ctorTid == INVALID_TYPE_ID && gtmpl != nullptr && gtmpl->astDecl != nullptr && hasFnExp) {
                const auto& decl = *gtmpl->astDecl;
                if (decl.kind == AstTypeDeclKind::Class || decl.kind == AstTypeDeclKind::Struct) {
                    std::vector<TypeId> inferred;
                    AstTypeName selfRet;
                    selfRet.name = gtmpl->name;
                    for (const auto& tp : decl.typeParams) {
                        AstTypeName argTn;
                        argTn.name = tp.name;
                        selfRet.typeArgs.push_back(std::move(argTn));
                    }
                    if (tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, decl.primaryParams, expParams, &selfRet, expRet, {}, inferred)) {
                        ctorTid = instantiateGenericType(name, inferred, expr.loc, m_currentFile);
                    }
                }
            } else if (ctorTid == INVALID_TYPE_ID && name == "Boxed" && hasFnExp && expParams.size() == 1 && !m_types.isReference(expParams[0])) {
                ctorTid = ensureBoxedClass(expParams[0], expr.loc);
            }
            if (ctorTid != INVALID_TYPE_ID && (m_types.get(ctorTid).kind == TypeKind::Class || m_types.get(ctorTid).kind == TypeKind::Struct)) {
                const auto& meta = m_structs[ctorTid];
                checkTypePrivateDepLeak(ctorTid, expr.loc, m_currentFile);
                checkPublicInlineAccess(meta.visibility, meta.isPublishedApi, m_types.nameOf(ctorTid), expr.loc);
                if (!meta.isSingleton && (meta.primaryCtorFuncId != INVALID_LIR_ID || !meta.secondaryCtorFuncIds.empty())) {
                    std::vector<uint32_t> ctorIds;
                    if (meta.primaryCtorFuncId != INVALID_LIR_ID) {
                        ctorIds.push_back(meta.primaryCtorFuncId);
                    }
                    for (uint32_t sid : meta.secondaryCtorFuncIds) {
                        ctorIds.push_back(sid);
                    }
                    std::vector<uint32_t> matches;
                    for (uint32_t cid : ctorIds) {
                        const auto& csig = m_funcSigs[cid];
                        std::vector<TypeId> lps = csig.paramTypes;
                        if (auto lpit = meta.logicalMethodParamTypes.find(cid); lpit != meta.logicalMethodParamTypes.end()) {
                            lps = lpit->second;
                        }
                        if (matchesExpSig(lps, ctorTid)) {
                            matches.push_back(cid);
                        }
                    }
                    if (matches.size() == 1) {
                        uint32_t cid = matches[0];
                        const auto& csig = m_funcSigs[cid];
                        checkMemberOrCtorVisibility(meta, csig, "constructor of '" + name + "'", expr.loc);
                        std::vector<TypeId> lps = csig.paramTypes;
                        if (auto lpit = meta.logicalMethodParamTypes.find(cid); lpit != meta.logicalMethodParamTypes.end()) {
                            lps = lpit->second;
                        }
                        return buildAdapter(lps, csig.paramNames, ctorTid, INVALID_TYPE_ID, {}, funcRefSymType(cid, INVALID_SYM_TYPE_ID, 0u, lps, ctorTid), [&](TypeId) {
                            auto call = std::make_unique<HirExpr>();
                            call->kind = HirExpr::Kind::Call;
                            call->loc = expr.loc;
                            call->symbolId = cid;
                            call->type = ctorTid;
                            for (size_t pi = 0; pi < lps.size(); ++pi) {
                                auto pRef = std::make_unique<HirExpr>();
                                pRef->kind = HirExpr::Kind::ParamRef;
                                pRef->loc = expr.loc;
                                pRef->symbolId = static_cast<uint32_t>(1u + pi);
                                pRef->type = lps[pi];
                                call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), coerceExprToType(std::move(pRef), csig.paramTypes[pi], expr.loc, nullptr)});
                            }
                            return call;
                        });
                    }
                }
            }
        }
        // 2. 期望返回类型为带负载 enum 时的省略枚举名变体引用 ::Variant
        if (hasFnExp && m_types.isValid(expRet) && m_types.get(m_types.unwrapNullable(expRet)).kind == TypeKind::Enum) {
            TypeId enumTid = m_types.unwrapNullable(expRet);
            const auto& emeta = m_structs[enumTid];
            if (auto vit = emeta.enumVariantByName.find(name); vit != emeta.enumVariantByName.end()) {
                uint32_t vIdx = vit->second;
                const auto& vm = emeta.enumVariants[vIdx];
                if (vm.hasPayload) {
                    std::vector<TypeId> lfts = vm.fieldTypes;
                    if (auto lfit = emeta.logicalEnumVariantFieldTypes.find(vIdx); lfit != emeta.logicalEnumVariantFieldTypes.end()) {
                        lfts = lfit->second;
                    }
                    if (matchesExpSig(lfts, enumTid)) {
                        return buildAdapter(lfts, vm.fieldNames, enumTid, INVALID_TYPE_ID, {}, variantRefSym(enumTid, vIdx, namedTypeSym(enumTid), lfts), [&](TypeId) {
                            auto ec = std::make_unique<HirExpr>();
                            ec->kind = HirExpr::Kind::EnumConstruct;
                            ec->loc = expr.loc;
                            ec->type = enumTid;
                            ec->enumVariantIndex = vIdx;
                            for (size_t pi = 0; pi < lfts.size(); ++pi) {
                                auto pRef = std::make_unique<HirExpr>();
                                pRef->kind = HirExpr::Kind::ParamRef;
                                pRef->loc = expr.loc;
                                pRef->symbolId = static_cast<uint32_t>(1u + pi);
                                pRef->type = lfts[pi];
                                ec->enumPayloadArgs.push_back(coerceExprToType(std::move(pRef), vm.fieldTypes[pi], expr.loc, nullptr));
                            }
                            return ec;
                        });
                    }
                }
            }
        }
        auto visibleCands = visibleFunctions(name, currentFileScope());
        if (m_collectTemplate)
            for (auto id : visibleCands)
                if (auto* d = m_funcSigs[id].astDecl)
                    m_templateFacts[&expr].candidates.push_back(d);
        if (visibleCands.empty()) {
            if (auto gfr = resolveGenericTopLevelFuncRefExpr(expr, name, expParams, expRet, hasFnExp, expectedType)) {
                return gfr;
            }
            diagError(m_currentFile, expr.loc, "unresolved function reference '::" + name + "'");
            return errOut();
        }
        std::vector<uint32_t> matches;
        for (uint32_t candId : visibleCands) {
            if (!m_funcSigs[candId].returnTypeKnown) {
                if (m_funcSigs[candId].checking) {
                    diagError(m_currentFile, expr.loc, "recursive function reference '::" + name + "' requires explicit return type");
                    continue;
                }
                checkFunction(candId, *m_hirMod);
            }
            const auto& sig = m_funcSigs[candId];
            if (matchesExpSig(sig.paramTypes, sig.returnType, sig.isSuspend)) {
                matches.push_back(candId);
            }
        }
        if (matches.empty()) {
            if (auto gfr = resolveGenericTopLevelFuncRefExpr(expr, name, expParams, expRet, hasFnExp, expectedType)) {
                return gfr;
            }
            diagError(m_currentFile, expr.loc, "no matching overload for function reference '::" + name + "'");
            return errOut();
        }
        if (matches.size() > 1) {
            diagError(m_currentFile, expr.loc, "overload resolution ambiguity for function reference '::" + name + "'");
            return errOut();
        }
        const auto& sig = m_funcSigs[matches[0]];
        checkPrivateDepLeak(sig.ownerModule, sig.name, expr.loc, m_currentFile);
        if (!sig.isBuiltin && !sig.isPrelude) {
            checkPublicInlineAccess(sig.visibility, sig.isPublishedApi, sig.name, expr.loc);
        }
        if (sig.isDep && sig.isInline)
            prepareCallee(sig.id);
        if (sig.isExternal) {
            for (ExternalParamMode m : sig.externalParamModes) {
                if (m == ExternalParamMode::MutPtr || m == ExternalParamMode::MutPtrArray || m == ExternalParamMode::MutPtrSlice) {
                    diagError(m_currentFile, expr.loc, "cannot create function reference to @External function '" + name + "' with @MutablePointer parameter");
                    return errOut();
                }
            }
        }
        return buildAdapter(
            sig.paramTypes, sig.paramNames, sig.returnType, INVALID_TYPE_ID, {}, funcRefSymType(sig.id, INVALID_SYM_TYPE_ID, 0u, sig.paramTypes, sig.returnType),
            [&](TypeId) {
                auto call = std::make_unique<HirExpr>();
                call->kind = HirExpr::Kind::Call;
                call->loc = expr.loc;
                call->symbolId = sig.id;
                call->type = sig.returnType;
                for (size_t pi = 0; pi < sig.paramTypes.size(); ++pi) {
                    auto pRef = std::make_unique<HirExpr>();
                    pRef->kind = HirExpr::Kind::ParamRef;
                    pRef->loc = expr.loc;
                    pRef->symbolId = static_cast<uint32_t>(1u + pi);
                    pRef->type = sig.paramTypes[pi];
                    call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(pRef)});
                }
                return call;
            },
            {}, sig.isSuspend);
    }

    const std::string& mName = expr.name;
    std::string qualPath;
    const AstExpr* curPath = expr.object.get();
    while (curPath != nullptr) {
        if (curPath->kind == AstExpr::Kind::Ident) {
            qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
            break;
        }
        if (curPath->kind == AstExpr::Kind::MemberAccess) {
            qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
            curPath = curPath->object.get();
        } else {
            qualPath.clear();
            break;
        }
    }
    TypeId qualTypeId = INVALID_TYPE_ID;
    if (!qualPath.empty()) {
        size_t dotPos = qualPath.find('.');
        std::string rootName = (dotPos == std::string::npos) ? qualPath : qualPath.substr(0, dotPos);
        bool shadowed = (lookupLocal(rootName) != nullptr || lookupGlobal(rootName) != nullptr);
        if (!shadowed) {
            const auto* gtmpl = lookupGenericTypeTemplate(qualPath, m_currentFile);
            if (!expr.funcRefTypeArgs.empty() && gtmpl != nullptr) {
                std::vector<TypeId> rArgs;
                for (const auto& ta : expr.funcRefTypeArgs) {
                    rArgs.push_back(resolveTypeName(ta, m_currentFile));
                }
                qualTypeId = instantiateGenericType(qualPath, rArgs, expr.loc, m_currentFile);
            } else {
                qualTypeId = lookupNamedType(qualPath, m_currentFile);
                if (qualTypeId == INVALID_TYPE_ID && gtmpl != nullptr && gtmpl->astDecl != nullptr && hasFnExp) {
                    const auto& gdecl = *gtmpl->astDecl;
                    if (gdecl.kind == AstTypeDeclKind::Enum) {
                        for (const auto& ev : gdecl.enumVariants) {
                            if (ev.name == mName) {
                                std::vector<TypeId> inferred;
                                AstTypeName selfRet;
                                selfRet.name = gtmpl->name;
                                for (const auto& tp : gdecl.typeParams) {
                                    AstTypeName argTn;
                                    argTn.name = tp.name;
                                    selfRet.typeArgs.push_back(std::move(argTn));
                                }
                                if (tryInferGenericArgs(gdecl.typeParams, nullptr, INVALID_TYPE_ID, ev.params, expParams, &selfRet, expRet, {}, inferred)) {
                                    qualTypeId = instantiateGenericType(qualPath, inferred, expr.loc, m_currentFile);
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    if (qualTypeId != INVALID_TYPE_ID) {
        SymTypeId qualSym = namedTypeSym(qualTypeId);
        if (m_symTypeActive && !expr.funcRefTypeArgs.empty()) {
            AstTypeName qualName;
            qualName.name = qualPath;
            qualName.typeArgs = expr.funcRefTypeArgs;
            qualSym = resolveSymTypeName(qualName, m_currentFile);
        }
        if (m_types.get(qualTypeId).kind == TypeKind::Enum && m_structs[qualTypeId].enumVariantByName.find(mName) != m_structs[qualTypeId].enumVariantByName.end()) {
            const auto& emeta = m_structs[qualTypeId];
            uint32_t vIdx = emeta.enumVariantByName.at(mName);
            const auto& vm = emeta.enumVariants[vIdx];
            if (!vm.hasPayload) {
                diagError(m_currentFile, expr.loc, "enum variant '" + qualPath + "::" + mName + "' has no payload and cannot be used as a constructor reference");
                return errOut();
            }
            std::vector<TypeId> lfts = vm.fieldTypes;
            if (auto lfit = emeta.logicalEnumVariantFieldTypes.find(vIdx); lfit != emeta.logicalEnumVariantFieldTypes.end()) {
                lfts = lfit->second;
            }
            if (!matchesExpSig(lfts, qualTypeId)) {
                diagError(m_currentFile, expr.loc, "enum variant reference '" + qualPath + "::" + mName + "' does not match expected function type");
                return errOut();
            }
            return buildAdapter(lfts, vm.fieldNames, qualTypeId, INVALID_TYPE_ID, {}, variantRefSym(qualTypeId, vIdx, qualSym, lfts), [&](TypeId) {
                auto ec = std::make_unique<HirExpr>();
                ec->kind = HirExpr::Kind::EnumConstruct;
                ec->loc = expr.loc;
                ec->type = qualTypeId;
                ec->enumVariantIndex = vIdx;
                for (size_t pi = 0; pi < lfts.size(); ++pi) {
                    auto pRef = std::make_unique<HirExpr>();
                    pRef->kind = HirExpr::Kind::ParamRef;
                    pRef->loc = expr.loc;
                    pRef->symbolId = static_cast<uint32_t>(1u + pi);
                    pRef->type = lfts[pi];
                    ec->enumPayloadArgs.push_back(coerceExprToType(std::move(pRef), vm.fieldTypes[pi], expr.loc, nullptr));
                }
                return ec;
            });
        }
        if (lookupNamedType(qualPath + "." + mName) != INVALID_TYPE_ID) {
            diagError(m_currentFile, expr.loc, "constructor reference '" + qualPath + "::" + mName + "' is not supported in M2 (reserved for M4)");
            return errOut();
        }
        if (m_types.get(qualTypeId).kind == TypeKind::Interface) {
            std::vector<const InterfaceMethodSig*> cands;
            for (const auto& ms : m_interfaces[qualTypeId].abstractMethods) {
                if (ms.name == mName) {
                    cands.push_back(&ms);
                }
            }
            for (TypeId sup : m_interfaces[qualTypeId].allSupers) {
                for (const auto& ms : m_interfaces[sup].abstractMethods) {
                    if (ms.name == mName) {
                        cands.push_back(&ms);
                    }
                }
            }
            std::vector<const InterfaceMethodSig*> matches;
            for (const auto* cand : cands) {
                std::vector<TypeId> up = {qualTypeId};
                up.insert(up.end(), cand->paramTypes.begin(), cand->paramTypes.end());
                if (matchesExpSig(up, cand->returnType, cand->isSuspend)) {
                    matches.push_back(cand);
                }
            }
            if (matches.empty()) {
                diagError(m_currentFile, expr.loc, "unresolved interface method reference '" + qualPath + "::" + mName + "'");
                return errOut();
            }
            if (matches.size() > 1) {
                diagError(m_currentFile, expr.loc, "overload resolution ambiguity for '" + qualPath + "::" + mName + "'");
                return errOut();
            }
            const auto* ms = matches[0];
            std::vector<TypeId> up = {qualTypeId};
            up.insert(up.end(), ms->paramTypes.begin(), ms->paramTypes.end());
            std::vector<std::string> upn = {"self"};
            upn.insert(upn.end(), ms->paramNames.begin(), ms->paramNames.end());
            return buildAdapter(
                up, upn, ms->returnType, INVALID_TYPE_ID, {}, slotRefSymType(*ms, qualSym, true),
                [&](TypeId) {
                    auto recvRef = std::make_unique<HirExpr>();
                    recvRef->kind = HirExpr::Kind::ParamRef;
                    recvRef->loc = expr.loc;
                    recvRef->symbolId = 1u;
                    recvRef->type = qualTypeId;
                    auto call = std::make_unique<HirExpr>();
                    call->kind = HirExpr::Kind::VirtualCall;
                    call->loc = expr.loc;
                    call->type = ms->returnType;
                    call->vcallIfaceHash = m_types.get(ms->declaringInterface).typeHash;
                    call->vcallSlotIdx = ms->slotIdx;
                    call->object = std::move(recvRef);
                    for (size_t pi = 0; pi < ms->paramTypes.size(); ++pi) {
                        auto pRef = std::make_unique<HirExpr>();
                        pRef->kind = HirExpr::Kind::ParamRef;
                        pRef->loc = expr.loc;
                        pRef->symbolId = static_cast<uint32_t>(2u + pi);
                        pRef->type = ms->paramTypes[pi];
                        call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(pRef)});
                    }
                    return call;
                },
                {}, ms->isSuspend);
        }

        const auto& meta = m_structs[qualTypeId];
        auto mit = meta.methodOverloads.find(mName);
        if (mit == meta.methodOverloads.end()) {
            if (auto gmr = resolveGenericMethodRefExpr(expr, qualTypeId, nullptr, meta, mName, true, expParams, expRet, hasFnExp, expectedType)) {
                return gmr;
            }
            diagError(m_currentFile, expr.loc, "unresolved method reference '" + qualPath + "::" + mName + "'");
            return errOut();
        }
        if (meta.ownerModule == "std" && m_types.get(m_types.canonicalOf(qualTypeId)).genericBaseName == "ArrayList" && (mName == "asSlice" || mName == "asMutableSlice" || mName == "slice" || mName == "mutableSlice")) {
            const auto& rti = m_types.get(qualTypeId);
            if (!rti.genericDisplayArgs.empty()) {
                std::string zreason;
                if (!isZeroInitializableType(rti.genericDisplayArgs[0], m_currentFile, &zreason)) {
                    diagError(m_currentFile, expr.loc, "ArrayList." + mName + "() requires zero-initializable element type, got '" + m_types.nameOf(rti.genericDisplayArgs[0]) + "' (" + zreason + ")");
                    return errOut();
                }
            }
        }
        bool isSingle = meta.isSingleton;
        std::vector<uint32_t> matches;
        for (uint32_t mid : mit->second) {
            if (!m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr) {
                checkFunction(mid, *m_hirMod);
            }
            const auto sig = logicalMethod(meta, mid);
            std::vector<TypeId> up;
            if (!isSingle) {
                up.push_back(qualTypeId);
            }
            up.insert(up.end(), sig.paramTypes.begin() + 1, sig.paramTypes.end());
            if (matchesExpSig(up, sig.returnType, sig.isSuspend)) {
                matches.push_back(mid);
            }
        }
        if (matches.empty()) {
            diagError(m_currentFile, expr.loc, "no matching overload for method reference '" + qualPath + "::" + mName + "'");
            return errOut();
        }
        if (matches.size() > 1) {
            diagError(m_currentFile, expr.loc, "overload resolution ambiguity for '" + qualPath + "::" + mName + "'");
            return errOut();
        }
        const auto sig = logicalMethod(meta, matches[0]);
        checkMemberOrCtorVisibility(meta, sig, "method '" + mName + "' on type '" + qualPath + "'", expr.loc);
        if (sig.isMutating) {
            diagError(m_currentFile, expr.loc, "cannot create function reference to 'mutating fun " + mName + "'");
            return errOut();
        }
        std::vector<TypeId> up;
        std::vector<std::string> upn;
        if (!isSingle) {
            up.push_back(qualTypeId);
            upn.push_back("self");
        }
        up.insert(up.end(), sig.paramTypes.begin() + 1, sig.paramTypes.end());
        upn.insert(upn.end(), sig.paramNames.begin() + 1, sig.paramNames.end());
        SymTypeId signatureSym = funcRefSymType(sig.id, qualSym, 1u, std::vector<TypeId>(up.begin() + (isSingle ? 0 : 1), up.end()), sig.returnType);
        if (!isSingle && m_symTypes.isValid(signatureSym)) {
            const SymTypeNode boundNode = m_symTypes.get(signatureSym);
            std::vector<SymTypeId> openParams = {qualSym};
            openParams.insert(openParams.end(), boundNode.args.begin(), boundNode.args.end());
            signatureSym = m_symTypes.internFunction(false, openParams, boundNode.ret, sig.isSuspend);
        }
        return buildAdapter(
            up, upn, sig.returnType, INVALID_TYPE_ID, {}, signatureSym,
            [&](TypeId) {
                std::unique_ptr<HirExpr> recvExpr;
                if (isSingle) {
                    auto sing = std::make_unique<HirExpr>();
                    sing->kind = HirExpr::Kind::GetSingleton;
                    sing->loc = expr.loc;
                    sing->symbolId = meta.singletonId;
                    sing->type = qualTypeId;
                    recvExpr = std::move(sing);
                } else {
                    auto rRef = std::make_unique<HirExpr>();
                    rRef->kind = HirExpr::Kind::ParamRef;
                    rRef->loc = expr.loc;
                    rRef->symbolId = 1u;
                    rRef->type = qualTypeId;
                    recvExpr = std::move(rRef);
                }
                auto call = std::make_unique<HirExpr>();
                call->kind = HirExpr::Kind::MethodCall;
                call->loc = expr.loc;
                call->symbolId = sig.id;
                call->type = m_funcSigs[sig.id].returnType;
                call->object = std::move(recvExpr);
                size_t argBaseParamIdx = isSingle ? 1u : 2u;
                for (size_t pi = 1; pi < sig.paramTypes.size(); ++pi) {
                    auto pRef = std::make_unique<HirExpr>();
                    pRef->kind = HirExpr::Kind::ParamRef;
                    pRef->loc = expr.loc;
                    pRef->symbolId = static_cast<uint32_t>(argBaseParamIdx + (pi - 1));
                    pRef->type = sig.paramTypes[pi];
                    call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(pRef)});
                }
                return wrapUncheckedRefCastIfNeeded(std::move(call), sig.returnType);
            },
            {}, sig.isSuspend);
    }

    auto recvHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
    TypeId recvType = recvHir->type;
    if (!m_types.isValid(recvType)) {
        return errOut();
    }
    const SymTypeId recvSym = m_symTypeActive ? symTypeOf(*recvHir) : INVALID_SYM_TYPE_ID;
    if (m_types.isNullable(recvType)) {
        diagError(m_currentFile, expr.loc, "cannot create bound function reference on nullable receiver '" + m_types.nameOf(recvType) + "'");
        return errOut();
    }
    TypeKind rk = m_types.get(recvType).kind;
    if (rk == TypeKind::Interface) {
        std::vector<const InterfaceMethodSig*> cands;
        for (const auto& ms : m_interfaces[recvType].abstractMethods) {
            if (ms.name == mName) {
                cands.push_back(&ms);
            }
        }
        for (TypeId sup : m_interfaces[recvType].allSupers) {
            for (const auto& ms : m_interfaces[sup].abstractMethods) {
                if (ms.name == mName) {
                    cands.push_back(&ms);
                }
            }
        }
        std::vector<const InterfaceMethodSig*> matches;
        for (const auto* ms : cands) {
            if (matchesExpSig(ms->paramTypes, ms->returnType, ms->isSuspend)) {
                matches.push_back(ms);
            }
        }
        if (matches.empty()) {
            diagError(m_currentFile, expr.loc, "unresolved interface method reference '" + mName + "' on '" + m_types.nameOf(recvType) + "'");
            return errOut();
        }
        if (matches.size() > 1) {
            diagError(m_currentFile, expr.loc, "overload resolution ambiguity for '" + mName + "'");
            return errOut();
        }
        const auto* ms = matches[0];
        uint32_t envNum = m_nextLambdaId++;
        TypeId envClsId = m_types.reserveClosureEnv("$Env_fref_" + std::to_string(envNum), "__Env_fref_" + std::to_string(envNum));
        m_types.finalizeClassLayout(envClsId, {StructFieldInfo{"__recv", recvType, 0u, 0u, true, false}});
        m_types.refreshCompositeLayouts();
        std::vector<CaptureOrigin> recvOrigins;
        collectExprCaptureOrigins(recvHir.get(), recvOrigins);
        std::vector<HirCaptureIdentity> capIds;
        capIds.reserve(recvOrigins.size());
        for (const auto& o : recvOrigins) {
            capIds.push_back(makeHirCaptureIdentity(o));
        }
        std::vector<std::unique_ptr<HirExpr>> envInits;
        envInits.push_back(std::move(recvHir));
        return buildAdapter(
            ms->paramTypes, ms->paramNames, ms->returnType, envClsId, std::move(envInits), slotRefSymType(*ms, recvSym, false),
            [&](TypeId envParamType) {
                auto envRef = std::make_unique<HirExpr>();
                envRef->kind = HirExpr::Kind::ParamRef;
                envRef->loc = expr.loc;
                envRef->symbolId = 0u;
                envRef->type = envParamType;
                auto recvGet = std::make_unique<HirExpr>();
                recvGet->kind = HirExpr::Kind::ClassFieldAccess;
                recvGet->loc = expr.loc;
                recvGet->object = std::move(envRef);
                recvGet->fieldIndex = 0u;
                recvGet->type = recvType;
                auto call = std::make_unique<HirExpr>();
                call->kind = HirExpr::Kind::VirtualCall;
                call->loc = expr.loc;
                call->type = ms->returnType;
                call->vcallIfaceHash = m_types.get(ms->declaringInterface).typeHash;
                call->vcallSlotIdx = ms->slotIdx;
                call->object = std::move(recvGet);
                for (size_t pi = 0; pi < ms->paramTypes.size(); ++pi) {
                    auto pRef = std::make_unique<HirExpr>();
                    pRef->kind = HirExpr::Kind::ParamRef;
                    pRef->loc = expr.loc;
                    pRef->symbolId = static_cast<uint32_t>(1u + pi);
                    pRef->type = ms->paramTypes[pi];
                    call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(pRef)});
                }
                return call;
            },
            std::move(capIds), ms->isSuspend);
    }
    if (rk == TypeKind::Struct || rk == TypeKind::Class || rk == TypeKind::Enum) {
        const auto& meta = m_structs[recvType];
        auto mit = meta.methodOverloads.find(mName);
        if (mit != meta.methodOverloads.end()) {
            if (meta.ownerModule == "std" && m_types.get(m_types.canonicalOf(recvType)).genericBaseName == "ArrayList" && (mName == "asSlice" || mName == "asMutableSlice" || mName == "slice" || mName == "mutableSlice")) {
                const auto& rti = m_types.get(recvType);
                if (!rti.genericDisplayArgs.empty()) {
                    std::string zreason;
                    if (!isZeroInitializableType(rti.genericDisplayArgs[0], m_currentFile, &zreason)) {
                        diagError(m_currentFile, expr.loc, "ArrayList." + mName + "() requires zero-initializable element type, got '" + m_types.nameOf(rti.genericDisplayArgs[0]) + "' (" + zreason + ")");
                        return errOut();
                    }
                }
            }
            std::vector<uint32_t> matches;
            for (uint32_t mid : mit->second) {
                if (!m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr) {
                    checkFunction(mid, *m_hirMod);
                }
                const auto sig = logicalMethod(meta, mid);
                std::vector<TypeId> up(sig.paramTypes.begin() + 1, sig.paramTypes.end());
                if (matchesExpSig(up, sig.returnType, sig.isSuspend)) {
                    matches.push_back(mid);
                }
            }
            if (matches.empty()) {
                diagError(m_currentFile, expr.loc, "no matching overload for bound method reference '" + mName + "'");
                return errOut();
            }
            if (matches.size() > 1) {
                diagError(m_currentFile, expr.loc, "overload resolution ambiguity for '" + mName + "'");
                return errOut();
            }
            const auto sig = logicalMethod(meta, matches[0]);
            checkMemberOrCtorVisibility(meta, sig, "method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'", expr.loc);
            if (sig.isMutating) {
                diagError(m_currentFile, expr.loc, "cannot create function reference to 'mutating fun " + mName + "'");
                return errOut();
            }
            uint32_t envNum = m_nextLambdaId++;
            TypeId envClsId = m_types.reserveClosureEnv("$Env_fref_" + std::to_string(envNum), "__Env_fref_" + std::to_string(envNum));
            m_types.finalizeClassLayout(envClsId, {StructFieldInfo{"__recv", recvType, 0u, 0u, true, false}});
            m_types.refreshCompositeLayouts();
            std::vector<CaptureOrigin> recvOrigins;
            collectExprCaptureOrigins(recvHir.get(), recvOrigins);
            std::vector<HirCaptureIdentity> capIds;
            capIds.reserve(recvOrigins.size());
            for (const auto& o : recvOrigins) {
                capIds.push_back(makeHirCaptureIdentity(o));
            }
            std::vector<std::unique_ptr<HirExpr>> envInits;
            envInits.push_back(std::move(recvHir));
            std::vector<TypeId> up(sig.paramTypes.begin() + 1, sig.paramTypes.end());
            std::vector<std::string> upn(sig.paramNames.begin() + 1, sig.paramNames.end());
            return buildAdapter(
                up, upn, sig.returnType, envClsId, std::move(envInits), funcRefSymType(sig.id, recvSym, 1u, up, sig.returnType),
                [&](TypeId envParamType) {
                    auto envRef = std::make_unique<HirExpr>();
                    envRef->kind = HirExpr::Kind::ParamRef;
                    envRef->loc = expr.loc;
                    envRef->symbolId = 0u;
                    envRef->type = envParamType;
                    auto recvGet = std::make_unique<HirExpr>();
                    recvGet->kind = HirExpr::Kind::ClassFieldAccess;
                    recvGet->loc = expr.loc;
                    recvGet->object = std::move(envRef);
                    recvGet->fieldIndex = 0u;
                    recvGet->type = recvType;
                    auto call = std::make_unique<HirExpr>();
                    call->kind = HirExpr::Kind::MethodCall;
                    call->loc = expr.loc;
                    call->symbolId = sig.id;
                    call->type = m_funcSigs[sig.id].returnType;
                    call->object = std::move(recvGet);
                    for (size_t pi = 0; pi < up.size(); ++pi) {
                        auto pRef = std::make_unique<HirExpr>();
                        pRef->kind = HirExpr::Kind::ParamRef;
                        pRef->loc = expr.loc;
                        pRef->symbolId = static_cast<uint32_t>(1u + pi);
                        pRef->type = up[pi];
                        call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(1u + pi), std::move(pRef)});
                    }
                    return wrapUncheckedRefCastIfNeeded(std::move(call), sig.returnType);
                },
                std::move(capIds), sig.isSuspend);
        }
        if (meta.genericMethods.count(mName)) {
            if (auto gmr = resolveGenericMethodRefExpr(expr, recvType, &recvHir, meta, mName, false, expParams, expRet, hasFnExp, expectedType)) {
                return gmr;
            }
        }
    }

    diagError(m_currentFile, expr.loc, "unresolved function reference '::" + mName + "' on type '" + m_types.nameOf(recvType) + "'");
    return errOut();
}

std::unique_ptr<HirExpr> TypeChecker::checkClosureCall(const AstExpr& expr, std::unique_ptr<HirExpr> calleeHir, const std::vector<AstCallArgView>& args) {
    const auto& fnInfo = m_types.get(calleeHir->type);
    const auto pTypes = fnInfo.funcParamTypes;
    TypeId retType = fnInfo.funcReturnType;

    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ClosureCall;
    out->loc = expr.loc;
    out->type = retType;
    const SymTypeNode fnNode = m_symTypes.get(m_symTypeActive ? m_symTypes.unwrapNullable(symTypeOf(*calleeHir)) : INVALID_SYM_TYPE_ID);
    const bool fnKnown = fnNode.kind == SymTypeKind::Function && fnNode.args.size() == pTypes.size();
    if (m_symTypeActive) {
        out->symType = fnKnown ? fnNode.ret : (fnNode.kind == SymTypeKind::InstDependent ? m_symTypes.instDependent() : m_symTypes.unknown());
    }
    out->object = std::move(calleeHir);

    if (args.size() != pTypes.size()) {
        diagError(m_currentFile, expr.loc, "closure call expects " + std::to_string(pTypes.size()) + " argument(s), got " + std::to_string(args.size()));
        return out;
    }
    for (size_t i = 0; i < args.size(); ++i) {
        if (!args[i].name.empty()) {
            diagError(m_currentFile, args[i].loc, "named arguments are not allowed for function type invocation");
        }
        TypeId expectedP = pTypes[i];
        ExpectedSymScope symScope(*this, fnKnown ? fnNode.args[i] : INVALID_SYM_TYPE_ID);
        std::unique_ptr<HirExpr> valHir;
        TypeId expBase = m_types.isValid(expectedP) ? m_types.unwrapNullable(expectedP) : INVALID_TYPE_ID;
        if ((args[i].value->kind == AstExpr::Kind::Lambda || args[i].value->kind == AstExpr::Kind::FuncRef) && m_types.isValid(expBase) && m_types.get(expBase).kind == TypeKind::Interface && m_interfaces[expBase].isFunInterface) {
            valHir = wrapSamLambdaOrFuncRef(expBase, *args[i].value, args[i].loc, args[i].implicitLabel, m_symTypes.unwrapNullable(expectedSymOf(expectedP)));
            valHir = coerceExprToType(std::move(valHir), expectedP, args[i].loc, nullptr);
        } else if (args[i].value->kind == AstExpr::Kind::Lambda && !args[i].implicitLabel.empty()) {
            valHir = checkLambdaExpr(*args[i].value, expectedP, args[i].implicitLabel);
        } else {
            valHir = checkExpr(*args[i].value, expectedP, false, fnKnown ? fnNode.args[i] : INVALID_SYM_TYPE_ID);
        }
        if (m_types.isValid(expectedP) && m_types.isValid(valHir->type) && !m_types.isSubtype(valHir->type, expectedP)) {
            diagError(m_currentFile, args[i].loc, "argument type mismatch: expected '" + m_types.nameOf(expectedP) + "', got '" + m_types.nameOf(valHir->type) + "'");
        } else if (m_types.isValid(expectedP)) {
            checkExprSymRelation(*valHir, fnKnown ? fnNode.args[i] : m_symTypes.unknown(), expectedP);
        }
        valHir = coerceExprToType(std::move(valHir), expectedP, args[i].loc, nullptr);
        out->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(i), std::move(valHir)});
    }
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
        if (name == "Array") {
            return checkArrayCtor(expr, expectedType);
        }
        if (name == "arrayOf") {
            return checkArrayOf(expr, expectedType);
        }
        if (name == "emptyArray") {
            return checkEmptyArrayCall(expr, expectedType);
        }
        if (name == "zeroed") {
            return checkZeroedCall(expr, expectedType);
        }
        if (name == "rawArrayAlloc") {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::RawArrayAlloc;
            out->loc = expr.loc;
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            if (!isStdOrigin) {
                diagError(m_currentFile, expr.loc, "'rawArrayAlloc' is an internal primitive only accessible inside module 'std'");
                out->type = m_types.invalidType();
                return out;
            }
            if (expr.trailingLambda != nullptr) {
                diagError(m_currentFile, expr.trailingLambda->loc, "'rawArrayAlloc' does not accept a trailing lambda");
            }
            TypeId elemType = m_types.invalidType();
            if (expr.callTypeArgs.size() == 1) {
                elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
            } else if (expr.callTypeArgs.empty() && m_types.isValid(expectedType) && m_types.get(expectedType).kind == TypeKind::RawArray) {
                elemType = m_types.get(expectedType).elemType;
            } else {
                diagError(m_currentFile, expr.loc, "'rawArrayAlloc<T>(length)' requires 1 element type argument");
                out->type = m_types.invalidType();
                return out;
            }
            if (!m_types.isValid(elemType) || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
                diagError(m_currentFile, expr.loc, "invalid element type for 'rawArrayAlloc'");
                out->type = m_types.invalidType();
                return out;
            }
            if (expr.callArgs.size() != 1 || !expr.callArgs[0].name.empty()) {
                diagError(m_currentFile, expr.loc, "'rawArrayAlloc<T>(length)' expects 1 Int argument");
                out->type = m_types.invalidType();
                return out;
            }
            out->operand = checkExpr(*expr.callArgs[0].value, m_types.intType(), false);
            if (m_types.isValid(out->operand->type) && out->operand->type != m_types.intType() && out->operand->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'rawArrayAlloc' length must have type 'Int', got '" + m_types.nameOf(out->operand->type) + "'");
            }
            out->type = m_types.internRawArray(elemType);
            return out;
        }
        if (name == "rawArrayCopy") {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::RawArrayCopy;
            out->loc = expr.loc;
            out->type = m_types.unitType();
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            if (!isStdOrigin) {
                diagError(m_currentFile, expr.loc, "'rawArrayCopy' is an internal primitive only accessible inside module 'std'");
                out->type = m_types.invalidType();
                return out;
            }
            if (expr.callArgs.size() != 5 || expr.trailingLambda != nullptr) {
                diagError(m_currentFile, expr.loc, "'rawArrayCopy(dst, dstOff, src, srcOff, count)' expects 5 arguments");
                return out;
            }
            auto dstHir = checkExpr(*expr.callArgs[0].value, INVALID_TYPE_ID, false);
            auto dstOffHir = checkExpr(*expr.callArgs[1].value, m_types.intType(), false);
            auto srcHir = checkExpr(*expr.callArgs[2].value, INVALID_TYPE_ID, false);
            auto srcOffHir = checkExpr(*expr.callArgs[3].value, m_types.intType(), false);
            auto countHir = checkExpr(*expr.callArgs[4].value, m_types.intType(), false);
            if (m_types.isValid(dstHir->type) && m_types.get(dstHir->type).kind != TypeKind::RawArray) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'rawArrayCopy' dst must be a RawArray");
            }
            if (m_types.isValid(srcHir->type) && m_types.get(srcHir->type).kind != TypeKind::RawArray) {
                diagError(m_currentFile, expr.callArgs[2].loc, "'rawArrayCopy' src must be a RawArray");
            }
            if (m_types.isValid(dstHir->type) && m_types.isValid(srcHir->type) && dstHir->type != srcHir->type) {
                diagError(m_currentFile, expr.loc, "'rawArrayCopy' dst and src must have the same RawArray element type");
            }
            if (m_types.isValid(dstOffHir->type) && dstOffHir->type != m_types.intType()) {
                diagError(m_currentFile, expr.callArgs[1].loc, "'rawArrayCopy' dstOff must have type 'Int'");
            }
            if (m_types.isValid(srcOffHir->type) && srcOffHir->type != m_types.intType()) {
                diagError(m_currentFile, expr.callArgs[3].loc, "'rawArrayCopy' srcOff must have type 'Int'");
            }
            if (m_types.isValid(countHir->type) && countHir->type != m_types.intType()) {
                diagError(m_currentFile, expr.callArgs[4].loc, "'rawArrayCopy' count must have type 'Int'");
            }
            out->callArgs.push_back(HirCallArgInit{0u, std::move(dstHir)});
            out->callArgs.push_back(HirCallArgInit{1u, std::move(dstOffHir)});
            out->callArgs.push_back(HirCallArgInit{2u, std::move(srcHir)});
            out->callArgs.push_back(HirCallArgInit{3u, std::move(srcOffHir)});
            out->callArgs.push_back(HirCallArgInit{4u, std::move(countHir)});
            return out;
        }
        if (name == "rawArrayClear") {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::RawArrayClear;
            out->loc = expr.loc;
            out->type = m_types.unitType();
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            if (!isStdOrigin) {
                diagError(m_currentFile, expr.loc, "'rawArrayClear' is an internal primitive only accessible inside module 'std'");
                out->type = m_types.invalidType();
                return out;
            }
            if (!expr.callTypeArgs.empty() || expr.callArgs.size() != 3 || expr.trailingLambda != nullptr) {
                diagError(m_currentFile, expr.loc, "'rawArrayClear(arr, off, count)' expects 3 arguments");
                return out;
            }
            for (const auto& ca : expr.callArgs) {
                if (!ca.name.empty()) {
                    diagError(m_currentFile, ca.loc, "'rawArrayClear' does not support named arguments");
                }
            }
            auto arrHir = checkExpr(*expr.callArgs[0].value, INVALID_TYPE_ID, false);
            auto offHir = checkExpr(*expr.callArgs[1].value, m_types.intType(), false);
            auto countHir = checkExpr(*expr.callArgs[2].value, m_types.intType(), false);
            if (m_types.isValid(arrHir->type) && m_types.get(arrHir->type).kind != TypeKind::RawArray) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'rawArrayClear' arr must be a RawArray");
            }
            if (m_types.isValid(offHir->type) && offHir->type != m_types.intType()) {
                diagError(m_currentFile, expr.callArgs[1].loc, "'rawArrayClear' off must have type 'Int'");
            }
            if (m_types.isValid(countHir->type) && countHir->type != m_types.intType()) {
                diagError(m_currentFile, expr.callArgs[2].loc, "'rawArrayClear' count must have type 'Int'");
            }
            out->callArgs.push_back(HirCallArgInit{0u, std::move(arrHir)});
            out->callArgs.push_back(HirCallArgInit{1u, std::move(offHir)});
            out->callArgs.push_back(HirCallArgInit{2u, std::move(countHir)});
            return out;
        }
        if (name == "rawAllocArray") {
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::RawArrayAlloc;
            out->loc = expr.loc;
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            if (!isStdOrigin) {
                diagError(m_currentFile, expr.loc, "'rawAllocArray' is an internal primitive only accessible inside module 'std'");
                out->type = m_types.invalidType();
                return out;
            }
            if (expr.callTypeArgs.size() != 1u || expr.callArgs.size() != 1u || expr.trailingLambda != nullptr) {
                diagError(m_currentFile, expr.loc, "'rawAllocArray<T>(size)' expects 1 type arg and 1 Int argument");
                out->type = m_types.invalidType();
                return out;
            }
            TypeId elemType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
            out->operand = checkExpr(*expr.callArgs[0].value, m_types.intType(), false);
            if (m_types.isValid(out->operand->type) && out->operand->type != m_types.intType() && out->operand->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'rawAllocArray' size must have type 'Int'");
            }
            TypeId arrTid = m_types.isValid(elemType) ? instantiateGenericType("Array", {elemType}, expr.loc, m_currentFile) : m_types.invalidType();
            if (!m_types.isValid(arrTid)) {
                out->type = m_types.invalidType();
                return out;
            }
            return buildArrayAllocHir(arrTid, std::move(out->operand), expr.loc);
        }
        if (name == "rawAsRawArray") {
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            if (!isStdOrigin) {
                auto err = std::make_unique<HirExpr>();
                err->kind = HirExpr::Kind::UnitLit;
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                diagError(m_currentFile, expr.loc, "'rawAsRawArray' is an internal primitive only accessible inside module 'std'");
                return err;
            }
            if (!expr.callTypeArgs.empty() || expr.callArgs.size() != 1u || expr.trailingLambda != nullptr) {
                auto err = std::make_unique<HirExpr>();
                err->kind = HirExpr::Kind::UnitLit;
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                diagError(m_currentFile, expr.loc, "'rawAsRawArray(arr)' expects 1 Array argument");
                return err;
            }
            auto arrHir = checkExpr(*expr.callArgs[0].value, INVALID_TYPE_ID, false);
            TypeId at = arrHir->type;
            if (!m_types.isValid(at) || m_types.get(at).kind != TypeKind::Class || !m_types.get(at).isBuiltinArray) {
                diagError(m_currentFile, expr.callArgs[0].loc, "'rawAsRawArray' requires an 'Array<T>' argument");
                arrHir->type = m_types.invalidType();
                return arrHir;
            }
            TypeId rawTid = m_types.internRawArray(m_types.get(at).elemType);
            auto cast = std::make_unique<HirExpr>();
            cast->kind = HirExpr::Kind::UncheckedRefCast;
            cast->loc = expr.loc;
            cast->type = rawTid;
            cast->operand = std::move(arrHir);
            return cast;
        }
        if (name == "rawNativeCallbackAlloc") {
            const FileScope* rawFs = fileScopeByPath(m_currentFile);
            bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
            auto errOut = [&]() {
                auto err = std::make_unique<HirExpr>();
                err->kind = HirExpr::Kind::UnitLit;
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            };
            if (!isStdOrigin) {
                diagError(m_currentFile, expr.loc, "'rawNativeCallbackAlloc' is an internal primitive only accessible inside module 'std'");
                return errOut();
            }
            if (expr.callTypeArgs.size() != 1u || expr.callArgs.size() != 2u || expr.trailingLambda != nullptr || expr.callArgs[1].value == nullptr || expr.callArgs[1].value->kind != AstExpr::Kind::BoolLit) {
                diagError(m_currentFile, expr.loc, "'rawNativeCallbackAlloc<F>(fn, tryMode)' expects 1 type arg and (fn, BoolLit) arguments");
                return errOut();
            }
            bool tryMode = expr.callArgs[1].value->boolValue;
            TypeId fnType = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
            if (!m_types.isValid(fnType)) {
                return errOut();
            }
            auto fnHir = checkExpr(*expr.callArgs[0].value, fnType, false);
            bool isSymbolicTrial = (m_proof && m_parameters.contains(fnType)) || (m_analyzingDemands && classifySymbolicType(fnType).mentionedCallerParamMask != 0ULL);
            if (!isSymbolicTrial && !checkNativeCallbackFuncType(fnType, "std.ffi.nativeCallback", expr.loc, m_currentFile)) {
                return errOut();
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::CallbackAlloc;
            out->loc = expr.loc;
            out->castTargetType = fnType;
            out->boolValue = tryMode;
            out->operand = coerceExprToType(std::move(fnHir), fnType, expr.callArgs[0].loc, nullptr);
            out->type = tryMode ? m_types.internNullable(m_types.anyRefType()) : m_types.anyRefType();
            return out;
        }
        if (name == "Char") {
            if (expr.trailingLambda != nullptr) {
                diagError(m_currentFile, expr.trailingLambda->loc, "'Char' does not accept a trailing lambda");
            }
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

        auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), name);

        // 局部函数调用
        if (const auto* lfList = lookupLocalFuncOverloads(name)) {
            uint32_t matchedLfId = INVALID_LIR_ID;
            for (uint32_t candId : *lfList) {
                const auto& cand = *m_localFuncs[candId];
                if (argViews.size() <= cand.paramTypes.size()) {
                    bool ok = true;
                    std::vector<bool> assigned(cand.paramTypes.size(), false);
                    for (size_t ai = 0; ai < argViews.size(); ++ai) {
                        const auto& ca = argViews[ai];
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
            if (m_symTypeActive) {
                out->symType = lf.returnTypeKnown && m_symTypes.isValid(lf.returnSymType) ? lf.returnSymType : m_symTypes.unknown();
            }
            out->callArgs = checkAndOrderCallArgs(argViews, lf.paramTypes, lf.paramNames, lf.paramDefaults, 0u, nullptr, nullptr, CallArgSyms{lf.paramSymTypes, {}, true});
            for (const auto& origin : lf.captureOrigins) {
                out->closureCaptureExprs.push_back(buildCapturedStorageReadExpr(origin, expr.loc));
            }
            return out;
        }

        // 局部变量 / 参数为函数类型时直接调用 fn(...)
        {
            size_t locScopeIdx = 0;
            if (const LocalBinding* lb = lookupLocal(name, &locScopeIdx)) {
                TypeId lt = lb->type;
                if (m_types.isValid(lt)) {
                    TypeId base = m_types.unwrapNullable(lt);
                    if (m_types.get(base).kind == TypeKind::Function) {
                        auto calleeHir = buildLocalValueReadExpr(name, *lb, locScopeIdx, expr.callee->loc);
                        if (m_types.isNullable(calleeHir->type)) {
                            diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function '" + name + "'; use '" + name + "?.invoke(...)'");
                            auto err = std::make_unique<HirExpr>();
                            err->loc = expr.loc;
                            err->type = m_types.invalidType();
                            return err;
                        }
                        return checkClosureCall(expr, std::move(calleeHir), argViews);
                    }
                    if (!m_types.isNullable(lt)) {
                        auto sit = m_structs.find(lt);
                        bool hasInvoke = (sit != m_structs.end() && sit->second.methodOverloads.find("invoke") != sit->second.methodOverloads.end());
                        if (!hasInvoke && m_types.get(lt).kind == TypeKind::Interface) {
                            const auto& im = m_interfaces[lt];
                            for (const auto& sl : im.slots) {
                                if (sl.kind == InterfaceSlotSpec::Kind::Method && sl.name == "invoke") {
                                    hasInvoke = true;
                                    break;
                                }
                            }
                        }
                        if (hasInvoke) {
                            auto calleeHir = buildLocalValueReadExpr(name, *lb, locScopeIdx, expr.callee->loc);
                            return checkCallOnMemberExpr(expr, std::move(calleeHir), "invoke", expr.callee.get(), expectedType);
                        }
                    }
                }
            }
        }

        // struct / class / object / companion / interface 方法隐式 this 调用（及函数类型属性调用）
        if (!m_state.enclosingThisStack.empty()) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                if (m_types.get(tctx.structType).kind == TypeKind::Interface) {
                    const auto& im = m_interfaces[tctx.structType];
                    std::vector<const InterfaceMethodSig*> cands;
                    for (const auto& ms : im.abstractMethods) {
                        if (ms.name == name) {
                            cands.push_back(&ms);
                        }
                    }
                    for (TypeId sup : im.allSupers) {
                        for (const auto& ms : m_interfaces[sup].abstractMethods) {
                            if (ms.name == name) {
                                cands.push_back(&ms);
                            }
                        }
                    }
                    if (!cands.empty()) {
                        if (isReceiverBlockedByDslMarker(ti - 1)) {
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                        }
                        const InterfaceMethodSig* matched = matchInterfaceMethodOverload(cands, argViews, expr.loc, name);
                        if (matched == nullptr) {
                            auto err = std::make_unique<HirExpr>();
                            err->loc = expr.loc;
                            err->type = m_types.invalidType();
                            return err;
                        }
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::VirtualCall;
                        out->loc = expr.loc;
                        out->type = matched->returnType;
                        out->vcallIfaceHash = m_types.get(matched->declaringInterface).typeHash;
                        out->vcallSlotIdx = matched->slotIdx;
                        out->object = buildThisRefExpr(tctx, expr.loc);
                        std::vector<TypeId> fullPT = {matched->declaringInterface};
                        fullPT.insert(fullPT.end(), matched->paramTypes.begin(), matched->paramTypes.end());
                        std::vector<std::string> fullPN = {"this"};
                        fullPN.insert(fullPN.end(), matched->paramNames.begin(), matched->paramNames.end());
                        std::vector<const AstExpr*> fullPD = {nullptr};
                        fullPD.insert(fullPD.end(), matched->paramDefaults.begin(), matched->paramDefaults.end());
                        out->callArgs = checkAndOrderCallArgs(argViews, fullPT, fullPN, fullPD, 1u, nullptr, nullptr, slotArgSymsOf(*matched, tctx.symType));
                        for (auto& ca : out->callArgs) {
                            ca.paramIndex -= 1u;
                        }
                        return out;
                    }
                    continue;
                }
                auto sit = m_structs.find(tctx.structType);
                if (sit == m_structs.end()) {
                    continue;
                }
                const auto& meta = sit->second;
                auto mit = meta.methodOverloads.find(name);
                if (expr.callTypeArgs.empty() && mit != meta.methodOverloads.end()) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    uint32_t matchedId = INVALID_LIR_ID;
                    std::vector<uint32_t> evalMap;
                    if (matchOverload(mit->second, argViews, nullptr, matchedId, evalMap, expr.loc, name, &meta) == 0) {
                        bool isMutMethod = m_funcSigs[matchedId].isMutating;
                        bool crossed = hasCrossedBarrierForScope(tctx.scopeIdx);
                        if (!tctx.isClass && (tctx.isMutating || tctx.isCtorOrInit) && crossed) {
                            diagError(m_currentFile, expr.loc, "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration");
                        }
                        if (isMutMethod && !tctx.isClass && ((!tctx.isMutating && !tctx.isCtorOrInit) || crossed)) {
                            diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + name + "' from non-mutating method or captured closure");
                        }
                        if (!m_funcChecked[matchedId] && m_funcSigs[matchedId].astDecl != nullptr) {
                            checkFunction(matchedId, *m_hirMod);
                        }
                        const auto checkedSig = logicalMethod(meta, matchedId);
                        checkMemberOrCtorVisibility(meta, checkedSig, "method '" + name + "' on type '" + m_types.nameOf(tctx.structType) + "'", expr.loc);
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::MethodCall;
                        out->loc = expr.loc;
                        out->symbolId = matchedId;
                        out->isMutatingCall = checkedSig.isMutating;
                        out->type = m_funcSigs[matchedId].returnType;
                        out->object = buildThisRefExpr(tctx, expr.loc);
                        if (checkedSig.isMutating) {
                            out->mutatingLValue.rootKind = (!tctx.isParam) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
                            out->mutatingLValue.rootId = (!tctx.isParam) ? tctx.localId : 0u;
                            out->mutatingLValue.rootType = tctx.structType;
                        }
                        out->callArgs = checkAndOrderCallArgs(argViews, checkedSig.paramTypes, checkedSig.paramNames, checkedSig.paramDefaults, 1u, nullptr, &checkedSig, callArgSymsOf(checkedSig, tctx.symType, checkedSig.paramTypes));
                        return wrapUncheckedRefCastIfNeeded(std::move(out), checkedSig.returnType);
                    }
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                if (meta.genericMethods.count(name)) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    auto selfRecv = buildThisRefExpr(tctx, expr.loc);
                    if (auto gmCall = tryResolveGenericMethodCall(expr, tctx.structType, selfRecv, name, argViews, nullptr, expectedType, &tctx)) {
                        return gmCall;
                    }
                }
                const TypeId propType = meta.propertyType(name);
                if (m_types.isValid(propType) && m_types.get(m_types.unwrapNullable(propType)).kind == TypeKind::Function) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    auto propRead = checkMemberAccessOnExpr(expr.loc, name, buildThisRefExpr(tctx, expr.loc));
                    if (m_types.isNullable(propRead->type)) {
                        diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function property '" + name + "'; use '" + name + "?.invoke(...)'");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    return checkClosureCall(expr, std::move(propRead), argViews);
                }
            }
            // 在 enclosingThisStack 的隐式接收者上查找扩展函数（由内向外）
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                ExtFuncMatch em = resolveExtensionCall(tctx.structType, name, argViews, expr.loc);
                if (em.found) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    // 实参检查可能登记新函数或扩容 enclosingThisStack，此处须持有拷贝
                    const FuncSig sig = m_funcSigs[em.funcId];
                    const EnclosingThisCtx dispatchTctx = em.isMemberExt ? m_state.enclosingThisStack[em.dispatchThisIdx] : EnclosingThisCtx{};
                    const SymTypeId dispatchSym = em.isMemberExt ? dispatchTctx.symType : INVALID_SYM_TYPE_ID;
                    checkPublicInlineAccess(sig.visibility, sig.isPublishedApi, sig.name, expr.loc);
                    if (!em.isMemberExt && sig.isMutating) {
                        bool crossed = hasCrossedBarrierForScope(tctx.scopeIdx);
                        if (!tctx.isClass && (tctx.isMutating || tctx.isCtorOrInit) && crossed) {
                            diagError(m_currentFile, expr.loc, "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration");
                        }
                        if (!tctx.isClass && ((!tctx.isMutating && !tctx.isCtorOrInit) || crossed)) {
                            diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + name + "' from non-mutating method or captured closure");
                        }
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::MethodCall;
                        out->loc = expr.loc;
                        out->symbolId = em.funcId;
                        out->isMutatingCall = true;
                        out->object = buildThisRefExpr(tctx, expr.loc);
                        out->mutatingLValue.rootKind = (!tctx.isParam) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
                        out->mutatingLValue.rootId = (!tctx.isParam) ? tctx.localId : 0u;
                        out->mutatingLValue.rootType = tctx.structType;
                        out->type = sig.returnType;
                        out->callArgs = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, 1u, nullptr, &sig, callArgSymsOf(sig, dispatchSym, sig.paramTypes));
                        return out;
                    }
                    size_t prefixN = em.isMemberExt ? 2u : 1u;
                    auto ordered = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, prefixN, nullptr, &sig, callArgSymsOf(sig, dispatchSym, sig.paramTypes));
                    auto out = std::make_unique<HirExpr>();
                    out->kind = HirExpr::Kind::Call;
                    out->loc = expr.loc;
                    out->symbolId = em.funcId;
                    out->type = sig.returnType;
                    if (em.isMemberExt) {
                        out->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(dispatchTctx, expr.loc)});
                        out->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(buildThisRefExpr(tctx, expr.loc), sig.paramTypes[1], expr.loc, nullptr)});
                    } else {
                        out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(buildThisRefExpr(tctx, expr.loc), sig.paramTypes[0], expr.loc, nullptr)});
                    }
                    for (auto& a : ordered) {
                        out->callArgs.push_back(std::move(a));
                    }
                    return out;
                }
            }
            if (auto backSit = m_structs.find(m_state.enclosingThisStack.back().structType); backSit != m_structs.end()) {
                const auto& meta = backSit->second;
                if (m_types.isValid(meta.companionTypeId)) {
                    const auto& cmeta = m_structs[meta.companionTypeId];
                    auto cmit = cmeta.methodOverloads.find(name);
                    if (cmit != cmeta.methodOverloads.end()) {
                        uint32_t matchedId = INVALID_LIR_ID;
                        std::vector<uint32_t> evalMap;
                        if (matchOverload(cmit->second, argViews, nullptr, matchedId, evalMap, expr.loc, name, &cmeta) == 0) {
                            const auto& sig = m_funcSigs[matchedId];
                            if (!m_funcChecked[matchedId] && sig.astDecl != nullptr) {
                                checkFunction(matchedId, *m_hirMod);
                            }
                            const auto checkedSig = logicalMethod(cmeta, matchedId);
                            checkPublicInlineAccess(checkedSig.visibility, checkedSig.isPublishedApi, checkedSig.name, expr.loc);
                            auto out = std::make_unique<HirExpr>();
                            out->kind = HirExpr::Kind::MethodCall;
                            out->loc = expr.loc;
                            out->symbolId = matchedId;
                            out->type = m_funcSigs[matchedId].returnType;
                            auto sing = std::make_unique<HirExpr>();
                            sing->kind = HirExpr::Kind::GetSingleton;
                            sing->loc = expr.loc;
                            sing->symbolId = cmeta.singletonId;
                            sing->type = meta.companionTypeId;
                            out->object = std::move(sing);
                            out->callArgs =
                                checkAndOrderCallArgs(argViews, checkedSig.paramTypes, checkedSig.paramNames, checkedSig.paramDefaults, 1u, nullptr, &checkedSig, callArgSymsOf(checkedSig, INVALID_SYM_TYPE_ID, checkedSig.paramTypes));
                            return wrapUncheckedRefCastIfNeeded(std::move(out), checkedSig.returnType);
                        }
                    }
                }
            }
        }

        // struct / class / enum 构造函数与 fun interface SAM 构造调用
        {
            TypeId builtinCand = m_types.lookupBuiltin(name);
            if (builtinCand == INVALID_TYPE_ID && name.size() > 4u && name.compare(0, 4, "std.") == 0) {
                builtinCand = m_types.lookupBuiltin(name.substr(4));
            }
            if (builtinCand == INVALID_TYPE_ID) {
                if (const FileScope* curFs = currentFileScope(); curFs != nullptr) {
                    auto exIt = curFs->exactImports.find(name);
                    if (exIt != curFs->exactImports.end() && exIt->second.first == "std") {
                        builtinCand = m_types.lookupBuiltin(exIt->second.second);
                    }
                }
            }
            if (builtinCand == m_types.nativeHandleType()) {
                diagError(m_currentFile, expr.loc, "type 'NativeHandle' has no accessible constructor");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
        }
        TypeId ctorTypeId = lookupNamedType(name);
        if (ctorTypeId != INVALID_TYPE_ID) {
            if (m_types.get(ctorTypeId).kind == TypeKind::Interface) {
                if (m_interfaces[ctorTypeId].isFunInterface) {
                    if (argViews.size() != 1 || !argViews[0].name.empty()) {
                        diagError(m_currentFile, expr.loc, "SAM constructor '" + name + "' expects exactly 1 positional lambda or function reference argument");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    if (argViews[0].value->kind != AstExpr::Kind::Lambda && argViews[0].value->kind != AstExpr::Kind::FuncRef) {
                        diagError(m_currentFile, argViews[0].loc, "SAM constructor '" + name + "' accepts only a lambda literal or function reference");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    return wrapSamLambdaOrFuncRef(ctorTypeId, *argViews[0].value, expr.loc, name, m_symTypeActive ? concreteSym(ctorTypeId) : INVALID_SYM_TYPE_ID);
                }
                diagError(m_currentFile, expr.loc, "interface '" + name + "' cannot be instantiated directly");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            if (m_types.get(ctorTypeId).kind == TypeKind::Enum) {
                diagError(m_currentFile, expr.loc, "enum '" + name + "' cannot be instantiated directly");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            const auto& meta = m_structs[ctorTypeId];
            if (meta.isSingleton) {
                diagError(m_currentFile, expr.loc, "singleton object '" + name + "' cannot be instantiated");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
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
            out->type = ctorTypeId;
            if (matchOverload(ctorCands, argViews, nullptr, matchedId, evalMap, expr.loc, name) == 0) {
                const auto& sig = m_funcSigs[matchedId];
                checkMemberOrCtorVisibility(meta, sig, "constructor of '" + name + "'", expr.loc);
                out->symbolId = matchedId;
                std::vector<TypeId> userPT(sig.paramTypes.begin(), sig.paramTypes.begin() + static_cast<ptrdiff_t>(sig.paramTypes.size() - sig.captureTailCount));
                std::vector<std::string> userPN(sig.paramNames.begin(), sig.paramNames.begin() + static_cast<ptrdiff_t>(sig.paramNames.size() - sig.captureTailCount));
                std::vector<const AstExpr*> userPD(sig.paramDefaults.begin(), sig.paramDefaults.begin() + static_cast<ptrdiff_t>(sig.paramDefaults.size() - sig.captureTailCount));
                out->callArgs = checkAndOrderCallArgs(argViews, userPT, userPN, userPD, 0u, nullptr, &sig, callArgSymsOf(sig, INVALID_SYM_TYPE_ID, userPT));
                bool isActiveLocal = false;
                for (const auto& alt : m_state.activeLocalTypes) {
                    if (alt.typeId == ctorTypeId) {
                        isActiveLocal = true;
                        break;
                    }
                }
                if (!isActiveLocal && !meta.captureOrigins.empty()) {
                    for (const auto& origin : meta.captureOrigins) {
                        out->closureCaptureExprs.push_back(buildCapturedStorageReadExpr(origin, expr.loc));
                    }
                } else if (isActiveLocal && !m_state.enclosingThisStack.empty()) {
                    out->object = buildThisRefExpr(m_state.enclosingThisStack.back(), expr.loc);
                }
            }
            return out;
        }

        // 期望类型为 enum 时，省略枚举名的变体构造 Ok(42) / Err("...") 优先于其他同名符号（LANG.md 4.7）
        if (m_types.isValid(expectedType)) {
            TypeId expEnumTid = m_types.unwrapNullable(expectedType);
            if (m_types.get(expEnumTid).kind == TypeKind::Enum) {
                auto sit = m_structs.find(expEnumTid);
                if (sit != m_structs.end()) {
                    auto vit = sit->second.enumVariantByName.find(name);
                    if (vit != sit->second.enumVariantByName.end()) {
                        uint32_t vIdx = vit->second;
                        const auto& vm = sit->second.enumVariants[vIdx];
                        std::vector<TypeId> lfts = vm.fieldTypes;
                        if (auto lfit = sit->second.logicalEnumVariantFieldTypes.find(vIdx); lfit != sit->second.logicalEnumVariantFieldTypes.end()) {
                            lfts = lfit->second;
                        }
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::EnumConstruct;
                        out->loc = expr.loc;
                        out->type = expEnumTid;
                        out->symType = m_symTypes.unwrapNullable(expectedSymOf(expectedType));
                        out->enumVariantIndex = vIdx;
                        if (!vm.hasPayload) {
                            diagError(m_currentFile, expr.loc, "enum variant '" + name + "' takes no payload arguments and should be referenced without '()'");
                        } else {
                            std::vector<const AstExpr*> defs(vm.fieldTypes.size(), nullptr);
                            std::vector<HirCallArgInit> ordered = checkAndOrderCallArgs(argViews, lfts, vm.fieldNames, defs, 0u, nullptr, nullptr, variantArgSymsOf(expEnumTid, vIdx, out->symType, lfts));
                            if (argViews.size() != vm.fieldTypes.size()) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + name + "' expects " + std::to_string(vm.fieldTypes.size()) + " argument(s), got " + std::to_string(argViews.size()));
                            }
                            out->enumPayloadArgs.resize(vm.fieldTypes.size());
                            for (auto& a : ordered) {
                                if (a.paramIndex < out->enumPayloadArgs.size()) {
                                    out->enumPayloadArgs[a.paramIndex] = coerceExprToType(std::move(a.value), vm.fieldTypes[a.paramIndex], expr.loc, nullptr);
                                }
                            }
                        }
                        return out;
                    }
                }
            }
        }

        // 外层或当前 enum 作用域内的非限定变体构造 Ok(42)
        if (m_types.isValid(m_state.currentStructType)) {
            TypeId walkTid = m_state.currentStructType;
            while (m_types.isValid(walkTid)) {
                auto sit = m_structs.find(walkTid);
                if (sit == m_structs.end()) {
                    break;
                }
                if (m_types.get(walkTid).kind == TypeKind::Enum) {
                    auto vit = sit->second.enumVariantByName.find(name);
                    if (vit != sit->second.enumVariantByName.end()) {
                        uint32_t vIdx = vit->second;
                        const auto& vm = sit->second.enumVariants[vIdx];
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::EnumConstruct;
                        out->loc = expr.loc;
                        out->type = walkTid;
                        out->symType = enclosingTypeSym(walkTid);
                        out->enumVariantIndex = vIdx;
                        if (!vm.hasPayload) {
                            diagError(m_currentFile, expr.loc, "enum variant '" + name + "' takes no payload arguments and should be referenced without '()'");
                        } else {
                            std::vector<const AstExpr*> defs(vm.fieldTypes.size(), nullptr);
                            std::vector<HirCallArgInit> ordered = checkAndOrderCallArgs(argViews, vm.fieldTypes, vm.fieldNames, defs, 0u, nullptr, nullptr, variantArgSymsOf(walkTid, vIdx, out->symType, vm.fieldTypes));
                            if (argViews.size() != vm.fieldTypes.size()) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + name + "' expects " + std::to_string(vm.fieldTypes.size()) + " argument(s), got " + std::to_string(argViews.size()));
                            }
                            out->enumPayloadArgs.resize(vm.fieldTypes.size());
                            for (auto& a : ordered) {
                                if (a.paramIndex < out->enumPayloadArgs.size()) {
                                    out->enumPayloadArgs[a.paramIndex] = std::move(a.value);
                                }
                            }
                        }
                        return out;
                    }
                }
                walkTid = sit->second.outerTypeId;
            }
        }

        // 全局变量若为函数类型直接调用
        if (const GlobalInfo* gb = lookupGlobal(name)) {
            ensureGlobalTypeResolved(gb, expr.loc);
            if (m_types.isValid(gb->type)) {
                TypeId base = m_types.unwrapNullable(gb->type);
                if (m_types.get(base).kind == TypeKind::Function) {
                    if (m_types.isNullable(gb->type)) {
                        diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function '" + name + "'; use '" + name + "?.invoke(...)'");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    auto gRef = std::make_unique<HirExpr>();
                    gRef->kind = HirExpr::Kind::GlobalRef;
                    gRef->loc = expr.callee->loc;
                    gRef->symbolId = gb->id;
                    gRef->type = gb->type;
                    return checkClosureCall(expr, std::move(gRef), argViews);
                }
            }
        }

        // 顶层泛型类型构造器 / 自动 Boxed(v)
        if (lookupGenericTypeTemplate(name, m_currentFile) != nullptr) {
            if (auto gctor = tryResolveGenericTypeCtorCall(expr, name, argViews, expectedType)) {
                return gctor;
            }
        }
        if (name == "Boxed" && lookupNamedType("Boxed", m_currentFile) == INVALID_TYPE_ID && lookupGenericTypeTemplate("Boxed", m_currentFile) == nullptr && argViews.size() == 1 && argViews[0].value != nullptr) {
            TypeId elemT = INVALID_TYPE_ID;
            if (expr.callTypeArgs.size() == 1) {
                elemT = resolveTypeName(expr.callTypeArgs[0], m_currentFile);
            }
            auto valHir = checkExpr(*argViews[0].value, elemT, false);
            if (!m_types.isValid(elemT)) {
                elemT = valHir->type;
            }
            if (m_types.isValid(elemT)) {
                if (checkNotMaterializedNullableNothing(elemT, expr.loc, m_currentFile, "a generic type argument")) {
                    if (m_types.isReference(elemT)) {
                        diagError(m_currentFile, expr.loc, "type argument '" + m_types.nameOf(elemT) + "' does not satisfy 'AnyValue' constraint for 'Boxed'");
                    } else {
                        TypeId boxTid = ensureBoxedClass(elemT, expr.loc);
                        const SymTypeId valSym = m_symTypeActive ? bindingSymType(expr.callTypeArgs.size() == 1u ? &expr.callTypeArgs[0] : nullptr, symTypeOf(*valHir)) : INVALID_SYM_TYPE_ID;
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::Call;
                        out->loc = expr.loc;
                        out->symbolId = m_structs[boxTid].primaryCtorFuncId;
                        out->type = boxTid;
                        if (m_symTypeActive) {
                            out->symType = m_symTypes.internGeneric("Boxed", {valSym});
                        }
                        out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(valHir), elemT, argViews[0].loc, nullptr)});
                        return out;
                    }
                }
            }
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }

        // 顶层函数调用（按当前文件命名空间 / import 优先级过滤候选）
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Call;
        out->loc = expr.loc;
        auto visibleCands = visibleFunctions(name, currentFileScope());
        if (visibleCands.empty() && !m_genericFuncs.contains(name)) {
            // 实验内建只作为末级候选，实参、返回类型与调用资格统一按声明检查
            auto builtin = getOrCreateBuiltinCoroFunc(name);
            if (builtin != INVALID_LIR_ID) {
                if (!expr.callTypeArgs.empty())
                    diagError(m_currentFile, expr.loc, "'" + name + "' does not accept type arguments");
                visibleCands.push_back(builtin);
            }
        }
        if (m_collectTemplate)
            for (auto id : visibleCands)
                if (auto* d = m_funcSigs[id].astDecl)
                    m_templateFacts[&expr].candidates.push_back(d);
        if (visibleCands.empty()) {
            if (auto gcall = tryResolveGenericFuncCall(expr, name, argViews, expectedType)) {
                return gcall;
            }
            if (!name.empty() && name != "<invalid>") {
                diagError(m_currentFile, expr.loc, "unresolved function '" + name + "'");
            }
            out->type = m_types.invalidType();
            return out;
        }
        uint32_t matchedId = INVALID_LIR_ID;
        std::vector<uint32_t> evalMap;
        if (!expr.callTypeArgs.empty()) {
            if (auto gcall = tryResolveGenericFuncCall(expr, name, argViews, expectedType)) {
                return gcall;
            }
        }
        size_t savedErrs = m_diag.items().size();
        if (matchOverload(visibleCands, argViews, nullptr, matchedId, evalMap, expr.loc, name) != 0) {
            m_diag.truncate(savedErrs);
            if (auto gcall = tryResolveGenericFuncCall(expr, name, argViews, expectedType)) {
                return gcall;
            }
            // 泛型也不匹配时恢复非泛型错误提示
            (void)matchOverload(visibleCands, argViews, nullptr, matchedId, evalMap, expr.loc, name);
            out->type = m_types.invalidType();
            return out;
        }
        checkPrivateDepLeak(m_funcSigs[matchedId].ownerModule, m_funcSigs[matchedId].name, expr.loc, m_currentFile);
        if (m_funcSigs[matchedId].isDep && m_funcSigs[matchedId].isInline)
            prepareCallee(matchedId);
        if (!m_funcSigs[matchedId].returnTypeKnown) {
            if (m_funcSigs[matchedId].checking) {
                diagError(m_currentFile, expr.loc, "recursive call to '" + name + "' requires explicit return type");
                out->type = m_types.invalidType();
            } else {
                checkFunction(matchedId, *m_hirMod);
                out->type = m_funcSigs[matchedId].returnType;
            }
        } else {
            out->type = m_funcSigs[matchedId].returnType;
        }
        bool isPanicBuiltin = m_funcSigs[matchedId].isBuiltin && m_funcSigs[matchedId].name == "panic";
        if (!m_funcSigs[matchedId].isBuiltin && !m_funcSigs[matchedId].isPrelude) {
            checkPublicInlineAccess(m_funcSigs[matchedId].visibility, m_funcSigs[matchedId].isPublishedApi, m_funcSigs[matchedId].name, expr.loc);
        }
        out->symbolId = matchedId;
        const std::vector<ExternalParamMode>* extModesPtr = m_funcSigs[matchedId].isExternal ? &m_funcSigs[matchedId].externalParamModes : nullptr;
        out->callArgs = checkAndOrderCallArgs(argViews, m_funcSigs[matchedId].paramTypes, m_funcSigs[matchedId].paramNames, m_funcSigs[matchedId].paramDefaults, 0u, extModesPtr, &m_funcSigs[matchedId],
                                              callArgSymsOf(m_funcSigs[matchedId], INVALID_SYM_TYPE_ID, m_funcSigs[matchedId].paramTypes));
        if (m_symTypeActive) {
            // 基于正式检查得到的实参 SymType 与声明级上界判断重载敏感性（与实例化顺序无关）
            std::vector<SymTypeId> argSyms;
            argSyms.reserve(out->callArgs.size());
            for (const auto& ca : out->callArgs) {
                argSyms.push_back(ca.value ? symTypeOf(*ca.value) : INVALID_SYM_TYPE_ID);
            }
            const auto& chosenSig = m_funcSigs[matchedId];
            const SymTypeId chosenRetSym = funcResultSymType(matchedId, INVALID_SYM_TYPE_ID, out->type);
            bool instDep = false;
            if (isAnyArgSymParamDependent(argSyms)) {
                if (m_genericFuncs.count(name) > 0u) {
                    instDep = true;
                } else if (visibleCands.size() > 1u) {
                    for (uint32_t cid : visibleCands) {
                        if (cid == matchedId) {
                            continue;
                        }
                        const auto& csig = m_funcSigs[cid];
                        std::vector<bool> usedParam(csig.paramTypes.size(), false);
                        bool sawNamed = false;
                        bool shapeOk = true;
                        std::vector<uint32_t> pmap(argViews.size(), 0u);
                        for (size_t ai = 0; ai < argViews.size(); ++ai) {
                            uint32_t pidx = static_cast<uint32_t>(csig.paramTypes.size());
                            if (argViews[ai].name.empty()) {
                                if (sawNamed) {
                                    shapeOk = false;
                                    break;
                                }
                                pidx = static_cast<uint32_t>(ai);
                            } else {
                                sawNamed = true;
                                for (size_t j = 0; j < csig.paramNames.size(); ++j) {
                                    if (csig.paramNames[j] == argViews[ai].name) {
                                        pidx = static_cast<uint32_t>(j);
                                        break;
                                    }
                                }
                            }
                            if (pidx >= csig.paramTypes.size() || usedParam[pidx]) {
                                shapeOk = false;
                                break;
                            }
                            usedParam[pidx] = true;
                            pmap[ai] = pidx;
                        }
                        if (shapeOk) {
                            for (size_t pi = 0; pi < csig.paramTypes.size(); ++pi) {
                                if (!usedParam[pi] && (pi >= csig.paramDefaults.size() || csig.paramDefaults[pi] == nullptr)) {
                                    shapeOk = false;
                                    break;
                                }
                            }
                        }
                        if (!shapeOk) {
                            continue;
                        }
                        bool couldFit = true;
                        for (size_t ai = 0; ai < argViews.size(); ++ai) {
                            uint32_t pidx = pmap[ai];
                            TypeId expP = csig.paramTypes[pidx];
                            SymTypeId aSym = INVALID_SYM_TYPE_ID;
                            for (const auto& ca : out->callArgs) {
                                if (ca.paramIndex < chosenSig.paramNames.size() && ai < argViews.size()) {
                                    if (argViews[ai].name.empty() && ca.paramIndex == ai) {
                                        aSym = ca.value ? symTypeOf(*ca.value) : INVALID_SYM_TYPE_ID;
                                        break;
                                    }
                                    if (!argViews[ai].name.empty() && chosenSig.paramNames[ca.paramIndex] == argViews[ai].name) {
                                        aSym = ca.value ? symTypeOf(*ca.value) : INVALID_SYM_TYPE_ID;
                                        break;
                                    }
                                }
                            }
                            if (!canSymArgOverlapParam(aSym, expP)) {
                                couldFit = false;
                                break;
                            }
                        }
                        const SymTypeId candRetSym = funcResultSymType(cid, INVALID_SYM_TYPE_ID, csig.returnType);
                        if (couldFit && (!chosenSig.returnTypeKnown || !csig.returnTypeKnown || candRetSym != chosenRetSym)) {
                            instDep = true;
                            break;
                        }
                    }
                }
            }
            // 实参来源只影响重载决议；没有竞争候选时结果类型就是所选声明的返回类型
            const bool hasRivals = visibleCands.size() > 1u || m_genericFuncs.count(name) > 0u;
            const bool anyArgUnknown = hasRivals && std::ranges::any_of(argSyms, [&](SymTypeId sym) { return m_symTypes.containsUnknown(sym); });
            out->symType = anyArgUnknown ? m_symTypes.unknown() : (instDep ? m_symTypes.instDependent() : chosenRetSym);
        }
        if (isPanicBuiltin) {
            auto panicExpr = std::make_unique<HirExpr>();
            panicExpr->kind = HirExpr::Kind::Panic;
            panicExpr->loc = expr.loc;
            panicExpr->type = m_types.nothingType();
            if (!out->callArgs.empty() && out->callArgs[0].value) {
                panicExpr->operand = std::move(out->callArgs[0].value);
            }
            return panicExpr;
        }
        return out;
    }

    // 2. 成员方法调用 obj.method(args) 与嵌套类型构造 Outer.Inner(args)
    if (expr.callee && expr.callee->kind == AstExpr::Kind::MemberAccess) {
        const auto& mem = *expr.callee;
        std::string qualPath;
        const AstExpr* curPath = expr.callee.get();
        while (curPath != nullptr) {
            if (curPath->kind == AstExpr::Kind::Ident) {
                qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
                break;
            }
            if (curPath->kind == AstExpr::Kind::MemberAccess) {
                qualPath = curPath->name + (qualPath.empty() ? "" : "." + qualPath);
                curPath = curPath->object.get();
            } else {
                qualPath.clear();
                break;
            }
        }
        if (!qualPath.empty()) {
            size_t dotPos = qualPath.find('.');
            std::string rootName = (dotPos == std::string::npos) ? qualPath : qualPath.substr(0, dotPos);
            bool shadowed = (lookupLocal(rootName) != nullptr || lookupGlobal(rootName) != nullptr);
            if (!shadowed) {
                if (qualPath == "std.zeroed") {
                    return checkZeroedCall(expr, expectedType);
                }
                if (qualPath == "Float.fromBits" || qualPath == "std.Float.fromBits" || qualPath == "Double.fromBits" || qualPath == "std.Double.fromBits") {
                    bool isDouble = (qualPath == "Double.fromBits" || qualPath == "std.Double.fromBits");
                    TypeId paramT = isDouble ? m_types.longType() : m_types.intType();
                    TypeId retT = isDouble ? m_types.doubleType() : m_types.floatType();
                    if (!expr.callTypeArgs.empty() || expr.callArgs.size() != 1u || expr.trailingLambda != nullptr) {
                        diagError(m_currentFile, expr.loc, std::string("'") + (isDouble ? "Double" : "Float") + ".fromBits(bits)' expects 1 argument");
                    }
                    auto out = std::make_unique<HirExpr>();
                    out->kind = HirExpr::Kind::FloatFromBits;
                    out->loc = expr.loc;
                    out->type = retT;
                    if (!expr.callArgs.empty() && expr.callArgs[0].value != nullptr) {
                        auto argHir = checkExpr(*expr.callArgs[0].value, paramT, false);
                        if (m_types.isValid(argHir->type) && argHir->type != paramT && argHir->type != m_types.nothingType()) {
                            diagError(m_currentFile, expr.callArgs[0].loc, std::string("'") + (isDouble ? "Double" : "Float") + ".fromBits' expects '" + m_types.nameOf(paramT) + "', got '" + m_types.nameOf(argHir->type) + "'");
                        }
                        out->operand = coerceExprToType(std::move(argHir), paramT, expr.callArgs[0].loc, nullptr);
                    }
                    return out;
                }
                if (qualPath == "std.NativeHandle") {
                    diagError(m_currentFile, expr.loc, "type 'NativeHandle' has no accessible constructor");
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                if (lookupGenericTypeTemplate(qualPath, m_currentFile)) {
                    auto args = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), qualPath);
                    if (auto ctor = tryResolveGenericTypeCtorCall(expr, qualPath, args, expectedType))
                        return ctor;
                }
                TypeId nestedTid = lookupNamedType(qualPath);
                if (nestedTid != INVALID_TYPE_ID) {
                    auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), mem.name);
                    if (m_types.get(nestedTid).kind == TypeKind::Interface) {
                        if (m_interfaces[nestedTid].isFunInterface) {
                            if (argViews.size() != 1 || !argViews[0].name.empty() || (argViews[0].value->kind != AstExpr::Kind::Lambda && argViews[0].value->kind != AstExpr::Kind::FuncRef)) {
                                diagError(m_currentFile, expr.loc, "SAM constructor '" + qualPath + "' accepts exactly 1 lambda literal or function reference argument");
                                auto err = std::make_unique<HirExpr>();
                                err->loc = expr.loc;
                                err->type = m_types.invalidType();
                                return err;
                            }
                            return wrapSamLambdaOrFuncRef(nestedTid, *argViews[0].value, expr.loc, mem.name, m_symTypeActive ? concreteSym(nestedTid) : INVALID_SYM_TYPE_ID);
                        }
                        diagError(m_currentFile, expr.loc, "interface '" + qualPath + "' cannot be instantiated");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    if (m_types.get(nestedTid).kind == TypeKind::Enum) {
                        diagError(m_currentFile, expr.loc, "enum '" + qualPath + "' cannot be instantiated");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    const auto& nmeta = m_structs[nestedTid];
                    if (nmeta.isSingleton) {
                        diagError(m_currentFile, expr.loc, "singleton object '" + qualPath + "' cannot be instantiated");
                        auto err = std::make_unique<HirExpr>();
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    std::vector<uint32_t> ctorCands;
                    if (nmeta.primaryCtorFuncId != INVALID_LIR_ID) {
                        ctorCands.push_back(nmeta.primaryCtorFuncId);
                    }
                    for (uint32_t sid : nmeta.secondaryCtorFuncIds) {
                        ctorCands.push_back(sid);
                    }
                    uint32_t matchedId = INVALID_LIR_ID;
                    std::vector<uint32_t> evalMap;
                    auto out = std::make_unique<HirExpr>();
                    out->kind = HirExpr::Kind::StructConstruct;
                    out->loc = expr.loc;
                    out->type = nestedTid;
                    if (matchOverload(ctorCands, argViews, nullptr, matchedId, evalMap, expr.loc, qualPath) == 0) {
                        const auto& sig = m_funcSigs[matchedId];
                        checkMemberOrCtorVisibility(nmeta, sig, "constructor of '" + qualPath + "'", expr.loc);
                        out->symbolId = matchedId;
                        out->callArgs = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, 0u, nullptr, &sig, callArgSymsOf(sig, INVALID_SYM_TYPE_ID, sig.paramTypes));
                    }
                    return out;
                }
                size_t lastDot = qualPath.rfind('.');
                if (lastDot != std::string::npos) {
                    std::string enumPath = qualPath.substr(0, lastDot);
                    std::string varName = qualPath.substr(lastDot + 1);
                    TypeId enumTid = lookupNamedType(enumPath, m_currentFile);
                    if (enumTid == INVALID_TYPE_ID && lookupGenericTypeTemplate(enumPath, m_currentFile) != nullptr) {
                        auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), varName);
                        if (auto gev = tryResolveGenericEnumVariantCall(expr, enumPath, varName, argViews, expectedType)) {
                            return gev;
                        }
                    }
                    if (enumTid != INVALID_TYPE_ID && m_types.get(enumTid).kind == TypeKind::Enum) {
                        auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), varName);
                        const auto& emeta = m_structs[enumTid];
                        auto vit = emeta.enumVariantByName.find(varName);
                        if (vit == emeta.enumVariantByName.end()) {
                            diagError(m_currentFile, expr.loc, "enum '" + enumPath + "' has no variant '" + varName + "'");
                            auto err = std::make_unique<HirExpr>();
                            err->loc = expr.loc;
                            err->type = m_types.invalidType();
                            return err;
                        }
                        uint32_t vIdx = vit->second;
                        const auto& vm = emeta.enumVariants[vIdx];
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::EnumConstruct;
                        out->loc = expr.loc;
                        out->type = enumTid;
                        out->enumVariantIndex = vIdx;
                        if (!vm.hasPayload) {
                            diagError(m_currentFile, expr.loc, "enum variant '" + qualPath + "' takes no payload arguments and should be referenced without '()'");
                        } else {
                            std::vector<const AstExpr*> defs(vm.fieldTypes.size(), nullptr);
                            std::vector<HirCallArgInit> ordered = checkAndOrderCallArgs(argViews, vm.fieldTypes, vm.fieldNames, defs, 0u, nullptr, nullptr, variantArgSymsOf(enumTid, vIdx, namedTypeSym(enumTid), vm.fieldTypes));
                            if (argViews.size() != vm.fieldTypes.size()) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + qualPath + "' expects " + std::to_string(vm.fieldTypes.size()) + " argument(s), got " + std::to_string(argViews.size()));
                            }
                            out->enumPayloadArgs.resize(vm.fieldTypes.size());
                            for (auto& a : ordered) {
                                if (a.paramIndex < out->enumPayloadArgs.size()) {
                                    out->enumPayloadArgs[a.paramIndex] = std::move(a.value);
                                }
                            }
                        }
                        return out;
                    }
                }
            }
        }

        bool savedAllowForward = m_state.allowingInlineParamForward;
        if (mem.name == "invoke" && mem.object && mem.object->kind == AstExpr::Kind::Ident) {
            m_state.allowingInlineParamForward = true;
        }
        auto recv = checkExpr(*mem.object, INVALID_TYPE_ID, false);
        m_state.allowingInlineParamForward = savedAllowForward;
        return checkCallOnMemberExpr(expr, std::move(recv), mem.name, mem.object.get(), expectedType);
    }

    // 3. 安全成员方法调用 obj?.method(args)
    if (expr.callee && expr.callee->kind == AstExpr::Kind::SafeMemberAccess) {
        const auto& mem = *expr.callee;
        auto recv = checkExpr(*mem.object, INVALID_TYPE_ID, false);
        TypeId recvType = recv->type;
        if (!m_types.isValid(recvType)) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        if (recvType == m_types.nothingType()) {
            return recv;
        }
        if (recvType == m_types.nullableNothingType()) {
            diagError(m_currentFile, expr.loc, "cannot safely invoke method '" + mem.name + "' on 'Nothing?'");
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }

        TypeId resOkT = INVALID_TYPE_ID;
        TypeId resErrT = INVALID_TYPE_ID;
        bool isResultRecv = extractResultTypes(recvType, resOkT, resErrT);
        TypeId unwrapped = isResultRecv ? resOkT : m_types.unwrapNullable(recvType);
        uint32_t tmpId = allocLocalId();
        auto tmpRef = std::make_unique<HirExpr>();
        tmpRef->kind = HirExpr::Kind::LocalRef;
        tmpRef->loc = mem.object->loc;
        tmpRef->type = unwrapped;
        tmpRef->symType = safeReceiverSymType(*recv, isResultRecv);
        tmpRef->symbolId = tmpId;

        TypeId actionExp = INVALID_TYPE_ID;
        if (m_types.isValid(expectedType)) {
            TypeId expOk = INVALID_TYPE_ID;
            TypeId expErr = INVALID_TYPE_ID;
            if (isResultRecv && extractResultTypes(expectedType, expOk, expErr) && expErr == resErrT) {
                actionExp = expOk;
            } else if (!isResultRecv) {
                actionExp = m_types.unwrapNullable(expectedType);
            }
        }
        // 期望的来源与期望类型同步拆层
        SymTypeId actionExpSym = INVALID_SYM_TYPE_ID;
        if (m_symTypeActive && m_types.isValid(actionExp)) {
            const SymTypeNode& expNode = m_symTypes.get(m_symTypes.unwrapNullable(expectedSymOf(expectedType)));
            actionExpSym = !isResultRecv ? m_symTypes.unwrapNullable(expectedSymOf(expectedType)) : (expNode.kind == SymTypeKind::Generic && expNode.args.size() == 2u ? expNode.args[0] : m_symTypes.unknown());
        }
        std::unique_ptr<HirExpr> action;
        {
            ExpectedSymScope symScope(*this, actionExpSym);
            action = checkCallOnMemberExpr(expr, std::move(tmpRef), mem.name, mem.object.get(), actionExp);
        }
        const SymTypeId actionSym = m_symTypeActive ? symTypeOf(*action) : INVALID_SYM_TYPE_ID;
        const SymTypeId errSym = m_symTypeActive && isResultRecv ? resultErrSymType(*recv) : INVALID_SYM_TYPE_ID;

        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::SafeCall;
        out->loc = expr.loc;
        out->safeTempLocalId = tmpId;
        out->object = std::move(recv);
        TypeId actType = action->type;
        out->safeAction = std::move(action);
        if (!m_types.isValid(actType)) {
            out->type = m_types.invalidType();
        } else if (isResultRecv) {
            TypeId innerOk = INVALID_TYPE_ID;
            TypeId innerErr = INVALID_TYPE_ID;
            if (extractResultTypes(actType, innerOk, innerErr) && innerErr == resErrT) {
                out->type = actType; // 扁平化：不套娃 Result<Result<U, E>, E>
                out->symType = actionSym;
            } else {
                out->type = instantiateGenericType("Result", {actType, resErrT}, expr.loc, m_currentFile);
                out->symType = m_symTypeActive ? m_symTypes.internGeneric("std.Result", {actionSym, errSym}) : INVALID_SYM_TYPE_ID;
            }
        } else if (actType == m_types.nothingType()) {
            out->type = m_types.nullableNothingType();
            out->symType = m_symTypeActive ? concreteSym(out->type) : INVALID_SYM_TYPE_ID;
        } else {
            out->type = m_types.isNullable(actType) ? actType : m_types.internNullable(actType);
            out->symType = m_symTypeActive ? m_symTypes.internNullable(actionSym) : INVALID_SYM_TYPE_ID;
        }
        return out;
    }

    // 4. 任意可调用函数类型表达式，如 getFn()(1)、arr[0](1)、({ x: Int -> x + 1 })(2)
    if (expr.callee) {
        auto calleeHir = checkExpr(*expr.callee, INVALID_TYPE_ID, false);
        if (m_types.isValid(calleeHir->type)) {
            TypeId base = m_types.unwrapNullable(calleeHir->type);
            if (m_types.get(base).kind == TypeKind::Function) {
                if (m_types.isNullable(calleeHir->type)) {
                    diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function value; use '?.invoke(...)'");
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                return checkClosureCall(expr, std::move(calleeHir), buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), ""));
            }
            if (!m_types.isNullable(calleeHir->type)) {
                auto invokeRes = checkCallOnMemberExpr(expr, std::move(calleeHir), "invoke", expr.callee.get(), expectedType);
                if (m_types.isValid(invokeRes->type)) {
                    return invokeRes;
                }
            }
        }
    }

    diagError(m_currentFile, expr.loc, "callee expression is not callable");
    auto err = std::make_unique<HirExpr>();
    err->loc = expr.loc;
    err->type = m_types.invalidType();
    return err;
}

std::unique_ptr<HirExpr> TypeChecker::checkCallOnMemberExpr(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& mName, const AstExpr* rawRecvAst, TypeId expectedType) {
    (void)expectedType;
    TypeId recvType = recv->type;
    if (!m_types.isValid(recvType)) {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }

    auto argViews = buildCallArgViews(expr.callArgs, expr.trailingLambda.get(), mName);
    TypeKind rKind = m_types.get(recvType).kind;
    if (rKind == TypeKind::Function && mName == "invoke") {
        return checkClosureCall(expr, std::move(recv), argViews);
    }

    auto rejectTrailing = [&](const char* what) {
        if (expr.trailingLambda != nullptr) {
            diagError(m_currentFile, expr.trailingLambda->loc, std::string("'") + what + "' does not accept a trailing lambda");
        }
    };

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
        rejectTrailing(mName.c_str());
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
        rejectTrailing("inv");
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

    if (mName == "toRawBits" && (recvType == m_types.floatType() || recvType == m_types.doubleType())) {
        rejectTrailing("toRawBits");
        if (!expr.callArgs.empty()) {
            diagError(m_currentFile, expr.loc, "'toRawBits()' takes 0 arguments");
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::FloatToBits;
        out->loc = expr.loc;
        out->type = (recvType == m_types.floatType()) ? m_types.intType() : m_types.longType();
        out->operand = std::move(recv);
        return out;
    }

    if (mName == "trimIndent" && recvType == m_types.stringType()) {
        rejectTrailing("trimIndent");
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

    if (rKind == TypeKind::AnyRef && recv && recv->kind == HirExpr::Kind::ParamRef) {
        auto bit = m_state.paramInterfaceBounds.find(recv->symbolId);
        if (bit != m_state.paramInterfaceBounds.end()) {
            std::vector<const InterfaceMethodSig*> cands;
            auto collectFrom = [&](TypeId iid) {
                for (const auto& ms : m_interfaces[iid].abstractMethods) {
                    if (ms.name == mName) {
                        cands.push_back(&ms);
                    }
                }
                for (TypeId sup : m_interfaces[iid].allSupers) {
                    for (const auto& ms : m_interfaces[sup].abstractMethods) {
                        if (ms.name == mName) {
                            cands.push_back(&ms);
                        }
                    }
                }
            };
            for (TypeId boundIface : bit->second) {
                collectFrom(boundIface);
            }
            if (!cands.empty()) {
                const InterfaceMethodSig* matched = matchInterfaceMethodOverload(cands, argViews, expr.loc, mName);
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::VirtualCall;
                out->loc = expr.loc;
                if (matched != nullptr) {
                    const SymTypeId recvSym = m_symTypeActive ? symTypeOf(*recv) : INVALID_SYM_TYPE_ID;
                    out->vcallIfaceHash = m_types.get(matched->declaringInterface).typeHash;
                    out->vcallSlotIdx = matched->slotIdx;
                    out->type = matched->returnType;
                    std::vector<TypeId> fullPT = {matched->declaringInterface};
                    fullPT.insert(fullPT.end(), matched->paramTypes.begin(), matched->paramTypes.end());
                    std::vector<std::string> fullPN = {"this"};
                    fullPN.insert(fullPN.end(), matched->paramNames.begin(), matched->paramNames.end());
                    std::vector<const AstExpr*> fullPD = {nullptr};
                    fullPD.insert(fullPD.end(), matched->paramDefaults.begin(), matched->paramDefaults.end());
                    out->object = std::move(recv);
                    out->callArgs = checkAndOrderCallArgs(argViews, fullPT, fullPN, fullPD, 1u, nullptr, nullptr, slotArgSymsOf(*matched, recvSym));
                    for (auto& ca : out->callArgs) {
                        ca.paramIndex -= 1u;
                    }
                } else {
                    out->type = m_types.invalidType();
                }
                return out;
            }
        }
    }

    if (rKind == TypeKind::Interface) {
        std::vector<const InterfaceMethodSig*> cands;
        auto collectIfaceMethods = [&](TypeId iid) {
            for (const auto& ms : m_interfaces[iid].abstractMethods) {
                if (ms.name == mName) {
                    cands.push_back(&ms);
                }
            }
            for (TypeId sup : m_interfaces[iid].allSupers) {
                for (const auto& ms : m_interfaces[sup].abstractMethods) {
                    if (ms.name == mName) {
                        cands.push_back(&ms);
                    }
                }
            }
        };
        collectIfaceMethods(recvType);
        if (!cands.empty()) {
            const InterfaceMethodSig* matched = matchInterfaceMethodOverload(cands, argViews, expr.loc, mName);
            if (matched == nullptr) {
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            const SymTypeId recvSym = m_symTypeActive ? symTypeOf(*recv) : INVALID_SYM_TYPE_ID;
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::VirtualCall;
            out->loc = expr.loc;
            out->type = matched->returnType;
            out->vcallIfaceHash = m_types.get(matched->declaringInterface).typeHash;
            out->vcallSlotIdx = matched->slotIdx;
            out->object = std::move(recv);
            std::vector<TypeId> fullPT = {matched->declaringInterface};
            fullPT.insert(fullPT.end(), matched->paramTypes.begin(), matched->paramTypes.end());
            std::vector<std::string> fullPN = {"this"};
            fullPN.insert(fullPN.end(), matched->paramNames.begin(), matched->paramNames.end());
            std::vector<const AstExpr*> fullPD = {nullptr};
            fullPD.insert(fullPD.end(), matched->paramDefaults.begin(), matched->paramDefaults.end());
            out->callArgs = checkAndOrderCallArgs(argViews, fullPT, fullPN, fullPD, 1u, nullptr, nullptr, slotArgSymsOf(*matched, recvSym));
            for (auto& ca : out->callArgs) {
                ca.paramIndex -= 1u;
            }
            return out;
        }
        const PropMeta* ipm = nullptr;
        auto pit = m_interfaces[recvType].abstractProps.find(mName);
        if (pit != m_interfaces[recvType].abstractProps.end()) {
            ipm = &pit->second;
        } else {
            for (TypeId sup : m_interfaces[recvType].allSupers) {
                auto spit = m_interfaces[sup].abstractProps.find(mName);
                if (spit != m_interfaces[sup].abstractProps.end()) {
                    ipm = &spit->second;
                    break;
                }
            }
        }
        if (ipm != nullptr && m_types.isValid(ipm->type) && m_types.get(m_types.unwrapNullable(ipm->type)).kind == TypeKind::Function) {
            auto propRead = checkMemberAccessOnExpr(expr.loc, mName, std::move(recv));
            if (m_types.isNullable(propRead->type)) {
                diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function property '" + mName + "'; use '?." + mName + "?.invoke(...)'");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            return checkClosureCall(expr, std::move(propRead), argViews);
        }
    }

    if (rKind == TypeKind::Struct || rKind == TypeKind::Class || rKind == TypeKind::Enum) {
        const auto& meta = m_structs[recvType];
        if (meta.isData && rKind != TypeKind::Enum && mName == "copy") {
            rejectTrailing("copy");
            std::vector<TypeId> ctorParamTypes = m_funcSigs[meta.primaryCtorFuncId].paramTypes;
            if (auto lpit = meta.logicalMethodParamTypes.find(meta.primaryCtorFuncId); lpit != meta.logicalMethodParamTypes.end()) {
                ctorParamTypes = lpit->second;
            }
            const auto ctorParamNames = m_funcSigs[meta.primaryCtorFuncId].paramNames;
            size_t userParamCount = ctorParamTypes.size() - meta.captures.size();
            std::vector<bool> assigned(userParamCount, false);
            std::vector<HirCallArgInit> explicitArgs;
            const SymTypeId recvSym = m_symTypeActive ? symTypeOf(*recv) : INVALID_SYM_TYPE_ID;
            const CallArgSyms ctorSyms = callArgSymsOf(m_funcSigs[meta.primaryCtorFuncId], recvSym, ctorParamTypes);
            for (size_t ai = 0; ai < expr.callArgs.size(); ++ai) {
                const auto& ca = expr.callArgs[ai];
                size_t targetPi = ai;
                if (!ca.name.empty()) {
                    targetPi = userParamCount;
                    for (size_t pi = 0; pi < userParamCount; ++pi) {
                        if (ctorParamNames[pi] == ca.name) {
                            targetPi = pi;
                            break;
                        }
                    }
                }
                if (targetPi >= userParamCount || assigned[targetPi]) {
                    diagError(m_currentFile, ca.loc, "invalid or duplicate argument in 'copy()'");
                    continue;
                }
                assigned[targetPi] = true;
                TypeId expected = ctorParamTypes[targetPi];
                auto valHir = checkExpr(*ca.value, expected, false, targetPi < ctorSyms.params.size() ? ctorSyms.params[targetPi] : INVALID_SYM_TYPE_ID);
                if (m_types.isValid(expected) && m_types.isValid(valHir->type) && !m_types.isSubtype(valHir->type, expected)) {
                    diagError(m_currentFile, ca.loc, "argument type mismatch in 'copy()'");
                }
                valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
                explicitArgs.push_back(HirCallArgInit{static_cast<uint32_t>(targetPi), std::move(valHir)});
            }
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::DataCopyCall;
            out->loc = expr.loc;
            out->type = recvType;
            out->symType = recvSym;
            out->symbolId = meta.primaryCtorFuncId;
            out->object = std::move(recv);
            out->callArgs = std::move(explicitArgs);
            return out;
        }

        auto mit = meta.methodOverloads.find(mName);
        if (expr.callTypeArgs.empty() && mit != meta.methodOverloads.end()) {
            uint32_t matchedId = INVALID_LIR_ID;
            std::vector<uint32_t> evalMap;
            if (matchOverload(mit->second, argViews, nullptr, matchedId, evalMap, expr.loc, mName, &meta) != 0) {
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            if (meta.ownerModule == "std" && m_types.get(m_types.canonicalOf(recvType)).genericBaseName == "ArrayList" && (mName == "asSlice" || mName == "asMutableSlice" || mName == "slice" || mName == "mutableSlice")) {
                const auto& rti = m_types.get(recvType);
                if (!rti.genericDisplayArgs.empty()) {
                    std::string zreason;
                    if (!isZeroInitializableType(rti.genericDisplayArgs[0], m_currentFile, &zreason)) {
                        diagError(m_currentFile, expr.loc, "ArrayList." + mName + "() requires zero-initializable element type, got '" + m_types.nameOf(rti.genericDisplayArgs[0]) + "' (" + zreason + ")");
                    }
                }
            }
            if (!m_funcChecked[matchedId] && m_funcSigs[matchedId].astDecl != nullptr) {
                checkFunction(matchedId, *m_hirMod);
            }
            // 实参检查可能登记新函数使签名表扩容，此处须持有拷贝
            const FuncSig sig = logicalMethod(meta, matchedId);
            checkMemberOrCtorVisibility(meta, sig, "method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'", expr.loc);
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::MethodCall;
            out->loc = expr.loc;
            out->symbolId = matchedId;
            out->isMutatingCall = sig.isMutating;
            if (sig.isMutating) {
                std::string errReason;
                if (!rawRecvAst || !checkLValue(*rawRecvAst, out->mutatingLValue, true, errReason)) {
                    diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
                } else {
                    if (out->mutatingLValue.rootKind == HirLValue::RootKind::Local) {
                        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->mutatingLValue.rootId);
                    } else if (out->mutatingLValue.rootKind == HirLValue::RootKind::This) {
                        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
                    }
                }
            }
            const SymTypeId recvSym = m_symTypeActive ? symTypeOf(*recv) : INVALID_SYM_TYPE_ID;
            out->object = std::move(recv);
            out->type = m_funcSigs[matchedId].returnType;
            out->callArgs = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, 1u, nullptr, &sig, callArgSymsOf(sig, recvSym, sig.paramTypes));
            out = wrapUncheckedRefCastIfNeeded(std::move(out), sig.returnType);
            if (m_symTypeActive) {
                out->symType = funcResultSymType(matchedId, recvSym, out->type);
            }
            return out;
        }
        if (meta.genericMethods.count(mName)) {
            if (auto gmCall = tryResolveGenericMethodCall(expr, recvType, recv, mName, argViews, rawRecvAst, expectedType)) {
                return gmCall;
            }
        }
        const TypeId propType = meta.propertyType(mName);
        if (m_types.isValid(propType) && m_types.get(m_types.unwrapNullable(propType)).kind == TypeKind::Function) {
            auto propRead = checkMemberAccessOnExpr(expr.loc, mName, std::move(recv));
            if (m_types.isNullable(propRead->type)) {
                diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function property '" + mName + "'; use '?.invoke(...)'");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            return checkClosureCall(expr, std::move(propRead), argViews);
        }
    }

    if (mName == "toAny" && argViews.empty()) {
        if (m_types.isReference(recvType)) {
            if (m_types.isNullable(recvType)) {
                diagError(m_currentFile, expr.loc, "'toAny()' requires a non-nullable reference receiver or a value type, got '" + m_types.nameOf(recvType) + "'");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            auto resAny = wrapUncheckedRefCastIfNeeded(std::move(recv), m_types.anyRefType());
            if (m_symTypeActive && resAny != nullptr) {
                resAny->symType = concreteSym(m_types.anyRefType());
            }
            return resAny;
        }
        TypeId boxTid = ensureBoxedClass(recvType, expr.loc);
        auto call = std::make_unique<HirExpr>();
        call->kind = HirExpr::Kind::Call;
        call->loc = expr.loc;
        call->symbolId = m_structs[boxTid].primaryCtorFuncId;
        call->type = boxTid;
        call->callArgs.push_back(HirCallArgInit{0u, std::move(recv)});
        auto resAny = wrapUncheckedRefCastIfNeeded(std::move(call), m_types.anyRefType());
        if (m_symTypeActive && resAny != nullptr) {
            resAny->symType = concreteSym(m_types.anyRefType());
        }
        return resAny;
    }

    if (mName == "toString" && argViews.empty()) {
        auto out = std::make_unique<HirExpr>();
        out->kind = (rKind == TypeKind::AnyRef || rKind == TypeKind::Interface || rKind == TypeKind::Function) ? HirExpr::Kind::AnyToString : HirExpr::Kind::ToString;
        out->loc = expr.loc;
        out->type = m_types.stringType();
        out->operand = std::move(recv);
        return out;
    }
    if (mName == "hashCode" && argViews.empty()) {
        auto out = std::make_unique<HirExpr>();
        out->kind = (rKind == TypeKind::AnyRef || rKind == TypeKind::Interface || rKind == TypeKind::Function) ? HirExpr::Kind::AnyHashCode : HirExpr::Kind::HashCode;
        out->loc = expr.loc;
        out->type = m_types.intType();
        out->operand = std::move(recv);
        return out;
    }
    if (mName == "equals" && argViews.size() == 1 && argViews[0].name.empty()) {
        bool dynEq = (rKind == TypeKind::AnyRef || rKind == TypeKind::NativeHandle || rKind == TypeKind::Interface || rKind == TypeKind::Function);
        TypeId expRhs = dynEq ? m_types.internNullable(m_types.anyRefType()) : recvType;
        auto rhs = checkExpr(*argViews[0].value, expRhs, false);
        if (!dynEq && m_types.isValid(rhs->type) && !m_types.isSubtype(rhs->type, recvType) && rhs->type != m_types.nothingType()) {
            diagError(m_currentFile, argViews[0].loc, "type mismatch in 'equals': expected '" + m_types.nameOf(recvType) + "', got '" + m_types.nameOf(rhs->type) + "'");
        } else if (dynEq && m_types.isValid(rhs->type) && !m_types.isReference(rhs->type) && rhs->type != m_types.nothingType() && rhs->type != m_types.nullableNothingType()) {
            diagError(m_currentFile, argViews[0].loc, "type mismatch in 'equals': expected reference type, got '" + m_types.nameOf(rhs->type) + "'");
        }
        rhs = coerceExprToType(std::move(rhs), expRhs, argViews[0].loc, nullptr);
        auto out = std::make_unique<HirExpr>();
        out->kind = dynEq ? HirExpr::Kind::AnyEquals : HirExpr::Kind::Equals;
        out->loc = expr.loc;
        out->type = m_types.booleanType();
        out->lhs = std::move(recv);
        out->rhs = std::move(rhs);
        return out;
    }

    // 查找成员扩展函数或顶层扩展函数
    {
        ExtFuncMatch em = resolveExtensionCall(recvType, mName, argViews, expr.loc);
        if (em.found) {
            const FuncSig sig = m_funcSigs[em.funcId];
            const SymTypeId dispatchSym = em.isMemberExt ? m_state.enclosingThisStack[em.dispatchThisIdx].symType : INVALID_SYM_TYPE_ID;
            checkPublicInlineAccess(sig.visibility, sig.isPublishedApi, sig.name, expr.loc);
            if (em.isMemberExt && sig.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(sig.ownerStructType)) {
                diagError(m_currentFile, expr.loc, "cannot call private member extension function '" + mName + "'");
            }
            const CallArgSyms extSyms = callArgSymsOf(sig, dispatchSym, sig.paramTypes);
            const size_t extRecvIdx = em.isMemberExt ? 1u : 0u;
            if (extRecvIdx < extSyms.params.size() && extRecvIdx < sig.paramTypes.size()) {
                checkExprSymRelation(*recv, extSyms.params[extRecvIdx], sig.paramTypes[extRecvIdx]);
            }
            if (!em.isMemberExt && sig.isMutating) {
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::MethodCall;
                out->loc = expr.loc;
                out->symbolId = em.funcId;
                out->isMutatingCall = true;
                std::string errReason;
                if (!rawRecvAst || !checkLValue(*rawRecvAst, out->mutatingLValue, true, errReason)) {
                    diagError(m_currentFile, expr.loc, "cannot call 'mutating fun " + mName + "' on immutable or temporary value (" + errReason + ")");
                } else {
                    if (out->mutatingLValue.rootKind == HirLValue::RootKind::Local) {
                        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->mutatingLValue.rootId);
                    } else if (out->mutatingLValue.rootKind == HirLValue::RootKind::This) {
                        m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
                    }
                }
                out->object = std::move(recv);
                out->type = sig.returnType;
                out->callArgs = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, 1u, nullptr, &sig, extSyms);
                return out;
            }
            size_t prefixN = em.isMemberExt ? 2u : 1u;
            auto ordered = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, prefixN, nullptr, &sig, extSyms);

            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::Call;
            out->loc = expr.loc;
            out->symbolId = em.funcId;
            out->type = sig.returnType;
            if (em.isMemberExt) {
                out->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[em.dispatchThisIdx], expr.loc)});
                out->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(recv), sig.paramTypes[1], expr.loc, nullptr)});
            } else {
                out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(recv), sig.paramTypes[0], expr.loc, nullptr)});
            }
            for (auto& a : ordered) {
                out->callArgs.push_back(std::move(a));
            }
            return out;
        }
    }

    // 泛型顶层扩展函数调用（如 x.also { ... } / x.let { ... }，支持 import as 别名）
    if (auto gext = tryResolveGenericExtCall(expr, recv, mName, argViews, rawRecvAst, expectedType)) {
        return gext;
    }

    // 支持接收者函数值以成员语法调用：scope.fn(args...) -> fn(scope, args...)
    {
        std::unique_ptr<HirExpr> fnVal;
        size_t originScopeIdx = 0;
        if (const LocalBinding* lb = lookupLocal(mName, &originScopeIdx)) {
            if (m_types.isValid(lb->type) && m_types.get(lb->type).kind == TypeKind::Function && m_types.get(lb->type).isReceiverFunc) {
                fnVal = buildLocalValueReadExpr(mName, *lb, originScopeIdx, expr.loc);
            }
        }
        if (!fnVal) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                if (!m_types.isValid(tctx.structType) || m_types.get(tctx.structType).kind == TypeKind::Interface) {
                    continue;
                }
                const auto& meta = m_structs[tctx.structType];
                const TypeId propType = meta.propertyType(mName);
                if (m_types.isValid(propType) && m_types.get(propType).kind == TypeKind::Function && m_types.get(propType).isReceiverFunc) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    fnVal = checkMemberAccessOnExpr(expr.loc, mName, buildThisRefExpr(tctx, expr.loc));
                    break;
                }
            }
        }
        if (!fnVal) {
            if (const GlobalInfo* gb = lookupGlobal(mName)) {
                ensureGlobalTypeResolved(gb, expr.loc);
                if (m_types.isValid(gb->type) && m_types.get(gb->type).kind == TypeKind::Function && m_types.get(gb->type).isReceiverFunc) {
                    fnVal = std::make_unique<HirExpr>();
                    fnVal->loc = expr.loc;
                    fnVal->type = gb->type;
                    if ((!m_proof || m_collectTemplate) && gb->astDecl)
                        m_globalFacts[&expr] = gb->ownerModule + "|" + gb->ownerNamespace + "|" + gb->astDecl->name;
                    if (gb->isDelegated && gb->getterFuncId != INVALID_LIR_ID) {
                        fnVal->kind = HirExpr::Kind::Call;
                        fnVal->symbolId = gb->getterFuncId;
                    } else {
                        fnVal->kind = HirExpr::Kind::GlobalRef;
                        fnVal->symbolId = gb->id;
                    }
                }
            }
        }
        if (fnVal) {
            const auto& fi = m_types.get(fnVal->type);
            if (!fi.funcParamTypes.empty() && m_types.isSubtype(recvType, fi.funcParamTypes[0])) {
                size_t userExpected = fi.funcParamTypes.size() - 1u;
                if (argViews.size() != userExpected) {
                    diagError(m_currentFile, expr.loc, "receiver function '" + mName + "' expects " + std::to_string(userExpected) + " argument(s), got " + std::to_string(argViews.size()));
                }
                std::vector<TypeId> userPT(fi.funcParamTypes.begin() + 1, fi.funcParamTypes.end());
                std::vector<std::string> userPN(userPT.size());
                std::vector<const AstExpr*> userPD(userPT.size(), nullptr);
                const SymTypeNode fnNode = m_symTypes.get(m_symTypeActive ? m_symTypes.unwrapNullable(symTypeOf(*fnVal)) : INVALID_SYM_TYPE_ID);
                CallArgSyms userSyms;
                if (fnNode.kind == SymTypeKind::Function && fnNode.args.size() == userPT.size() + 1u) {
                    checkExprSymRelation(*recv, fnNode.args[0], fi.funcParamTypes[0]);
                    userSyms.params.assign(fnNode.args.begin() + 1, fnNode.args.end());
                } else {
                    checkExprSymRelation(*recv, m_symTypes.unknown(), fi.funcParamTypes[0]);
                }
                const TypeId resultType = fi.funcReturnType;
                const TypeId receiverType = fi.funcParamTypes.front();
                auto ordered = checkAndOrderCallArgs(argViews, userPT, userPN, userPD, 0u, nullptr, nullptr, userSyms);
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::ClosureCall;
                out->loc = expr.loc;
                out->type = resultType;
                out->object = std::move(fnVal);
                out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(recv), receiverType, expr.loc, nullptr)});
                for (auto& a : ordered) {
                    a.paramIndex += 1u;
                    out->callArgs.push_back(std::move(a));
                }
                return out;
            }
        }
    }

    diagError(m_currentFile, expr.loc, "unresolved method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'");
    auto err = std::make_unique<HirExpr>();
    err->loc = expr.loc;
    err->type = m_types.invalidType();
    return err;
}

std::unique_ptr<HirExpr> TypeChecker::checkLiteralExpr(const AstExpr& expr, TypeId expectedType) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::IntLit;
        out->loc = expr.loc;

        TypeId target = INVALID_TYPE_ID;
        TypeId baseExpected = m_types.isValid(expectedType) ? m_types.unwrapNullable(expectedType) : INVALID_TYPE_ID;
        if (m_types.isInteger(baseExpected)) {
            target = baseExpected;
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
        if (m_types.isValid(expectedType)) {
            TypeId baseExpected = m_types.unwrapNullable(expectedType);
            if (m_types.isFloat(baseExpected) && baseExpected != out->type) {
                diagError(m_currentFile, expr.loc, "floating-point literal type mismatch: expected '" + m_types.nameOf(baseExpected) + "', got '" + m_types.nameOf(out->type) + "'");
            }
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
    case AstExpr::Kind::NullLit: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::NullLit;
        out->loc = expr.loc;
        out->type = m_types.nullableNothingType();
        return out;
    }
    default:
        return nullptr;
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkStringTemplateExpr(const AstExpr& expr) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::StringTemplate;
    out->loc = expr.loc;
    out->type = m_types.stringType();
    out->templateParts = expr.templateParts;
    for (const auto& te : expr.templateExprs) {
        auto eHir = checkExpr(*te, INVALID_TYPE_ID, false);
        if (m_types.isValid(eHir->type) && eHir->type != m_types.stringType() && eHir->type != m_types.nothingType()) {
            TypeKind ek = m_types.get(m_types.unwrapNullable(eHir->type)).kind;
            auto toStr = std::make_unique<HirExpr>();
            toStr->kind = (ek == TypeKind::AnyRef || ek == TypeKind::Interface || ek == TypeKind::Function) ? HirExpr::Kind::AnyToString : HirExpr::Kind::ToString;
            toStr->loc = eHir->loc;
            toStr->type = m_types.stringType();
            toStr->operand = std::move(eHir);
            eHir = std::move(toStr);
        }
        out->templateExprs.push_back(std::move(eHir));
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkThisExpr(const AstExpr& expr) {
    if (m_state.enclosingThisStack.empty()) {
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        diagError(m_currentFile, expr.loc, "'this' is not allowed outside a struct");
        out->kind = HirExpr::Kind::LocalRef;
        out->type = m_types.invalidType();
        return out;
    }
    EnclosingThisCtx targetCtx = m_state.enclosingThisStack.back();
    if (!expr.name.empty()) {
        bool foundTarget = false;
        for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
            const auto& c = m_state.enclosingThisStack[idx - 1];
            if (c.typeLabel == expr.name || c.funcLabel == expr.name) {
                targetCtx = c;
                foundTarget = true;
                break;
            }
        }
        if (!foundTarget) {
            auto out = std::make_unique<HirExpr>();
            out->loc = expr.loc;
            diagError(m_currentFile, expr.loc, "unresolved 'this@" + expr.name + "'");
            out->kind = HirExpr::Kind::LocalRef;
            out->type = m_types.invalidType();
            return out;
        }
    }
    return wrapWithSmartCastIfNeeded(buildThisRefExpr(targetCtx, expr.loc), m_state.smartCasts);
}

std::unique_ptr<HirExpr> TypeChecker::checkObjectExpr(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->loc = expr.loc;
    if (!expr.objectDecl) {
        out->type = m_types.invalidType();
        return out;
    }
    const AstTypeDecl* declPtr = expr.objectDecl.get();
    TypeId anonTid = checkLocalOrAnonType(*declPtr, true, expectedType);
    if (!m_types.isValid(anonTid)) {
        out->type = m_types.invalidType();
        return out;
    }
    const auto& meta = m_structs[anonTid];
    TypeId resType = anonTid;
    if (!meta.isNoParentAnonymous) {
        const auto& sups = declPtr->superInterfaces;
        if (sups.size() == 1) {
            resType = resolveTypeName(sups[0], m_currentFile);
            out->symType = m_symTypeActive ? resolveSymTypeName(sups[0], m_currentFile) : INVALID_SYM_TYPE_ID;
        } else if (sups.size() > 1) {
            if (m_types.isValid(expectedType) && m_types.isSubtype(anonTid, expectedType)) {
                resType = expectedType;
                out->symType = expectedSymOf(expectedType);
            } else {
                diagError(m_currentFile, expr.loc, "cannot infer type for anonymous object implementing multiple interfaces; specify expected type");
                resType = m_types.anyRefType();
            }
        }
    }
    out->kind = HirExpr::Kind::StructConstruct;
    out->symbolId = meta.primaryCtorFuncId;
    out->type = resType;
    for (const auto& origin : meta.captureOrigins) {
        out->closureCaptureExprs.push_back(buildCapturedStorageReadExpr(origin, expr.loc));
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkIdentExpr(const AstExpr& expr) {
    auto out = std::make_unique<HirExpr>();
    out->loc = expr.loc;
    if (expr.name == "Unit") {
        out->kind = HirExpr::Kind::UnitLit;
        out->type = m_types.unitType();
        return out;
    }
    if (m_state.inAccessor && expr.name == "field") {
        if (!m_state.activePropHasBackingField) {
            diagError(m_currentFile, expr.loc, "property has no backing field");
            out->kind = HirExpr::Kind::LocalRef;
            out->type = m_types.invalidType();
            return out;
        }
        out->kind = m_state.inClass ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
        out->object = buildThisRefExpr(expr.loc);
        out->fieldIndex = m_state.activePropFieldIdx;
        out->type = m_state.activePropType;
        if (m_symTypeActive) {
            out->symType = m_symTypes.isValid(m_state.activePropSymType) ? m_state.activePropSymType : m_symTypes.unknown();
        }
        return out;
    }
    auto makeThisPropRead = [&](const StructMeta& meta, const EnclosingThisCtx& tctx) -> std::unique_ptr<HirExpr> {
        auto pit = meta.props.find(expr.name);
        if (pit == meta.props.end()) {
            return nullptr;
        }
        const auto& pm = pit->second;
        if (pm.isConst) {
            checkPrivateDepLeak(meta.ownerModule, expr.name, expr.loc, m_currentFile);
            checkPublicInlineAccess(pm.visibility, pm.isPublishedApi, expr.name, expr.loc);
            if (pm.hasConstVal) {
                if ((!m_proof || m_collectTemplate) && !pm.constContractKey.empty()) {
                    m_globalFacts[&expr] = meta.ownerModule + "|" + pm.constContractKey + "=" + std::to_string(computeConstValHash(pm.constVal));
                }
                return makeConstValExpr(pm.constVal, expr.loc, meta.ownerModule, pm.constContractKey);
            }
            auto err = std::make_unique<HirExpr>();
            err->kind = HirExpr::Kind::UnitLit;
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        bool isCls = tctx.isClass;
        auto thisRef = buildThisRefExpr(tctx, expr.loc);
        auto res = std::make_unique<HirExpr>();
        res->loc = expr.loc;
        res->type = pm.type;
        if (pm.hasCustomGetter) {
            res->kind = HirExpr::Kind::PropGetCall;
            res->symbolId = pm.getterFuncId;
            res->object = std::move(thisRef);
            if (!m_types.isValid(res->type)) {
                res->type = m_funcSigs[pm.getterFuncId].returnType;
            }
        } else {
            res->kind = isCls ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
            res->object = std::move(thisRef);
            res->fieldIndex = pm.physicalFieldIndex;
        }
        if (pm.isLateinit) {
            auto chk = std::make_unique<HirExpr>();
            chk->kind = HirExpr::Kind::LateinitCheck;
            chk->loc = expr.loc;
            chk->type = res->type;
            chk->lateinitPropName = expr.name;
            chk->object = std::move(res);
            res = std::move(chk);
        }
        res = wrapUncheckedRefCastIfNeeded(std::move(res), meta.logicalFieldType(expr.name, pm.type));
        if (m_symTypeActive) {
            res->symType = propSymType(pm, tctx.structType, tctx.symType, res->type);
        }
        return wrapWithSmartCastIfNeeded(std::move(res), m_state.smartCasts);
    };

    size_t originScopeIdx = 0;
    if (const LocalBinding* lb = lookupLocal(expr.name, &originScopeIdx)) {
        if (lb->isInlinedFuncParam && !m_state.allowingInlineParamForward) {
            diagError(m_currentFile, expr.loc, "illegal usage of inline parameter '" + expr.name + "'; mark it 'noinline' to use it as a function value");
        }
        return buildLocalValueReadExpr(expr.name, *lb, originScopeIdx, expr.loc);
    }
    if (!m_state.enclosingThisStack.empty()) {
        for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
            const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
            if (m_types.get(tctx.structType).kind == TypeKind::Interface) {
                const PropMeta* ipm = nullptr;
                const auto& im = m_interfaces[tctx.structType];
                auto pit = im.abstractProps.find(expr.name);
                if (pit != im.abstractProps.end()) {
                    ipm = &pit->second;
                } else {
                    for (TypeId sup : im.allSupers) {
                        auto spit = m_interfaces[sup].abstractProps.find(expr.name);
                        if (spit != m_interfaces[sup].abstractProps.end()) {
                            ipm = &spit->second;
                            break;
                        }
                    }
                }
                if (ipm != nullptr) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    out->kind = HirExpr::Kind::PropGetCall;
                    out->isVirtualProp = true;
                    out->vcallIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
                    out->vcallSlotIdx = ipm->slotIdxGet;
                    out->object = buildThisRefExpr(tctx, expr.loc);
                    out->type = ipm->type;
                    if (m_symTypeActive) {
                        out->symType = propSymType(*ipm, ipm->declaringInterface, tctx.symType, ipm->type);
                    }
                    return out;
                }
                continue;
            }
            if (tctx.structType == m_types.stringType() && expr.name == "length") {
                out->kind = HirExpr::Kind::StringLen;
                out->type = m_types.intType();
                out->operand = buildThisRefExpr(tctx, expr.loc);
                return out;
            }
            auto sit = m_structs.find(tctx.structType);
            if (sit == m_structs.end()) {
                continue;
            }
            const auto& meta = sit->second;
            if (auto r = makeThisPropRead(meta, tctx)) {
                if (isReceiverBlockedByDslMarker(ti - 1)) {
                    diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                }
                return r;
            }
            if (m_types.get(tctx.structType).kind == TypeKind::Enum) {
                if (expr.name == "name" || expr.name == "ordinal") {
                    out->kind = (expr.name == "name") ? HirExpr::Kind::EnumName : HirExpr::Kind::EnumOrdinal;
                    out->type = (expr.name == "name") ? m_types.stringType() : m_types.intType();
                    out->object = buildThisRefExpr(tctx, expr.loc);
                    return out;
                }
                const SmartCastFact* thisFact = m_state.smartCasts.find(SmartCastKey{SmartCastKey::RootKind::This, 0u, {}});
                if (thisFact && thisFact->enumVariantOrdinal >= 0 && static_cast<size_t>(thisFact->enumVariantOrdinal) < meta.enumVariants.size()) {
                    const auto& vm = meta.enumVariants[static_cast<size_t>(thisFact->enumVariantOrdinal)];
                    for (size_t fi = 0; fi < vm.fieldNames.size(); ++fi) {
                        if (vm.fieldNames[fi] == expr.name) {
                            out->kind = HirExpr::Kind::EnumFieldAccess;
                            out->object = buildThisRefExpr(tctx, expr.loc);
                            out->enumVariantIndex = vm.ordinal;
                            out->fieldIndex = vm.variantFieldIndices[fi];
                            out->symbolId = vm.physicalFieldIndices[fi];
                            out->type = vm.fieldTypes[fi];
                            if (m_symTypeActive) {
                                out->symType = variantFieldSymType(tctx.structType, vm.ordinal, fi, tctx.symType, out->type);
                            }
                            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
                        }
                    }
                }
            }
        }
        // 在 enclosingThisStack 的隐式接收者上查找扩展属性（由内向外）
        for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
            const auto& tctx = m_state.enclosingThisStack[ti - 1];
            ExtPropMatch em = lookupExtensionProp(tctx.structType, expr.name, expr.loc);
            if (em.found && em.prop != nullptr && em.prop->getterFuncId != INVALID_LIR_ID) {
                if (isReceiverBlockedByDslMarker(ti - 1)) {
                    diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                }
                out->kind = HirExpr::Kind::Call;
                out->symbolId = em.prop->getterFuncId;
                out->type = em.prop->propType;
                out->symType = extPropSymType(em, tctx.symType);
                if (em.isMemberExt) {
                    out->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[em.dispatchThisIdx], expr.loc)});
                    out->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(buildThisRefExpr(tctx, expr.loc), em.prop->receiverType, expr.loc, nullptr)});
                } else {
                    out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(buildThisRefExpr(tctx, expr.loc), em.prop->receiverType, expr.loc, nullptr)});
                }
                return out;
            }
        }
        if (auto backSit = m_structs.find(m_state.enclosingThisStack.back().structType); backSit != m_structs.end()) {
            const auto& meta = backSit->second;
            if (m_types.isValid(meta.companionTypeId)) {
                const auto& cmeta = m_structs[meta.companionTypeId];
                auto cpit = cmeta.props.find(expr.name);
                if (cpit != cmeta.props.end()) {
                    const auto& pm = cpit->second;
                    if (pm.isConst) {
                        checkPrivateDepLeak(cmeta.ownerModule, expr.name, expr.loc, m_currentFile);
                        checkPublicInlineAccess(pm.visibility, pm.isPublishedApi, expr.name, expr.loc);
                        if (pm.hasConstVal) {
                            if ((!m_proof || m_collectTemplate) && !pm.constContractKey.empty()) {
                                m_globalFacts[&expr] = cmeta.ownerModule + "|" + pm.constContractKey + "=" + std::to_string(computeConstValHash(pm.constVal));
                            }
                            return makeConstValExpr(pm.constVal, expr.loc, cmeta.ownerModule, pm.constContractKey);
                        }
                        auto err = std::make_unique<HirExpr>();
                        err->kind = HirExpr::Kind::UnitLit;
                        err->loc = expr.loc;
                        err->type = m_types.invalidType();
                        return err;
                    }
                    auto sing = std::make_unique<HirExpr>();
                    sing->kind = HirExpr::Kind::GetSingleton;
                    sing->loc = expr.loc;
                    sing->symbolId = cmeta.singletonId;
                    sing->type = meta.companionTypeId;
                    auto res = std::make_unique<HirExpr>();
                    res->loc = expr.loc;
                    res->type = pm.type;
                    if (pm.hasCustomGetter) {
                        res->kind = HirExpr::Kind::PropGetCall;
                        res->symbolId = pm.getterFuncId;
                        res->object = std::move(sing);
                        if (!m_types.isValid(res->type)) {
                            res->type = m_funcSigs[pm.getterFuncId].returnType;
                        }
                    } else {
                        res->kind = HirExpr::Kind::ClassFieldAccess;
                        res->object = std::move(sing);
                        res->fieldIndex = pm.physicalFieldIndex;
                    }
                    if (pm.isLateinit) {
                        auto chk = std::make_unique<HirExpr>();
                        chk->kind = HirExpr::Kind::LateinitCheck;
                        chk->loc = expr.loc;
                        chk->type = res->type;
                        chk->lateinitPropName = expr.name;
                        chk->object = std::move(res);
                        res = std::move(chk);
                    }
                    return res;
                }
            }
        }
    }
    if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
        checkPrivateDepLeak(gb->ownerModule, expr.name, expr.loc, m_currentFile);
        checkPublicInlineAccess(gb->visibility, gb->isPublishedApi, expr.name, expr.loc);
        ensureGlobalTypeResolved(gb, expr.loc);
        if (gb->isConst) {
            if (gb->hasConstVal) {
                if ((!m_proof || m_collectTemplate) && !gb->constContractKey.empty()) {
                    m_globalFacts[&expr] = gb->ownerModule + "|" + gb->constContractKey + "=" + std::to_string(computeConstValHash(gb->constVal));
                }
                return makeConstValExpr(gb->constVal, expr.loc, gb->ownerModule, gb->constContractKey);
            }
            out->kind = HirExpr::Kind::UnitLit;
            out->type = m_types.invalidType();
            return out;
        }
        if ((!m_proof || m_collectTemplate) && gb->astDecl)
            m_globalFacts[&expr] = gb->ownerModule + "|" + gb->ownerNamespace + "|" + gb->astDecl->name;
        if (gb->isDelegated && gb->getterFuncId != INVALID_LIR_ID) {
            out->kind = HirExpr::Kind::Call;
            out->symbolId = gb->getterFuncId;
            out->type = gb->type;
            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
        }
        out->kind = HirExpr::Kind::GlobalRef;
        out->symbolId = gb->id;
        out->type = gb->type;
        if (gb->isLateinit) {
            auto chk = std::make_unique<HirExpr>();
            chk->kind = HirExpr::Kind::LateinitCheck;
            chk->loc = expr.loc;
            chk->type = out->type;
            chk->lateinitPropName = expr.name;
            chk->object = std::move(out);
            out = std::move(chk);
        }
        return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
    }
    // 内部无参 enum 变体引用 Red / Loading
    if (m_types.isValid(m_state.currentStructType)) {
        TypeId walkTid = m_state.currentStructType;
        while (m_types.isValid(walkTid)) {
            auto sit = m_structs.find(walkTid);
            if (sit == m_structs.end()) {
                break;
            }
            if (m_types.get(walkTid).kind == TypeKind::Enum) {
                auto vit = sit->second.enumVariantByName.find(expr.name);
                if (vit != sit->second.enumVariantByName.end()) {
                    uint32_t vIdx = vit->second;
                    const auto& vm = sit->second.enumVariants[vIdx];
                    if (vm.hasPayload) {
                        diagError(m_currentFile, expr.loc, "enum variant '" + expr.name + "' requires constructor arguments");
                    }
                    out->kind = HirExpr::Kind::EnumConstruct;
                    out->type = walkTid;
                    out->symType = enclosingTypeSym(walkTid);
                    out->enumVariantIndex = vIdx;
                    return out;
                }
            }
            walkTid = sit->second.outerTypeId;
        }
    }
    // object 单例或带有 companion 的类型名放在值表达式位置
    TypeId namedTid = lookupNamedType(expr.name);
    if (namedTid != INVALID_TYPE_ID) {
        if (m_types.get(namedTid).kind == TypeKind::Interface) {
            const auto& im = m_interfaces[namedTid];
            if (m_types.isValid(im.companionTypeId)) {
                const auto& cmeta = m_structs[im.companionTypeId];
                checkPrivateDepLeak(cmeta.ownerModule, expr.name, expr.loc, m_currentFile);
                if (cmeta.isDep && cmeta.depSingletonGetFuncId != INVALID_LIR_ID) {
                    out->kind = HirExpr::Kind::Call;
                    out->symbolId = cmeta.depSingletonGetFuncId;
                } else {
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = cmeta.singletonId;
                }
                out->type = im.companionTypeId;
                return out;
            }
        } else {
            const auto& tmeta = m_structs[namedTid];
            if (tmeta.isSingleton) {
                checkPrivateDepLeak(tmeta.ownerModule, expr.name, expr.loc, m_currentFile);
                if (tmeta.isDep && tmeta.depSingletonGetFuncId != INVALID_LIR_ID) {
                    out->kind = HirExpr::Kind::Call;
                    out->symbolId = tmeta.depSingletonGetFuncId;
                } else {
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = tmeta.singletonId;
                }
                out->type = namedTid;
                return out;
            }
            if (m_types.isValid(tmeta.companionTypeId)) {
                const auto& cmeta = m_structs[tmeta.companionTypeId];
                checkPrivateDepLeak(cmeta.ownerModule, expr.name, expr.loc, m_currentFile);
                if (cmeta.isDep && cmeta.depSingletonGetFuncId != INVALID_LIR_ID) {
                    out->kind = HirExpr::Kind::Call;
                    out->symbolId = cmeta.depSingletonGetFuncId;
                } else {
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = cmeta.singletonId;
                }
                out->type = tmeta.companionTypeId;
                return out;
            }
        }
        diagError(m_currentFile, expr.loc, "type '" + expr.name + "' does not have a companion object");
        out->kind = HirExpr::Kind::LocalRef;
        out->type = m_types.invalidType();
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

std::unique_ptr<HirExpr> TypeChecker::checkMemberAccessExpr(const AstExpr& expr) {
    // 检查数值边界常量、嵌套类型单例路径与 enum 限定无参变体 Outer.Color.Red
    if (expr.object) {
        std::string prefixPath;
        const AstExpr* curPath = expr.object.get();
        while (curPath != nullptr) {
            if (curPath->kind == AstExpr::Kind::Ident) {
                prefixPath = curPath->name + (prefixPath.empty() ? "" : "." + prefixPath);
                break;
            }
            if (curPath->kind == AstExpr::Kind::MemberAccess) {
                prefixPath = curPath->name + (prefixPath.empty() ? "" : "." + prefixPath);
                curPath = curPath->object.get();
            } else {
                prefixPath.clear();
                break;
            }
        }
        if (!prefixPath.empty()) {
            size_t dotPos = prefixPath.find('.');
            std::string rootName = (dotPos == std::string::npos) ? prefixPath : prefixPath.substr(0, dotPos);
            bool shadowed = (lookupLocal(rootName) != nullptr || lookupGlobal(rootName) != nullptr);
            if (!shadowed) {
                if (dotPos == std::string::npos) {
                    ConstVal cv;
                    if (lookupBoundaryConstant(prefixPath, expr.name, cv)) {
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
                TypeId outerTid = lookupNamedType(prefixPath);
                if (outerTid != INVALID_TYPE_ID) {
                    // object / companion 上的 const val 直接编译期折叠，不触发单例初始化
                    {
                        TypeId constObjTid = INVALID_TYPE_ID;
                        if (m_types.get(outerTid).kind == TypeKind::Interface) {
                            const auto& im = m_interfaces[outerTid];
                            if (m_types.isValid(im.companionTypeId)) {
                                constObjTid = im.companionTypeId;
                            }
                        } else {
                            auto sit = m_structs.find(outerTid);
                            if (sit != m_structs.end()) {
                                if (sit->second.isSingleton) {
                                    constObjTid = outerTid;
                                } else if (m_types.isValid(sit->second.companionTypeId)) {
                                    constObjTid = sit->second.companionTypeId;
                                }
                            }
                        }
                        if (constObjTid != INVALID_TYPE_ID) {
                            const auto& cmeta = m_structs[constObjTid];
                            auto pit = cmeta.props.find(expr.name);
                            if (pit != cmeta.props.end() && pit->second.isConst) {
                                const auto& pm = pit->second;
                                const FileScope* curFs = currentFileScope();
                                std::string curMod = (curFs != nullptr) ? curFs->moduleName : m_moduleName;
                                std::string ownerMod = cmeta.ownerModule.empty() ? m_moduleName : cmeta.ownerModule;
                                if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(constObjTid)) {
                                    diagError(m_currentFile, expr.loc, "cannot access private property '" + expr.name + "' on type '" + m_types.nameOf(constObjTid) + "'");
                                } else if (pm.visibility == AstVisibility::Internal && ownerMod != curMod && !(pm.isPublishedApi && (m_state.inPublicInline || m_inGenericInstantiation))) {
                                    diagError(m_currentFile, expr.loc, "cannot access internal property '" + expr.name + "' on type '" + m_types.nameOf(constObjTid) + "'");
                                }
                                checkPrivateDepLeak(cmeta.ownerModule, expr.name, expr.loc, m_currentFile);
                                checkPublicInlineAccess(pm.visibility, pm.isPublishedApi, expr.name, expr.loc);
                                if (pm.hasConstVal) {
                                    if ((!m_proof || m_collectTemplate) && !pm.constContractKey.empty()) {
                                        m_globalFacts[&expr] = cmeta.ownerModule + "|" + pm.constContractKey + "=" + std::to_string(computeConstValHash(pm.constVal));
                                    }
                                    return makeConstValExpr(pm.constVal, expr.loc, cmeta.ownerModule, pm.constContractKey);
                                }
                                auto err = std::make_unique<HirExpr>();
                                err->kind = HirExpr::Kind::UnitLit;
                                err->loc = expr.loc;
                                err->type = m_types.invalidType();
                                return err;
                            }
                        }
                    }
                    if (m_types.get(outerTid).kind == TypeKind::Enum) {
                        const auto& emeta = m_structs[outerTid];
                        auto vit = emeta.enumVariantByName.find(expr.name);
                        if (vit != emeta.enumVariantByName.end()) {
                            uint32_t vIdx = vit->second;
                            const auto& vm = emeta.enumVariants[vIdx];
                            auto out = std::make_unique<HirExpr>();
                            out->kind = HirExpr::Kind::EnumConstruct;
                            out->loc = expr.loc;
                            out->type = outerTid;
                            out->enumVariantIndex = vIdx;
                            if (vm.hasPayload) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + prefixPath + "." + expr.name + "' requires constructor arguments");
                            }
                            return out;
                        }
                        if (expr.name == "entries" && !m_types.get(outerTid).isPayloadEnum) {
                            TypeId arrListTid = instantiateGenericType("ArrayList", {outerTid}, expr.loc, m_currentFile);
                            TypeId listIfaceTid = instantiateGenericType("List", {outerTid}, expr.loc, m_currentFile);
                            if (m_types.isValid(arrListTid)) {
                                TypeId canonArr = m_types.canonicalOf(arrListTid);
                                const auto& ameta = m_structs[canonArr];
                                uint32_t addFn = INVALID_LIR_ID;
                                auto ait = ameta.methodOverloads.find("add");
                                if (ait != ameta.methodOverloads.end()) {
                                    for (uint32_t mid : ait->second) {
                                        if (m_funcSigs[mid].paramTypes.size() == 2) {
                                            addFn = mid;
                                            break;
                                        }
                                    }
                                }
                                if (ameta.primaryCtorFuncId != INVALID_LIR_ID && addFn != INVALID_LIR_ID) {
                                    TypeId retT = m_types.isValid(listIfaceTid) ? listIfaceTid : arrListTid;
                                    auto blk = std::make_unique<HirExpr>();
                                    blk->kind = HirExpr::Kind::Block;
                                    blk->loc = expr.loc;
                                    blk->type = retT;
                                    blk->symType = m_symTypeActive ? independentConcreteSym(retT) : INVALID_SYM_TYPE_ID;
                                    uint32_t lid = allocLocalId();
                                    auto ctor = std::make_unique<HirExpr>();
                                    ctor->kind = HirExpr::Kind::Call;
                                    ctor->loc = expr.loc;
                                    ctor->symbolId = ameta.primaryCtorFuncId;
                                    ctor->type = arrListTid;
                                    const auto& csig = m_funcSigs[ameta.primaryCtorFuncId];
                                    ctor->callArgs = checkAndOrderCallArgs({}, csig.paramTypes, csig.paramNames, csig.paramDefaults, 0, nullptr, &csig);
                                    auto vd = std::make_unique<HirStmt>();
                                    vd->kind = HirStmt::Kind::VarDecl;
                                    vd->loc = expr.loc;
                                    vd->varId = lid;
                                    vd->varName = "__enum_entries";
                                    vd->varType = arrListTid;
                                    vd->isVal = true;
                                    vd->value = std::move(ctor);
                                    blk->stmts.push_back(std::move(vd));
                                    for (uint32_t vi = 0; vi < static_cast<uint32_t>(emeta.enumVariants.size()); ++vi) {
                                        auto ev = std::make_unique<HirExpr>();
                                        ev->kind = HirExpr::Kind::EnumConstruct;
                                        ev->loc = expr.loc;
                                        ev->type = outerTid;
                                        ev->enumVariantIndex = vi;
                                        auto addCall = std::make_unique<HirExpr>();
                                        addCall->kind = HirExpr::Kind::MethodCall;
                                        addCall->loc = expr.loc;
                                        addCall->symbolId = addFn;
                                        addCall->type = m_funcSigs[addFn].returnType;
                                        auto lr = std::make_unique<HirExpr>();
                                        lr->kind = HirExpr::Kind::LocalRef;
                                        lr->loc = expr.loc;
                                        lr->symbolId = lid;
                                        lr->type = arrListTid;
                                        addCall->object = std::move(lr);
                                        addCall->callArgs.push_back(HirCallArgInit{1u, std::move(ev)});
                                        auto st = std::make_unique<HirStmt>();
                                        st->kind = HirStmt::Kind::Expr;
                                        st->loc = expr.loc;
                                        st->expr = std::move(addCall);
                                        blk->stmts.push_back(std::move(st));
                                    }
                                    auto tr = std::make_unique<HirExpr>();
                                    tr->kind = HirExpr::Kind::LocalRef;
                                    tr->loc = expr.loc;
                                    tr->symbolId = lid;
                                    tr->type = arrListTid;
                                    blk->tailExpr = wrapUncheckedRefCastIfNeeded(std::move(tr), retT);
                                    return blk;
                                }
                            }
                        }
                    }
                    TypeId nestedTid = INVALID_TYPE_ID;
                    if (m_types.get(outerTid).kind == TypeKind::Interface) {
                        auto nit = m_interfaces[outerTid].nestedTypes.find(expr.name);
                        if (nit != m_interfaces[outerTid].nestedTypes.end()) {
                            nestedTid = nit->second;
                        }
                    } else {
                        auto nit = m_structs[outerTid].nestedTypes.find(expr.name);
                        if (nit != m_structs[outerTid].nestedTypes.end()) {
                            nestedTid = nit->second;
                        }
                    }
                    if (nestedTid != INVALID_TYPE_ID) {
                        auto out = std::make_unique<HirExpr>();
                        out->loc = expr.loc;
                        if (m_types.get(nestedTid).kind == TypeKind::Interface) {
                            const auto& im = m_interfaces[nestedTid];
                            if (m_types.isValid(im.companionTypeId)) {
                                out->kind = HirExpr::Kind::GetSingleton;
                                out->symbolId = m_structs[im.companionTypeId].singletonId;
                                out->type = im.companionTypeId;
                                return out;
                            }
                        } else {
                            const auto& nm = m_structs[nestedTid];
                            if (nm.isSingleton) {
                                out->kind = HirExpr::Kind::GetSingleton;
                                out->symbolId = nm.singletonId;
                                out->type = nestedTid;
                                return out;
                            }
                            if (m_types.isValid(nm.companionTypeId)) {
                                out->kind = HirExpr::Kind::GetSingleton;
                                out->symbolId = m_structs[nm.companionTypeId].singletonId;
                                out->type = nm.companionTypeId;
                                return out;
                            }
                        }
                        diagError(m_currentFile, expr.loc, "type '" + prefixPath + "." + expr.name + "' does not have a companion object");
                        out->type = m_types.invalidType();
                        return out;
                    }
                }
            }
        }
    }

    auto objHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
    return checkMemberAccessOnExpr(expr.loc, expr.name, std::move(objHir));
}

std::unique_ptr<HirExpr> TypeChecker::checkSafeMemberAccessExpr(const AstExpr& expr) {
    auto recv = checkExpr(*expr.object, INVALID_TYPE_ID, false);
    TypeId recvType = recv->type;
    if (!m_types.isValid(recvType)) {
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    if (recvType == m_types.nothingType()) {
        return recv;
    }
    if (recvType == m_types.nullableNothingType()) {
        diagError(m_currentFile, expr.loc, "cannot safely access member '" + expr.name + "' on 'Nothing?'");
        auto err = std::make_unique<HirExpr>();
        err->loc = expr.loc;
        err->type = m_types.invalidType();
        return err;
    }
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    bool isResultRecv = extractResultTypes(recvType, resOkT, resErrT);
    TypeId unwrapped = isResultRecv ? resOkT : m_types.unwrapNullable(recvType);
    const SymTypeId tmpSym = safeReceiverSymType(*recv, isResultRecv);
    const SymTypeId resultErrSym = m_symTypeActive && isResultRecv ? resultErrSymType(*recv) : INVALID_SYM_TYPE_ID;
    uint32_t tmpId = allocLocalId();
    auto tmpRef = std::make_unique<HirExpr>();
    tmpRef->kind = HirExpr::Kind::LocalRef;
    tmpRef->loc = expr.object->loc;
    tmpRef->type = unwrapped;
    tmpRef->symType = tmpSym;
    tmpRef->symbolId = tmpId;

    auto action = checkMemberAccessOnExpr(expr.loc, expr.name, std::move(tmpRef));
    const SymTypeId actSym = m_symTypeActive ? symTypeOf(*action) : INVALID_SYM_TYPE_ID;
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::SafeMemberAccess;
    out->loc = expr.loc;
    out->safeTempLocalId = tmpId;
    out->object = std::move(recv);
    TypeId actType = action->type;
    out->safeAction = std::move(action);
    if (!m_types.isValid(actType)) {
        out->type = m_types.invalidType();
    } else if (isResultRecv) {
        TypeId innerOk = INVALID_TYPE_ID;
        TypeId innerErr = INVALID_TYPE_ID;
        if (extractResultTypes(actType, innerOk, innerErr) && innerErr == resErrT) {
            out->type = actType;
            if (m_symTypeActive) {
                out->symType = actSym;
            }
        } else {
            out->type = instantiateGenericType("Result", {actType, resErrT}, expr.loc, m_currentFile);
            if (m_symTypeActive) {
                out->symType = m_symTypes.internGeneric("std.Result", {actSym, resultErrSym});
            }
        }
    } else if (actType == m_types.nothingType()) {
        out->type = m_types.nullableNothingType();
        if (m_symTypeActive) {
            out->symType = concreteSym(out->type);
        }
    } else {
        out->type = m_types.isNullable(actType) ? actType : m_types.internNullable(actType);
        if (m_symTypeActive) {
            out->symType = m_symTypes.internNullable(actSym);
        }
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkIndexAccessExpr(const AstExpr& expr) {
    auto objHir = checkExpr(*expr.object, INVALID_TYPE_ID, false);
    std::vector<const AstExpr*> rawIdxAsts;
    if (!expr.indexArgs.empty()) {
        for (const auto& ia : expr.indexArgs) {
            rawIdxAsts.push_back(ia.get());
        }
    } else if (expr.indexExpr) {
        rawIdxAsts.push_back(expr.indexExpr.get());
    }
    if (m_types.isValid(objHir->type) && m_types.get(objHir->type).kind == TypeKind::InlineArray) {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::IndexAccess;
        out->loc = expr.loc;
        if (rawIdxAsts.size() != 1) {
            diagError(m_currentFile, expr.loc, "InlineArray indexing expects 1 index");
            out->type = m_types.invalidType();
            return out;
        }
        auto idxHir = checkExpr(*rawIdxAsts[0], m_types.intType(), false);
        if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
            diagError(m_currentFile, rawIdxAsts[0]->loc, "index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
        }
        out->type = m_types.get(objHir->type).elemType;
        if (m_symTypeActive) {
            out->symType = elemSymType(symTypeOf(*objHir));
        }
        out->object = std::move(objHir);
        out->indexExpr = std::move(idxHir);
        return out;
    }
    if (m_types.isValid(objHir->type) && (m_types.get(objHir->type).kind == TypeKind::RawArray || (m_types.get(objHir->type).kind == TypeKind::Class && m_types.get(objHir->type).isBuiltinArray))) {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::RawArrayGet;
        out->loc = expr.loc;
        if (rawIdxAsts.size() != 1) {
            diagError(m_currentFile, expr.loc, "array indexing expects 1 index");
            out->type = m_types.invalidType();
            return out;
        }
        auto idxHir = checkExpr(*rawIdxAsts[0], m_types.intType(), false);
        if (m_types.isValid(idxHir->type) && idxHir->type != m_types.intType() && idxHir->type != m_types.nothingType()) {
            diagError(m_currentFile, rawIdxAsts[0]->loc, "index must have type 'Int', got '" + m_types.nameOf(idxHir->type) + "'");
        }
        const bool isBuiltinArr = (m_types.get(objHir->type).kind == TypeKind::Class);
        TypeId physElem = m_types.get(objHir->type).elemType;
        TypeId logElem = isBuiltinArr ? m_types.builtinArrayElemType(objHir->type) : physElem;
        out->type = physElem;
        if (m_symTypeActive) {
            out->symType = elemSymType(symTypeOf(*objHir));
        }
        out->object = std::move(objHir);
        out->indexExpr = std::move(idxHir);
        return wrapUncheckedRefCastIfNeeded(std::move(out), logElem);
    }
    std::vector<std::unique_ptr<HirExpr>> idxHirs;
    std::vector<TypeId> idxTypes;
    for (const AstExpr* ia : rawIdxAsts) {
        auto h = checkExpr(*ia, INVALID_TYPE_ID, false);
        idxTypes.push_back(h->type);
        idxHirs.push_back(std::move(h));
    }
    OperatorMatch getM = lookupOperatorMethod(objHir->type, "get", idxTypes, false);
    if (getM.found) {
        auto out = std::make_unique<HirExpr>();
        out->kind = getM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
        out->loc = expr.loc;
        out->type = getM.returnType;
        if (m_symTypeActive) {
            out->symType = operatorResultSymType(getM, symTypeOf(*objHir));
        }
        out->object = std::move(objHir);
        if (getM.isVirtual) {
            out->vcallIfaceHash = getM.ifaceHash;
            out->vcallSlotIdx = getM.slotIdx;
        } else {
            out->symbolId = getM.funcId;
        }
        size_t pOff = getM.isVirtual ? 0u : 1u;
        for (size_t i = 0; i < idxHirs.size(); ++i) {
            TypeId pt = (pOff + i < getM.paramTypes.size()) ? getM.paramTypes[pOff + i] : idxHirs[i]->type;
            out->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pOff + i), coerceExprToType(std::move(idxHirs[i]), pt, rawIdxAsts[i]->loc, nullptr)});
        }
        return out;
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::IndexAccess;
    out->loc = expr.loc;
    if (m_types.isValid(objHir->type)) {
        diagError(m_currentFile, expr.loc, "indexing is not supported on type '" + m_types.nameOf(objHir->type) + "'");
    }
    out->type = m_types.invalidType();
    out->object = std::move(objHir);
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkUnaryExpr(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Unary;
    out->loc = expr.loc;
    out->unaryOp = expr.unaryOp;
    TypeId operandExpected = (expr.unaryOp == UnaryOp::Not) ? m_types.booleanType() : expectedType;
    out->operand = checkExpr(*expr.operand, operandExpected, false);
    TypeId opType = out->operand->type;
    if (expr.unaryOp == UnaryOp::Not) {
        if (m_types.isValid(opType) && opType != m_types.booleanType() && opType != m_types.nothingType()) {
            OperatorMatch opM = lookupOperatorMethod(opType, "not", {}, false);
            if (opM.found) {
                auto call = std::make_unique<HirExpr>();
                call->kind = opM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                call->loc = expr.loc;
                call->type = opM.returnType;
                call->object = std::move(out->operand);
                if (opM.isVirtual) {
                    call->vcallIfaceHash = opM.ifaceHash;
                    call->vcallSlotIdx = opM.slotIdx;
                } else {
                    call->symbolId = opM.funcId;
                }
                return call;
            }
            diagError(m_currentFile, expr.loc, "operator '!' cannot be applied to '" + m_types.nameOf(opType) + "'");
        }
        out->type = m_types.booleanType();
    } else {
        if (m_types.isValid(opType)) {
            if (!m_types.isNumeric(opType) || m_types.isUnsignedInt(opType)) {
                std::string opName = (expr.unaryOp == UnaryOp::Plus) ? "unaryPlus" : "unaryMinus";
                OperatorMatch opM = lookupOperatorMethod(opType, opName, {}, false);
                if (opM.found) {
                    auto call = std::make_unique<HirExpr>();
                    call->kind = opM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                    call->loc = expr.loc;
                    call->type = opM.returnType;
                    call->object = std::move(out->operand);
                    if (opM.isVirtual) {
                        call->vcallIfaceHash = opM.ifaceHash;
                        call->vcallSlotIdx = opM.slotIdx;
                    } else {
                        call->symbolId = opM.funcId;
                    }
                    return call;
                }
                diagError(m_currentFile, expr.loc, "unary arithmetic operator cannot be applied to '" + m_types.nameOf(opType) + "'");
            }
        }
        out->type = opType;
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkNullAssertExpr(const AstExpr& expr) {
    auto operand = checkExpr(*expr.operand, INVALID_TYPE_ID, false);
    TypeId opType = operand->type;
    if (!m_types.isValid(opType) || opType == m_types.nothingType()) {
        return operand;
    }
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    if (extractResultTypes(opType, resOkT, resErrT)) {
        SymTypeId opSym = operand ? operand->symType : INVALID_SYM_TYPE_ID;
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::NullAssert;
        out->loc = expr.loc;
        out->type = resOkT;
        if (m_symTypeActive) {
            SymTypeId ru = m_symTypes.isValid(opSym) ? m_symTypes.unwrapNullable(opSym) : INVALID_SYM_TYPE_ID;
            out->symType = (m_symTypes.isValid(ru) && m_symTypes.get(ru).kind == SymTypeKind::Generic && !m_symTypes.get(ru).args.empty()) ? m_symTypes.get(ru).args[0] : m_symTypes.unknown();
        }
        out->operand = std::move(operand);
        return out;
    }
    if (!m_types.isNullable(opType)) {
        // 本实例无需检查，但来源须与可空实例一致
        if (m_symTypeActive) {
            operand->symType = m_symTypes.nonNull(symTypeOf(*operand));
        }
        return operand;
    }
    SymTypeId opSym = operand ? operand->symType : INVALID_SYM_TYPE_ID;
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::NullAssert;
    out->loc = expr.loc;
    out->type = m_types.unwrapNullable(opType);
    if (m_symTypeActive) {
        out->symType = m_symTypes.isValid(opSym) ? m_symTypes.nonNull(opSym) : m_symTypes.unknown();
    }
    out->operand = std::move(operand);
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkPropagateExpr(const AstExpr& expr) {
    auto operand = checkExpr(*expr.operand, INVALID_TYPE_ID, false);
    TypeId opType = operand->type;
    if (!m_types.isValid(opType)) {
        return operand;
    }
    TypeId resOkT = INVALID_TYPE_ID;
    TypeId resErrT = INVALID_TYPE_ID;
    bool isResultOp = extractResultTypes(opType, resOkT, resErrT);
    if (!isResultOp && !m_types.isNullable(opType)) {
        diagError(m_currentFile, expr.loc, "postfix '?' requires a nullable or Result<T, E> operand, got '" + m_types.nameOf(opType) + "'");
        return operand;
    }
    if (m_state.deferDepth > 0) {
        diagError(m_currentFile, expr.loc, "postfix '?' cannot be used inside 'defer'");
    }
    bool directlyInLambda = !m_state.captureBarriers.empty() && m_state.captureBarriers.back().kind == CaptureBarrierKind::Lambda;
    bool isNonLocalProp = false;
    TypeId propRetType = m_state.currentReturnType;
    bool directlyInUnannotatedLambda = false;
    auto isCompatiblePropRet = [&](TypeId retT) -> bool {
        if (!m_types.isValid(retT)) {
            return false;
        }
        if (isResultOp) {
            TypeId rok = INVALID_TYPE_ID;
            TypeId rerr = INVALID_TYPE_ID;
            return extractResultTypes(retT, rok, rerr) && rerr == resErrT;
        }
        return m_types.isNullable(retT);
    };
    if (directlyInLambda) {
        bool canPenetrate = true;
        bool hitCrossinline = false;
        TypeId penetratedRet = m_state.currentReturnType;
        for (size_t bi = m_state.captureBarriers.size(); bi > 0; --bi) {
            const auto& cb = m_state.captureBarriers[bi - 1];
            if (cb.kind != CaptureBarrierKind::Lambda) {
                break;
            }
            const auto& lctx = m_state.activeLambdas[cb.ctxIndex];
            if (!lctx.isInlineLambda) {
                canPenetrate = false;
                break;
            }
            if (lctx.isCrossinline) {
                hitCrossinline = true;
                canPenetrate = false;
                break;
            }
            penetratedRet = lctx.outerReturnType;
        }
        if (canPenetrate) {
            isNonLocalProp = true;
            propRetType = penetratedRet;
        } else if (hitCrossinline) {
            if (!isCompatiblePropRet(m_state.currentReturnType)) {
                diagError(m_currentFile, expr.loc, "postfix '?' cannot perform a non-local return across a 'crossinline' lambda");
            }
        } else {
            directlyInUnannotatedLambda = !m_state.inGlobalInit && !m_types.isValid(m_state.currentReturnType) && !m_state.activeLambdas.back().hasExpectedReturn;
        }
    }
    if (directlyInUnannotatedLambda) {
        propRetType = isResultOp ? opType : m_types.nullableNothingType();
        m_state.activeLambdas.back().labeledReturnTypes.push_back(propRetType);
        if (m_symTypeActive) {
            m_state.activeLambdas.back().returnValueSyms.push_back(isResultOp ? symTypeOf(*operand) : concreteSym(propRetType));
        }
    } else if (m_state.inGlobalInit || !isCompatiblePropRet(propRetType)) {
        if (!directlyInLambda || isNonLocalProp || !m_state.activeLambdas.back().isCrossinline) {
            if (isResultOp) {
                diagError(m_currentFile, expr.loc, "postfix '?' on 'Result<T, " + m_types.nameOf(resErrT) + ">' requires enclosing function to return 'Result<U, " + m_types.nameOf(resErrT) + ">'");
            } else {
                diagError(m_currentFile, expr.loc, "postfix '?' requires enclosing function to have a nullable return type");
            }
        }
    }
    SymTypeId opSym = operand ? operand->symType : INVALID_SYM_TYPE_ID;
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Propagate;
    out->loc = expr.loc;
    out->type = isResultOp ? resOkT : m_types.unwrapNullable(opType);
    if (m_symTypeActive) {
        SymTypeId ru = m_symTypes.isValid(opSym) ? m_symTypes.unwrapNullable(opSym) : INVALID_SYM_TYPE_ID;
        if (isResultOp) {
            out->symType = (m_symTypes.isValid(ru) && m_symTypes.get(ru).kind == SymTypeKind::Generic && !m_symTypes.get(ru).args.empty()) ? m_symTypes.get(ru).args[0] : m_symTypes.unknown();
        } else {
            out->symType = m_symTypes.isValid(opSym) ? m_symTypes.nonNull(opSym) : m_symTypes.unknown();
        }
    }
    out->castTargetType = propRetType;
    out->isNonLocalReturn = isNonLocalProp;
    out->operand = std::move(operand);
    if (directlyInUnannotatedLambda) {
        m_state.activeLambdas.back().propagateExprs.push_back(out.get());
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkTypeCheckExpr(const AstExpr& expr) {
    const AstExpr* targetOperand = expr.lhs ? expr.lhs.get() : expr.operand.get();
    auto lhs = checkExpr(*targetOperand, INVALID_TYPE_ID, false);
    TypeId targetT = INVALID_TYPE_ID;
    int32_t varOrd = -1;
    bool asVariant = false;
    HirGenericArgBinding wb;
    if (resolveTypeOrEnumVariant(expr.targetType, lhs->type, m_currentFile, targetT, varOrd, asVariant)) {
        if (varOrd < 0 && !asVariant) {
            if (m_collectDemandBindings) {
                wb = classifySymbolicType(targetT);
                m_symExprCheckBindings[&expr] = wb;
            } else if (auto sit = m_symExprCheckBindings.find(&expr); sit != m_symExprCheckBindings.end()) {
                wb = sit->second;
            } else {
                wb = classifyCurrentFuncTypeName(expr.targetType);
            }
        }
        checkTypeCheckAndCastTargetAllowed(targetT, expr.loc, expr.isNegatedCheck ? "!is" : "is");
        if (varOrd < 0 && !canInferSharedGenericTargetFromStatic(lhs->type, targetT)) {
            diagError(m_currentFile, expr.loc, "cannot check for instance of erased generic type '" + m_types.nameOf(targetT) + "'; type arguments cannot be inferred from static type '" + m_types.nameOf(lhs->type) + "'");
        } else if (!checkStaticTypeRelation(lhs->type, targetT, varOrd)) {
            if (m_inGenericInstantiation) {
                bool keepForRefWitness = varOrd < 0 && wb.callerTypeParamIndex >= 0 && (m_types.isReference(lhs->type) || lhs->type == m_types.nullableNothingType()) && m_types.isReference(targetT);
                if (!keepForRefWitness) {
                    auto folded = std::make_unique<HirExpr>();
                    folded->kind = HirExpr::Kind::BoolLit;
                    folded->loc = expr.loc;
                    folded->type = m_types.booleanType();
                    folded->boolValue = expr.isNegatedCheck;
                    return folded;
                }
            } else {
                diagError(m_currentFile, expr.loc, "incompatible type check: '" + m_types.nameOf(lhs->type) + "' can never be '" + expr.targetType.name + "'");
            }
        }
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::TypeCheck;
    out->loc = expr.loc;
    out->type = m_types.booleanType();
    out->object = std::move(lhs);
    out->castTargetType = targetT;
    out->castTargetSym = checkTargetSymType(expr.targetType, targetT, varOrd >= 0 || asVariant);
    out->checkEnumVariantOrdinal = varOrd;
    out->isNegatedCheck = expr.isNegatedCheck;
    if (varOrd < 0 && wb.callerTypeParamIndex >= 0) {
        out->witnessTypeParamIndex = wb.callerTypeParamIndex;
        out->witnessSiteNullable = wb.derivedNullable;
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkTypeCastExpr(const AstExpr& expr) {
    const AstExpr* targetOperand = expr.lhs ? expr.lhs.get() : expr.operand.get();
    auto lhs = checkExpr(*targetOperand, INVALID_TYPE_ID, false);
    TypeId targetT = INVALID_TYPE_ID;
    int32_t varOrd = -1;
    bool asVariant = false;
    HirGenericArgBinding wb;
    if (resolveTypeOrEnumVariant(expr.targetType, lhs->type, m_currentFile, targetT, varOrd, asVariant)) {
        if (!asVariant) {
            if (m_collectDemandBindings) {
                wb = classifySymbolicType(targetT);
                m_symExprCheckBindings[&expr] = wb;
            } else if (auto sit = m_symExprCheckBindings.find(&expr); sit != m_symExprCheckBindings.end()) {
                wb = sit->second;
            } else {
                wb = classifyCurrentFuncTypeName(expr.targetType);
            }
        }
        checkTypeCheckAndCastTargetAllowed(targetT, expr.loc, expr.isSafeCast ? "as?" : "as");
        if (asVariant) {
            diagError(m_currentFile, expr.loc, "enum variant '" + expr.targetType.name + "' is not a standalone type and cannot be used with 'as'/'as?'; use 'is' or 'when' instead");
            targetT = INVALID_TYPE_ID;
        } else if (!canInferSharedGenericTargetFromStatic(lhs->type, targetT)) {
            diagError(m_currentFile, expr.loc, "cannot cast to erased generic type '" + m_types.nameOf(targetT) + "'; type arguments cannot be inferred from static type '" + m_types.nameOf(lhs->type) + "'");
        } else if (!checkStaticTypeRelation(lhs->type, targetT, -1)) {
            diagError(m_currentFile, expr.loc, "impossible cast from '" + m_types.nameOf(lhs->type) + "' to '" + m_types.nameOf(targetT) + "'");
        }
    }
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::TypeCast;
    out->loc = expr.loc;
    out->object = std::move(lhs);
    out->castTargetType = targetT;
    out->isSafeCast = expr.isSafeCast;
    if (!asVariant && wb.callerTypeParamIndex >= 0) {
        out->witnessTypeParamIndex = wb.callerTypeParamIndex;
        out->witnessSiteNullable = wb.derivedNullable;
    }
    if (!m_types.isValid(targetT)) {
        out->type = m_types.invalidType();
    } else if (expr.isSafeCast) {
        out->type = m_types.isNullable(targetT) ? targetT : m_types.internNullable(targetT);
    } else {
        out->type = targetT;
    }
    if (m_symTypeActive && m_types.isValid(out->type) && !asVariant) {
        SymTypeId tSym = resolveSymTypeName(expr.targetType, m_currentFile);
        if (m_symTypes.isValid(tSym)) {
            out->symType = expr.isSafeCast ? m_symTypes.internNullable(tSym) : tSym;
        } else {
            out->symType = m_symTypes.unknown();
        }
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkBinaryExpr(const AstExpr& expr, TypeId expectedType) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Binary;
    out->loc = expr.loc;

    // 空合并运算符 ?:（支持 T? 与 Result<T, E>）
    if (expr.binaryOp == BinaryOp::Elvis) {
        TypeId lhsExp = INVALID_TYPE_ID;
        const SymTypeId expectedSym = m_state.expectedSym;
        auto lhsHir = checkExpr(*expr.lhs, lhsExp, false);
        TypeId lt = lhsHir->type;
        TypeId resOkT = INVALID_TYPE_ID;
        TypeId resErrT = INVALID_TYPE_ID;
        bool isResultLhs = extractResultTypes(lt, resOkT, resErrT);
        TypeId unwrappedLhs = isResultLhs ? resOkT : (m_types.isValid(lt) ? m_types.unwrapNullable(lt) : INVALID_TYPE_ID);
        TypeId rhsExp = m_types.isValid(expectedType) ? expectedType : unwrappedLhs;
        const SymTypeId unwrappedLhsSym = safeReceiverSymType(*lhsHir, isResultLhs);
        auto rhsHir = checkExpr(*expr.rhs, rhsExp, false, m_types.isValid(expectedType) ? expectedSym : unwrappedLhsSym);
        TypeId rt = rhsHir->type;
        TypeId resType = m_types.invalidType();
        if (m_types.isValid(lt) && m_types.isValid(rt)) {
            if (lt == m_types.nothingType()) {
                resType = lt;
            } else if (lt == m_types.nullableNothingType()) {
                resType = rt;
            } else if (rt == m_types.nothingType()) {
                resType = unwrappedLhs;
            } else {
                resType = commonBranchType(unwrappedLhs, rt);
                if (!m_types.isValid(resType)) {
                    diagError(m_currentFile, expr.loc, "incompatible types in '?:' operator: '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
                }
            }
        }
        SymTypeId resSym = INVALID_SYM_TYPE_ID;
        if (m_symTypeActive) {
            const SymTypeId rhsSym = symTypeOf(*rhsHir);
            if (lt == m_types.nothingType() || rt == m_types.nothingType()) {
                resSym = unwrappedLhsSym;
            } else {
                resSym = lt == m_types.nullableNothingType() ? rhsSym : commonBranchSymType(unwrappedLhsSym, rhsSym, resType);
            }
        }
        rhsHir = coerceExprToType(std::move(rhsHir), resType, expr.rhs->loc, nullptr);
        out->kind = HirExpr::Kind::Elvis;
        out->object = std::move(lhsHir);
        out->fallbackExpr = std::move(rhsHir);
        out->type = resType;
        if (m_symTypeActive) {
            out->symType = m_symTypes.isValid(resSym) ? resSym : m_symTypes.unknown();
        }
        return out;
    }

    // 短路逻辑运算符（含左右侧智能转换流传播）
    if (expr.binaryOp == BinaryOp::And || expr.binaryOp == BinaryOp::Or) {
        out->binaryOp = (expr.binaryOp == BinaryOp::And) ? HirBinaryOp::And : HirBinaryOp::Or;
        out->lhs = checkExpr(*expr.lhs, m_types.booleanType(), false);
        SmartCastEnv savedEnv = m_state.smartCasts;
        ConditionFacts cf = extractConditionFacts(out->lhs.get(), savedEnv);
        m_state.smartCasts = (expr.binaryOp == BinaryOp::And) ? std::move(cf.whenTrue) : std::move(cf.whenFalse);
        out->rhs = checkExpr(*expr.rhs, m_types.booleanType(), false);
        m_state.smartCasts = std::move(savedEnv);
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
        TypeId expRhs = (m_types.isValid(lt) && (m_types.isInteger(lt) || lt == m_types.charType())) ? m_types.internRange(lt) : INVALID_TYPE_ID;
        out->rhs = checkExpr(*expr.rhs, expRhs, false);
        TypeId rt = out->rhs->type;
        if (m_types.isValid(rt)) {
            TypeKind rk = m_types.get(rt).kind;
            if (rk == TypeKind::Range || rk == TypeKind::InlineArray) {
                if (m_types.isValid(lt) && m_types.get(rt).elemType != lt && lt != m_types.nothingType()) {
                    diagError(m_currentFile, expr.loc, "incompatible types for 'in' operator: '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
                }
                out->binaryOp = (expr.binaryOp == BinaryOp::In) ? HirBinaryOp::RangeIn : HirBinaryOp::RangeNotIn;
                out->type = m_types.booleanType();
                return out;
            }
            OperatorMatch opM = lookupOperatorMethod(rt, "contains", {lt}, false);
            if (opM.found && opM.returnType == m_types.booleanType()) {
                auto call = std::make_unique<HirExpr>();
                call->kind = opM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                call->loc = expr.loc;
                call->type = m_types.booleanType();
                call->object = std::move(out->rhs);
                size_t pOff = opM.isVirtual ? 0u : 1u;
                if (opM.isVirtual) {
                    call->vcallIfaceHash = opM.ifaceHash;
                    call->vcallSlotIdx = opM.slotIdx;
                } else {
                    call->symbolId = opM.funcId;
                }
                TypeId pt = (pOff < opM.paramTypes.size()) ? opM.paramTypes[pOff] : lt;
                call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pOff), coerceExprToType(std::move(out->lhs), pt, expr.lhs->loc, nullptr)});
                if (expr.binaryOp == BinaryOp::NotIn) {
                    auto neg = std::make_unique<HirExpr>();
                    neg->kind = HirExpr::Kind::Unary;
                    neg->loc = expr.loc;
                    neg->unaryOp = UnaryOp::Not;
                    neg->type = m_types.booleanType();
                    neg->operand = std::move(call);
                    return neg;
                }
                return call;
            }
            diagError(m_currentFile, expr.loc, "incompatible types for 'in' operator: '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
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
            TypeKind ruk = m_types.get(m_types.unwrapNullable(rt)).kind;
            if (ruk == TypeKind::AnyRef || ruk == TypeKind::Interface || ruk == TypeKind::Function) {
                toStr->kind = HirExpr::Kind::AnyToString;
            } else {
                toStr->kind = HirExpr::Kind::ToString;
            }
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
        if ((expr.infixName == "and" || expr.infixName == "or" || expr.infixName == "xor") && m_types.isValid(lt) && m_types.isInteger(lt)) {
            if (m_types.isValid(rt) && lt != rt && rt != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "bitwise operator operands must have the same type, got '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            out->binaryOp = (expr.infixName == "and") ? HirBinaryOp::BitAnd : (expr.infixName == "or" ? HirBinaryOp::BitOr : HirBinaryOp::BitXor);
            out->type = lt;
            return out;
        }
        OperatorMatch infM = lookupInfixMethod(lt, expr.infixName, rt);
        if (infM.found) {
            if (infM.isMemberExt) {
                if (isReceiverBlockedByDslMarker(infM.dispatchThisIdx)) {
                    const auto& tctx = m_state.enclosingThisStack[infM.dispatchThisIdx];
                    diagError(m_currentFile, expr.loc,
                              "implicit access to member extension infix function '" + expr.infixName + "' on outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                }
                auto call = std::make_unique<HirExpr>();
                call->kind = HirExpr::Kind::Call;
                call->loc = expr.loc;
                call->symbolId = infM.funcId;
                call->type = infM.returnType;
                call->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[infM.dispatchThisIdx], expr.loc)});
                call->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(out->lhs), infM.paramTypes[1], expr.lhs->loc, nullptr)});
                call->callArgs.push_back(HirCallArgInit{2u, coerceExprToType(std::move(out->rhs), infM.paramTypes[2], expr.rhs->loc, nullptr)});
                return call;
            }
            auto call = std::make_unique<HirExpr>();
            call->kind = infM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
            call->loc = expr.loc;
            call->type = infM.returnType;
            call->object = std::move(out->lhs);
            size_t pOff = infM.isVirtual ? 0u : 1u;
            if (infM.isVirtual) {
                call->vcallIfaceHash = infM.ifaceHash;
                call->vcallSlotIdx = infM.slotIdx;
            } else {
                call->symbolId = infM.funcId;
            }
            TypeId pt = (pOff < infM.paramTypes.size()) ? infM.paramTypes[pOff] : rt;
            call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pOff), coerceExprToType(std::move(out->rhs), pt, expr.rhs->loc, nullptr)});
            return call;
        }
        // 查找泛型顶层扩展 infix fun（如 `infix fun <A, B> A.to(that: B): Pair<A, B>`，按当前文件可见性过滤）
        {
            const FileScope* curFs = currentFileScope();
            std::string lookupName = expr.infixName;
            if (curFs != nullptr) {
                auto exIt = curFs->exactImports.find(expr.infixName);
                if (exIt != curFs->exactImports.end()) {
                    lookupName = exIt->second.second;
                }
            }
            bool hasGenericInfix = false;
            auto checkKey = [&](const std::string& key) {
                auto git = m_genericExtFuncs.find(key);
                if (git == m_genericExtFuncs.end()) {
                    return;
                }
                for (const auto& gt : git->second) {
                    if (gt.astDecl != nullptr && gt.astDecl->isInfix && gt.astDecl->params.size() == 1u) {
                        if (matchSymbolInCurrentFile(gt.astDecl->name, gt.ownerModule, gt.ownerNamespace, gt.ownerFileId, gt.astDecl->visibility, gt.isPublishedApi, expr.infixName) > 0) {
                            hasGenericInfix = true;
                            break;
                        }
                    }
                }
            };
            checkKey(lookupName);
            if (!hasGenericInfix && lookupName != expr.infixName) {
                checkKey(expr.infixName);
            }
            if (hasGenericInfix) {
                std::vector<AstCallArgView> infViews = {AstCallArgView{expr.rhs->loc, "", false, expr.rhs.get(), ""}};
                if (auto gext = tryResolveGenericExtCall(expr, out->lhs, expr.infixName, infViews, expr.lhs.get(), expectedType)) {
                    return gext;
                }
            }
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
    case BinaryOp::Rem: {
        if (m_types.isValid(lt) && !m_types.isNumeric(lt) && lt != m_types.nothingType()) {
            std::string opName = (expr.binaryOp == BinaryOp::Add) ? "plus" : (expr.binaryOp == BinaryOp::Sub ? "minus" : (expr.binaryOp == BinaryOp::Mul ? "times" : (expr.binaryOp == BinaryOp::Div ? "div" : "rem")));
            OperatorMatch opM = lookupOperatorMethod(lt, opName, {rt}, false);
            if (opM.found) {
                auto call = std::make_unique<HirExpr>();
                call->kind = opM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                call->loc = expr.loc;
                call->type = opM.returnType;
                call->object = std::move(out->lhs);
                size_t pOff = opM.isVirtual ? 0u : 1u;
                if (opM.isVirtual) {
                    call->vcallIfaceHash = opM.ifaceHash;
                    call->vcallSlotIdx = opM.slotIdx;
                } else {
                    call->symbolId = opM.funcId;
                }
                TypeId pt = (pOff < opM.paramTypes.size()) ? opM.paramTypes[pOff] : rt;
                call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pOff), coerceExprToType(std::move(out->rhs), pt, expr.rhs->loc, nullptr)});
                return call;
            }
            diagError(m_currentFile, expr.lhs->loc, "arithmetic operator requires numeric operand or 'operator fun " + opName + "', got '" + m_types.nameOf(lt) + "'");
        }
        if (m_types.isValid(lt) && m_types.isNumeric(lt) && m_types.isValid(rt) && !m_types.isNumeric(rt) && rt != m_types.nothingType()) {
            diagError(m_currentFile, expr.rhs->loc, "arithmetic operator requires numeric operand, got '" + m_types.nameOf(rt) + "'");
        }
        if (m_types.isValid(lt) && m_types.isNumeric(lt) && m_types.isValid(rt) && m_types.isNumeric(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
            diagError(m_currentFile, expr.loc, "arithmetic operator requires matching numeric types, got '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
        }
        out->binaryOp = (expr.binaryOp == BinaryOp::Add) ? HirBinaryOp::Add
                                                         : (expr.binaryOp == BinaryOp::Sub ? HirBinaryOp::Sub : (expr.binaryOp == BinaryOp::Mul ? HirBinaryOp::Mul : (expr.binaryOp == BinaryOp::Div ? HirBinaryOp::Div : HirBinaryOp::Rem)));
        out->type = m_types.isValid(lt) ? lt : rt;
        return out;
    }
    case BinaryOp::Lt:
    case BinaryOp::Le:
    case BinaryOp::Gt:
    case BinaryOp::Ge: {
        if (m_types.isValid(lt) && !m_types.isNumeric(lt) && lt != m_types.charType() && lt != m_types.nothingType()) {
            OperatorMatch opM = lookupOperatorMethod(lt, "compareTo", {rt}, false);
            if (opM.found && opM.returnType == m_types.intType()) {
                auto call = std::make_unique<HirExpr>();
                call->kind = opM.isVirtual ? HirExpr::Kind::VirtualCall : HirExpr::Kind::MethodCall;
                call->loc = expr.loc;
                call->type = m_types.intType();
                call->object = std::move(out->lhs);
                size_t pOff = opM.isVirtual ? 0u : 1u;
                if (opM.isVirtual) {
                    call->vcallIfaceHash = opM.ifaceHash;
                    call->vcallSlotIdx = opM.slotIdx;
                } else {
                    call->symbolId = opM.funcId;
                }
                TypeId pt = (pOff < opM.paramTypes.size()) ? opM.paramTypes[pOff] : rt;
                call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pOff), coerceExprToType(std::move(out->rhs), pt, expr.rhs->loc, nullptr)});

                auto zero = std::make_unique<HirExpr>();
                zero->kind = HirExpr::Kind::IntLit;
                zero->loc = expr.loc;
                zero->type = m_types.intType();
                zero->rawIntBits = 0ULL;

                out->lhs = std::move(call);
                out->rhs = std::move(zero);
                out->binaryOp = (expr.binaryOp == BinaryOp::Lt) ? HirBinaryOp::Lt : (expr.binaryOp == BinaryOp::Le ? HirBinaryOp::Le : (expr.binaryOp == BinaryOp::Gt ? HirBinaryOp::Gt : HirBinaryOp::Ge));
                out->type = m_types.booleanType();
                return out;
            }
            diagError(m_currentFile, expr.lhs->loc, "comparison operator requires numeric, Char, or 'operator fun compareTo', got '" + m_types.nameOf(lt) + "'");
        }
        if (m_types.isValid(lt) && (m_types.isNumeric(lt) || lt == m_types.charType()) && m_types.isValid(rt) && lt != rt && lt != m_types.nothingType() && rt != m_types.nothingType()) {
            diagError(m_currentFile, expr.loc, "cannot compare '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
        }
        out->binaryOp = (expr.binaryOp == BinaryOp::Lt) ? HirBinaryOp::Lt : (expr.binaryOp == BinaryOp::Le ? HirBinaryOp::Le : (expr.binaryOp == BinaryOp::Gt ? HirBinaryOp::Gt : HirBinaryOp::Ge));
        out->type = m_types.booleanType();
        return out;
    }
    case BinaryOp::Eq:
    case BinaryOp::Neq:
    case BinaryOp::RefEq:
    case BinaryOp::RefNeq: {
        bool isRefOp = (expr.binaryOp == BinaryOp::RefEq || expr.binaryOp == BinaryOp::RefNeq);
        bool isNeg = (expr.binaryOp == BinaryOp::Neq || expr.binaryOp == BinaryOp::RefNeq);
        auto isRefOrNull = [&](TypeId tid) { return m_types.isReference(tid) || tid == m_types.nothingType() || tid == m_types.nullableNothingType(); };
        if (isRefOp) {
            if ((m_types.isValid(lt) && !isRefOrNull(lt)) || (m_types.isValid(rt) && !isRefOrNull(rt))) {
                diagError(m_currentFile, expr.loc, "reference equality '===' / '!==' is only allowed on reference types");
            }
        }
        bool useAnyEq = false;
        if (m_types.isValid(lt) && m_types.isValid(rt) && lt != m_types.nothingType() && rt != m_types.nothingType()) {
            if (!checkStaticTypeRelation(lt, rt)) {
                diagError(m_currentFile, expr.loc, std::string("operator '") + (isRefOp ? "===" : "==") + "' cannot be applied to unrelated types '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
            }
            TypeId ul = m_types.unwrapNullable(lt);
            TypeId ur = m_types.unwrapNullable(rt);
            TypeKind lk = m_types.get(ul).kind;
            TypeKind rk = m_types.get(ur).kind;
            // 函数值一律按身份判等，与 null 的比较也提供确定的非空事实
            if ((lk == TypeKind::Function && rt == m_types.nullableNothingType()) || (rk == TypeKind::Function && lt == m_types.nullableNothingType()))
                isRefOp = true;
            useAnyEq = (!isRefOp) && (lk == TypeKind::AnyRef || rk == TypeKind::AnyRef || lk == TypeKind::Interface || rk == TypeKind::Interface || lk == TypeKind::Function || rk == TypeKind::Function);
            if (!isRefOp && lt != rt && lt != m_types.nullableNothingType() && rt != m_types.nullableNothingType()) {
                if (m_types.isNullable(lt) && !m_types.isNullable(rt) && m_types.isSubtype(rt, lt)) {
                    out->rhs = coerceExprToType(std::move(out->rhs), lt, expr.rhs->loc, nullptr);
                } else if (m_types.isNullable(rt) && !m_types.isNullable(lt) && m_types.isSubtype(lt, rt)) {
                    out->lhs = coerceExprToType(std::move(out->lhs), rt, expr.lhs->loc, nullptr);
                }
            }
        }
        if (isRefOp) {
            out->kind = isNeg ? HirExpr::Kind::RefNeq : HirExpr::Kind::RefEq;
            out->type = m_types.booleanType();
            return out;
        }
        out->kind = useAnyEq ? HirExpr::Kind::AnyEquals : HirExpr::Kind::Equals;
        out->type = m_types.booleanType();
        if (isNeg) {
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

std::unique_ptr<HirExpr> TypeChecker::checkLambdaOrFuncRefSamExpr(const AstExpr& expr, TypeId expectedType) {
    if (m_types.isValid(expectedType)) {
        TypeId expBase = m_types.unwrapNullable(expectedType);
        if (m_types.isValid(expBase) && m_types.get(expBase).kind == TypeKind::Interface && m_interfaces[expBase].isFunInterface) {
            auto samHir = wrapSamLambdaOrFuncRef(expBase, expr, expr.loc, "", m_symTypes.unwrapNullable(expectedSymOf(expectedType)));
            return coerceExprToType(std::move(samHir), expectedType, expr.loc, nullptr);
        }
    }
    if (expr.kind == AstExpr::Kind::Lambda) {
        return checkLambdaExpr(expr, expectedType, "");
    }
    return checkFuncRefExpr(expr, expectedType);
}

std::unique_ptr<HirExpr> TypeChecker::checkIfExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::If;
    out->loc = expr.loc;
    const SymTypeId expectedSym = m_state.expectedSym;
    out->cond = checkExpr(*expr.cond, m_types.booleanType(), false);
    if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
        diagError(m_currentFile, expr.cond->loc, "if condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
    }
    ConditionFacts cf = extractConditionFacts(out->cond.get(), m_state.smartCasts);

    if (!expr.elseBranch) {
        if (!isStmtPosition) {
            diagError(m_currentFile, expr.loc, "'if' used as an expression must have an 'else' branch");
        }
        m_state.smartCasts = std::move(cf.whenTrue);
        {
            ScopedLexicalTag thenTag(m_state, "if.t");
            out->thenBranch = checkExpr(*expr.thenBranch, m_types.unitType(), true);
        }
        SmartCastEnv thenExitEnv = std::move(m_state.smartCasts);
        if (exprAlwaysDiverges(*out->thenBranch)) {
            m_state.smartCasts = std::move(cf.whenFalse);
        } else {
            m_state.smartCasts = intersectEnvs(thenExitEnv, cf.whenFalse);
        }
        out->type = m_types.unitType();
        return out;
    }

    m_state.smartCasts = std::move(cf.whenTrue);
    {
        ScopedLexicalTag thenTag(m_state, "if.t");
        out->thenBranch = checkExpr(*expr.thenBranch, expectedType, isStmtPosition, expectedSym);
    }
    SmartCastEnv thenExitEnv = std::move(m_state.smartCasts);

    m_state.smartCasts = std::move(cf.whenFalse);
    {
        ScopedLexicalTag elseTag(m_state, "if.e");
        out->elseBranch = checkExpr(*expr.elseBranch, expectedType, isStmtPosition, expectedSym);
    }
    SmartCastEnv elseExitEnv = std::move(m_state.smartCasts);

    bool thenDiv = exprAlwaysDiverges(*out->thenBranch);
    bool elseDiv = exprAlwaysDiverges(*out->elseBranch);
    if (thenDiv && !elseDiv) {
        m_state.smartCasts = std::move(elseExitEnv);
    } else if (elseDiv && !thenDiv) {
        m_state.smartCasts = std::move(thenExitEnv);
    } else {
        m_state.smartCasts = intersectEnvs(thenExitEnv, elseExitEnv);
    }

    if (isStmtPosition) {
        out->type = (thenDiv && elseDiv) ? m_types.nothingType() : m_types.unitType();
        return out;
    }
    TypeId tt = out->thenBranch->type;
    TypeId et = out->elseBranch->type;
    if (!m_types.isValid(tt) || !m_types.isValid(et)) {
        out->type = m_types.invalidType();
    } else if (tt == m_types.nothingType()) {
        out->type = et;
        if (m_symTypeActive) {
            out->symType = m_symTypes.isValid(out->elseBranch->symType) ? out->elseBranch->symType : m_symTypes.unknown();
        }
    } else if (et == m_types.nothingType()) {
        out->type = tt;
        if (m_symTypeActive) {
            out->symType = m_symTypes.isValid(out->thenBranch->symType) ? out->thenBranch->symType : m_symTypes.unknown();
        }
    } else if (tt == et) {
        out->type = tt;
        if (m_symTypeActive) {
            out->symType = commonBranchSymType(out->thenBranch->symType, out->elseBranch->symType, tt);
        }
    } else if (m_types.isValid(expectedType) && m_types.isSubtype(tt, expectedType) && m_types.isSubtype(et, expectedType)) {
        out->type = expectedType;
        if (m_symTypeActive) {
            out->symType = commonBranchSymType(out->thenBranch->symType, out->elseBranch->symType, expectedType);
        }
    } else {
        TypeId common = commonBranchType(tt, et);
        if (m_types.isValid(common)) {
            out->type = common;
            if (m_symTypeActive) {
                out->symType = commonBranchSymType(out->thenBranch->symType, out->elseBranch->symType, common);
            }
        } else {
            diagError(m_currentFile, expr.loc, "incompatible 'if' branch types: '" + m_types.nameOf(tt) + "' and '" + m_types.nameOf(et) + "'");
            out->type = m_types.invalidType();
        }
    }
    if (m_types.isValid(out->type) && out->type != m_types.nothingType()) {
        out->thenBranch = coerceExprToType(std::move(out->thenBranch), out->type, expr.thenBranch->loc, nullptr);
        out->elseBranch = coerceExprToType(std::move(out->elseBranch), out->type, expr.elseBranch->loc, nullptr);
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkReturnExpr(const AstExpr& expr) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Return;
    out->loc = expr.loc;
    out->type = m_types.nothingType();
    if (m_state.deferDepth > 0) {
        diagError(m_currentFile, expr.loc, "'return' is not allowed inside 'defer'");
    }
    bool directlyInLambda = !m_state.captureBarriers.empty() && m_state.captureBarriers.back().kind == CaptureBarrierKind::Lambda;
    if (!expr.targetLabel.empty()) {
        if (!directlyInLambda || m_state.activeLambdas.back().label != expr.targetLabel) {
            bool outerMatch = false;
            for (const auto& lctx : m_state.activeLambdas) {
                if (lctx.label == expr.targetLabel) {
                    outerMatch = true;
                    break;
                }
            }
            if (outerMatch) {
                diagError(m_currentFile, expr.loc, "'return@" + expr.targetLabel + "' is not allowed across a non-inline lambda or declaration boundary");
            } else {
                diagError(m_currentFile, expr.loc, "unresolved return label '@" + expr.targetLabel + "'");
            }
            return out;
        }
        auto& curLam = m_state.activeLambdas.back();
        if (curLam.hasExpectedReturn) {
            if (expr.returnValue) {
                out->returnValue = checkExpr(*expr.returnValue, curLam.expectedReturnType, false, curLam.expectedReturnSymType);
                if (m_symTypeActive) {
                    m_state.activeLambdas.back().returnValueSyms.push_back(symTypeOf(*out->returnValue));
                }
                if (m_types.isValid(curLam.expectedReturnType)) {
                    if (curLam.expectedReturnType == m_types.unitType() && out->returnValue->type != m_types.unitType() && out->returnValue->type != m_types.nothingType()) {
                        diagError(m_currentFile, expr.loc, "cannot return a value from a 'Unit' lambda");
                    } else if (m_types.isValid(out->returnValue->type) && !m_types.isSubtype(out->returnValue->type, curLam.expectedReturnType)) {
                        diagError(m_currentFile, expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(curLam.expectedReturnType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
                    } else {
                        checkExprSymRelation(*out->returnValue, curLam.expectedReturnSymType, curLam.expectedReturnType);
                    }
                    out->returnValue = coerceExprToType(std::move(out->returnValue), curLam.expectedReturnType, expr.returnValue->loc, nullptr);
                }
            } else if (m_types.isValid(curLam.expectedReturnType) && curLam.expectedReturnType != m_types.unitType()) {
                diagError(m_currentFile, expr.loc, "missing return value of type '" + m_types.nameOf(curLam.expectedReturnType) + "'");
            }
        } else {
            if (expr.returnValue) {
                out->returnValue = checkExpr(*expr.returnValue, INVALID_TYPE_ID, false);
                curLam.labeledReturnTypes.push_back(out->returnValue->type);
                curLam.labeledReturnExprs.push_back(out.get());
            } else {
                curLam.labeledReturnTypes.push_back(m_types.unitType());
            }
            if (m_symTypeActive) {
                curLam.returnValueSyms.push_back(out->returnValue ? symTypeOf(*out->returnValue) : concreteSym(m_types.unitType()));
            }
        }
        return out;
    }
    if (directlyInLambda) {
        bool canNonLocal = true;
        bool hitCrossinline = false;
        TypeId targetRetType = m_state.currentReturnType;
        SymTypeId targetRetSym = m_state.currentReturnSym;
        for (size_t bi = m_state.captureBarriers.size(); bi > 0; --bi) {
            const auto& cb = m_state.captureBarriers[bi - 1];
            if (cb.kind != CaptureBarrierKind::Lambda) {
                break;
            }
            const auto& lctx = m_state.activeLambdas[cb.ctxIndex];
            if (!lctx.isInlineLambda) {
                canNonLocal = false;
                break;
            }
            if (lctx.isCrossinline) {
                hitCrossinline = true;
                canNonLocal = false;
                break;
            }
            targetRetType = lctx.outerReturnType;
            targetRetSym = lctx.outerReturnSym;
        }
        if (!canNonLocal) {
            if (hitCrossinline) {
                diagError(m_currentFile, expr.loc, "non-local 'return' is not allowed inside a 'crossinline' lambda");
            } else {
                const std::string& lbl = m_state.activeLambdas.back().label;
                diagError(m_currentFile, expr.loc, std::string("'return' is not allowed inside a non-inline lambda; use 'return@") + (lbl.empty() ? std::string("label") : lbl) + "'");
            }
            return out;
        }
        out->isNonLocalReturn = true;
        if (expr.returnValue) {
            out->returnValue = checkExpr(*expr.returnValue, targetRetType, false, targetRetSym);
            if (m_types.isValid(targetRetType)) {
                if (targetRetType == m_types.unitType() && out->returnValue->type != m_types.unitType() && out->returnValue->type != m_types.nothingType()) {
                    diagError(m_currentFile, expr.loc, "cannot return a value from a 'Unit' function");
                } else if (m_types.isValid(out->returnValue->type) && !m_types.isSubtype(out->returnValue->type, targetRetType)) {
                    diagError(m_currentFile, expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(targetRetType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
                } else {
                    checkExprSymRelation(*out->returnValue, targetRetSym, targetRetType);
                }
                out->returnValue = coerceExprToType(std::move(out->returnValue), targetRetType, expr.returnValue->loc, nullptr);
            }
        } else if (m_types.isValid(targetRetType) && targetRetType != m_types.unitType()) {
            diagError(m_currentFile, expr.loc, "missing return value of type '" + m_types.nameOf(targetRetType) + "'");
        }
        return out;
    }
    if (m_state.inGlobalInit || (!m_types.isValid(m_state.currentReturnType) && m_state.scopes.empty())) {
        diagError(m_currentFile, expr.loc, "'return' is not allowed outside a function");
        return out;
    }
    if (expr.returnValue) {
        out->returnValue = checkExpr(*expr.returnValue, m_state.currentReturnType, false, m_state.currentReturnSym);
        if (m_types.isValid(m_state.currentReturnType)) {
            if (m_state.currentReturnType == m_types.unitType() && out->returnValue->type != m_types.unitType() && out->returnValue->type != m_types.nothingType()) {
                diagError(m_currentFile, expr.loc, "cannot return a value from a 'Unit' function");
            } else if (m_types.isValid(out->returnValue->type) && !m_types.isSubtype(out->returnValue->type, m_state.currentReturnType)) {
                diagError(m_currentFile, expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(m_state.currentReturnType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
            } else {
                checkExprSymRelation(*out->returnValue, m_state.currentReturnSym, m_state.currentReturnType);
            }
            out->returnValue = coerceExprToType(std::move(out->returnValue), m_state.currentReturnType, expr.returnValue->loc, nullptr);
        }
    } else if (m_types.isValid(m_state.currentReturnType) && m_state.currentReturnType != m_types.unitType()) {
        diagError(m_currentFile, expr.loc, "missing return value of type '" + m_types.nameOf(m_state.currentReturnType) + "'");
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkBreakOrContinueExpr(const AstExpr& expr) {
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

std::vector<uint32_t> TypeChecker::visibleFunctions(const std::string& name, const FileScope* scope) const {
    auto lookupName = name;
    if (scope && scope->exactImports.contains(name))
        lookupName = scope->exactImports.at(name).second;
    std::vector<uint32_t> visibleCands;
    auto overIt = m_funcOverloads.find(lookupName);
    if (overIt != m_funcOverloads.end()) {
        int bestPrio = 0;
        for (uint32_t cid : overIt->second) {
            const auto& cs = m_funcSigs[cid];
            int prio = matchSymbolInFileScope(scope, cs.name, cs.ownerModule, cs.ownerNamespace, cs.ownerFileId, cs.visibility, cs.isPublishedApi, name);
            if (prio > bestPrio) {
                bestPrio = prio;
                visibleCands.clear();
                visibleCands.push_back(cid);
            } else if (prio > 0 && prio == bestPrio) {
                visibleCands.push_back(cid);
            }
        }
    }

    return visibleCands;
}
std::unique_ptr<HirExpr> TypeChecker::checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition, SymTypeId expectedSym) {
    ExpectedSymScope symScope(*this, expectedSym);
    bool outer = m_dependent;
    if (m_collectTemplate)
        m_dependent = dependsOnParameter(expectedType);
    auto result = checkExprImpl(expr, expectedType, isStmtPosition);
    // 泛型调用已在推断处登记；其余 inline 成员与运算符只依赖接收者，运算符改写与安全调用会在外层再包一个节点
    if (result) {
        HirExpr* call = result.get();
        if (call->kind == HirExpr::Kind::SafeCall && call->safeAction) {
            call = call->safeAction.get();
        } else if (call->kind == HirExpr::Kind::Unary && call->operand) {
            call = call->operand.get();
        } else if (call->kind == HirExpr::Kind::Binary && call->lhs) {
            call = call->lhs.get();
        }
        while (call->kind == HirExpr::Kind::UncheckedRefCast && call->operand) {
            call = call->operand.get();
        }
        if ((expr.kind == AstExpr::Kind::Call || !expr.infixName.empty()) && m_hirMod && m_hirMod->suspends(*call, m_types)) {
            const auto name = (call->kind == HirExpr::Kind::Call || call->kind == HirExpr::Kind::MethodCall) ? m_funcSigs[call->symbolId].name : "invoke";
            checkSuspendCallAllowed(expr.loc, name);
        }
        if ((call->kind == HirExpr::Kind::Call || call->kind == HirExpr::Kind::MethodCall) && !call->inlineOrigin && call->symbolId < m_funcSigs.size() && m_funcSigs[call->symbolId].isInline) {
            recordInlineOrigin(*call, m_symTypeActive && call->object ? symTypeOf(*call->object) : INVALID_SYM_TYPE_ID, {});
        }
    }
    if (result && (m_collectTemplate || (!m_inGenericInstantiation && !m_proof))) {
        const auto* call = result.get();
        while (call->kind == HirExpr::Kind::UncheckedRefCast && call->operand)
            call = call->operand.get();
        // 采用正式重排后的参数下标，包含命名参数、扩展接收器及构造器。
        m_usedDefaults.erase(&expr);
        if (call->symbolId < m_funcSigs.size()) {
            auto& defaults = m_funcSigs[call->symbolId].paramDefaults;
            for (auto& arg : call->callArgs)
                if (arg.defaultSlot && *arg.defaultSlot < defaults.size() && defaults[*arg.defaultSlot])
                    m_usedDefaults[&expr].emplace_back(*arg.defaultSlot, defaults[*arg.defaultSlot]);
        }
        const AstFuncDecl* target = nullptr;
        if ((call->kind == HirExpr::Kind::Call || call->kind == HirExpr::Kind::MethodCall) && call->symbolId < m_funcSigs.size())
            target = m_funcSigs[call->symbolId].astDecl;

        if (call->kind == HirExpr::Kind::ClosureCreate && call->closureFunc && call->closureFunc->body && expr.kind == AstExpr::Kind::FuncRef) {
            auto* body = call->closureFunc->body.get();
            if ((body->kind == HirExpr::Kind::Call || body->kind == HirExpr::Kind::MethodCall) && body->symbolId < m_funcSigs.size())
                target = m_funcSigs[body->symbolId].astDecl;
        }

        if (m_collectTemplate) {
            auto& fact = m_templateFacts[&expr];
            fact.target = nullptr;
            fact.type = {};
            fact.arguments.clear();
            fact.argumentKeys.clear();
            std::unordered_set<const AstFuncDecl*> seen;
            std::erase_if(fact.candidates, [&](auto d) { return !seen.insert(d).second; });
            bool dependent = m_dependent || dependsOnParameter(result->type);
            if (m_types.isValid(result->type)) {
                fact.type.spelling = symbolicArgument(result->type);
                fact.type.identity = logicalSignature(result->type);
            }
            if (auto t = m_parameters.find(result->type); t != m_parameters.end()) {
                fact.type.resolution = Resolution::Parameter;
                fact.type.spelling.name = t->second;
            } else if (!dependent && m_types.isValid(result->type)) {
                fact.type.resolution = Resolution::Known;
            } else if (!m_types.isValid(result->type) && fact.candidates.empty())
                fact.type.resolution = Resolution::PendingDiagnostic;
            if (!dependent || (target && fact.candidates.size() == 1 && fact.candidates.front() == target)) {
                fact.target = target;
                if (target)
                    fact.candidates = {target};
            } else if (target && fact.candidates.empty())
                fact.candidates.push_back(target);
            if (call->genericCall)
                for (auto t : call->genericCall->arguments) {
                    fact.arguments.push_back(symbolicArgument(t));
                    fact.argumentKeys.push_back(logicalSignature(t));
                }
            m_dependent = outer || dependent;
        } else
            m_facts[&expr] = {result->type, target, call->genericCall};
    }
    if (m_symTypeActive && result && !m_symTypes.isValid(result->symType)) {
        result->symType = deriveFallbackSymType(*result);
    }
    return result;
}

std::unique_ptr<HirExpr> TypeChecker::checkExprImpl(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit:
    case AstExpr::Kind::FloatLit:
    case AstExpr::Kind::BoolLit:
    case AstExpr::Kind::CharLit:
    case AstExpr::Kind::StringLit:
    case AstExpr::Kind::NullLit:
        return checkLiteralExpr(expr, expectedType);
    case AstExpr::Kind::StringTemplate:
        return checkStringTemplateExpr(expr);
    case AstExpr::Kind::This:
        return checkThisExpr(expr);
    case AstExpr::Kind::ObjectExpr:
        return checkObjectExpr(expr, expectedType);
    case AstExpr::Kind::Ident:
        return checkIdentExpr(expr);
    case AstExpr::Kind::MemberAccess:
        return checkMemberAccessExpr(expr);
    case AstExpr::Kind::SafeMemberAccess:
        return checkSafeMemberAccessExpr(expr);
    case AstExpr::Kind::IndexAccess:
        return checkIndexAccessExpr(expr);
    case AstExpr::Kind::Unary:
        return checkUnaryExpr(expr, expectedType);
    case AstExpr::Kind::NullAssert:
        return checkNullAssertExpr(expr);
    case AstExpr::Kind::Propagate:
        return checkPropagateExpr(expr);
    case AstExpr::Kind::TypeCheck:
        return checkTypeCheckExpr(expr);
    case AstExpr::Kind::TypeCast:
        return checkTypeCastExpr(expr);
    case AstExpr::Kind::Binary:
        return checkBinaryExpr(expr, expectedType);
    case AstExpr::Kind::Call:
        return checkCallExpr(expr, expectedType);
    case AstExpr::Kind::Lambda:
    case AstExpr::Kind::FuncRef:
        return checkLambdaOrFuncRefSamExpr(expr, expectedType);
    case AstExpr::Kind::If:
        return checkIfExpr(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::When:
        return checkWhenExpr(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::Block:
        return checkBlock(expr, expectedType, isStmtPosition);
    case AstExpr::Kind::Return:
        return checkReturnExpr(expr);
    case AstExpr::Kind::Break:
    case AstExpr::Kind::Continue:
        return checkBreakOrContinueExpr(expr);
    }
    return nullptr;
}

std::unique_ptr<HirExpr> TypeChecker::checkMemberAccessOnExpr(const SourceLoc& loc, const std::string& name, std::unique_ptr<HirExpr> objHir) {
    TypeId objType = objHir->type;
    auto out = std::make_unique<HirExpr>();
    out->loc = loc;
    if (!m_types.isValid(objType)) {
        out->kind = HirExpr::Kind::FieldAccess;
        out->type = m_types.invalidType();
        return out;
    }
    if (objType == m_types.stringType() && name == "length") {
        out->kind = HirExpr::Kind::StringLen;
        out->type = m_types.intType();
        out->operand = std::move(objHir);
        return out;
    }
    if (objType == m_types.charType() && name == "code") {
        out->kind = HirExpr::Kind::CharCode;
        out->type = m_types.intType();
        out->operand = std::move(objHir);
        return out;
    }
    if (m_types.get(objType).kind == TypeKind::InlineArray && name == "size") {
        out->kind = HirExpr::Kind::IntLit;
        out->type = m_types.intType();
        out->rawIntBits = m_types.get(objType).arrayLen;
        return out;
    }
    if (m_types.get(objType).kind == TypeKind::RawArray && name == "length") {
        out->kind = HirExpr::Kind::RawArrayLen;
        out->type = m_types.intType();
        out->object = std::move(objHir);
        return out;
    }
    if (m_types.get(objType).kind == TypeKind::Class && m_types.get(objType).isBuiltinArray && name == "size") {
        out->kind = HirExpr::Kind::RawArrayLen;
        out->type = m_types.intType();
        out->object = std::move(objHir);
        return out;
    }
    TypeKind ok = m_types.get(objType).kind;
    const SymTypeId ownerSym = m_symTypeActive ? symTypeOf(*objHir) : INVALID_SYM_TYPE_ID;
    if (ok == TypeKind::Interface) {
        const PropMeta* ipm = nullptr;
        auto searchIface = [&](TypeId iid) {
            auto pit = m_interfaces[iid].abstractProps.find(name);
            if (pit != m_interfaces[iid].abstractProps.end()) {
                ipm = &pit->second;
                return;
            }
            for (TypeId sup : m_interfaces[iid].allSupers) {
                auto spit = m_interfaces[sup].abstractProps.find(name);
                if (spit != m_interfaces[sup].abstractProps.end()) {
                    ipm = &spit->second;
                    return;
                }
            }
        };
        searchIface(objType);
        if (ipm != nullptr) {
            out->kind = HirExpr::Kind::PropGetCall;
            out->isVirtualProp = true;
            out->vcallIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
            out->vcallSlotIdx = ipm->slotIdxGet;
            out->object = std::move(objHir);
            out->type = ipm->type;
            if (m_symTypeActive) {
                out->symType = propSymType(*ipm, ipm->declaringInterface, ownerSym, ipm->type);
            }
            return out;
        }
    }
    if (ok == TypeKind::Enum) {
        const auto& meta = m_structs[objType];
        auto pit = meta.props.find(name);
        if (pit != meta.props.end()) {
            const auto& pm = pit->second;
            if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(objType)) {
                diagError(m_currentFile, loc, "cannot access private property '" + name + "' on enum '" + m_types.nameOf(objType) + "'");
            }
            out->kind = HirExpr::Kind::PropGetCall;
            out->symbolId = pm.getterFuncId;
            out->object = std::move(objHir);
            out->type = m_types.isValid(pm.type) ? pm.type : m_funcSigs[pm.getterFuncId].returnType;
            out = wrapUncheckedRefCastIfNeeded(std::move(out), meta.logicalFieldType(name, pm.type));
            if (m_symTypeActive) {
                out->symType = propSymType(pm, objType, ownerSym, out->type);
            }
            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
        }
        if (name == "name") {
            out->kind = HirExpr::Kind::EnumName;
            out->type = m_types.stringType();
            out->object = std::move(objHir);
            return out;
        }
        if (name == "ordinal") {
            out->kind = HirExpr::Kind::EnumOrdinal;
            out->type = m_types.intType();
            out->object = std::move(objHir);
            return out;
        }
        int32_t smartVarOrd = (objHir->kind == HirExpr::Kind::SmartCastRef) ? objHir->checkEnumVariantOrdinal : -1;
        if (smartVarOrd < 0) {
            SmartCastKey key;
            bool isMut = false;
            if (tryBuildSmartCastKey(objHir.get(), key, isMut)) {
                const SmartCastFact* fact = m_state.smartCasts.find(key);
                if (fact) {
                    smartVarOrd = fact->enumVariantOrdinal;
                }
            }
        }
        if (smartVarOrd >= 0 && static_cast<size_t>(smartVarOrd) < meta.enumVariants.size()) {
            const auto& vm = meta.enumVariants[static_cast<size_t>(smartVarOrd)];
            for (size_t fi = 0; fi < vm.fieldNames.size(); ++fi) {
                if (vm.fieldNames[fi] == name) {
                    out->kind = HirExpr::Kind::EnumFieldAccess;
                    out->object = std::move(objHir);
                    out->enumVariantIndex = vm.ordinal;
                    out->fieldIndex = vm.variantFieldIndices[fi];
                    out->symbolId = vm.physicalFieldIndices[fi];
                    out->type = vm.fieldTypes[fi];
                    if (m_symTypeActive) {
                        out->symType = variantFieldSymType(objType, vm.ordinal, fi, ownerSym, out->type);
                    }
                    if (auto lfit = meta.logicalEnumVariantFieldTypes.find(vm.ordinal); lfit != meta.logicalEnumVariantFieldTypes.end() && fi < lfit->second.size() && lfit->second[fi] != out->type) {
                        out = wrapUncheckedRefCastIfNeeded(std::move(out), lfit->second[fi]);
                    }
                    return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
                }
            }
        }
        for (const auto& vm : meta.enumVariants) {
            for (const auto& fn : vm.fieldNames) {
                if (fn == name) {
                    diagError(m_currentFile, loc, "cannot access payload field '" + name + "' of enum '" + m_types.nameOf(objType) + "' without narrowing to variant '" + vm.name + "' via 'is' or 'when'");
                    out->kind = HirExpr::Kind::EnumFieldAccess;
                    out->type = m_types.invalidType();
                    return out;
                }
            }
        }
    }
    if (ok == TypeKind::Struct || ok == TypeKind::Class) {
        const auto& meta = m_structs[objType];
        auto pit = meta.props.find(name);
        if (pit != meta.props.end()) {
            const auto& pm = pit->second;
            const FileScope* curFs = currentFileScope();
            std::string curMod = (curFs != nullptr) ? curFs->moduleName : m_moduleName;
            std::string ownerMod = meta.ownerModule.empty() ? m_moduleName : meta.ownerModule;
            if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(objType)) {
                diagError(m_currentFile, loc, "cannot access private property '" + name + "' on type '" + m_types.nameOf(objType) + "'");
            } else if (pm.visibility == AstVisibility::Internal && ownerMod != curMod && !(pm.isPublishedApi && (m_state.inPublicInline || m_inGenericInstantiation))) {
                diagError(m_currentFile, loc, "cannot access internal property '" + name + "' on type '" + m_types.nameOf(objType) + "'");
            }
            if (pm.isConst) {
                checkPrivateDepLeak(meta.ownerModule, name, loc, m_currentFile);
                checkPublicInlineAccess(pm.visibility, pm.isPublishedApi, name, loc);
                if (pm.hasConstVal) {
                    return makeConstValExpr(pm.constVal, loc, meta.ownerModule, pm.constContractKey);
                }
                out->kind = HirExpr::Kind::UnitLit;
                out->type = m_types.invalidType();
                return out;
            }
            if (pm.hasCustomGetter) {
                out->kind = HirExpr::Kind::PropGetCall;
                out->symbolId = pm.getterFuncId;
                out->object = std::move(objHir);
                out->type = m_types.isValid(pm.type) ? pm.type : m_funcSigs[pm.getterFuncId].returnType;
                out = wrapUncheckedRefCastIfNeeded(std::move(out), meta.logicalFieldType(name, pm.type));
                if (m_symTypeActive) {
                    out->symType = propSymType(pm, objType, ownerSym, out->type);
                }
            } else {
                out->kind = (ok == TypeKind::Class) ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
                out->object = std::move(objHir);
                out->fieldIndex = pm.physicalFieldIndex;
                out->type = pm.type;
                out = wrapUncheckedRefCastIfNeeded(std::move(out), meta.logicalFieldType(name, pm.type));
                if (m_symTypeActive) {
                    out->symType = propSymType(pm, objType, ownerSym, out->type);
                }
                if (pm.isLateinit) {
                    SymTypeId savedSym = out->symType;
                    auto chk = std::make_unique<HirExpr>();
                    chk->kind = HirExpr::Kind::LateinitCheck;
                    chk->loc = loc;
                    chk->type = out->type;
                    chk->symType = savedSym;
                    chk->lateinitPropName = name;
                    chk->object = std::move(out);
                    out = std::move(chk);
                }
            }
            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
        }
    }
    // 查找成员扩展属性或顶层扩展属性
    {
        ExtPropMatch em = lookupExtensionProp(objType, name, loc);
        if (em.found && em.prop != nullptr && em.prop->getterFuncId != INVALID_LIR_ID) {
            out->kind = HirExpr::Kind::Call;
            out->symbolId = em.prop->getterFuncId;
            out->type = em.prop->propType;
            out->symType = extPropSymType(em, objHir->symType);
            if (em.isMemberExt) {
                out->callArgs.push_back(HirCallArgInit{0u, buildThisRefExpr(m_state.enclosingThisStack[em.dispatchThisIdx], loc)});
                out->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(objHir), em.prop->receiverType, loc, nullptr)});
            } else {
                out->callArgs.push_back(HirCallArgInit{0u, coerceExprToType(std::move(objHir), em.prop->receiverType, loc, nullptr)});
            }
            return out;
        }
    }
    diagError(m_currentFile, loc, "unresolved member '" + name + "' on type '" + m_types.nameOf(objType) + "'");
    out->kind = HirExpr::Kind::FieldAccess;
    out->type = m_types.invalidType();
    return out;
}

} // namespace yk
