#include "frontend/typechecker.hpp"

#include <limits>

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
    if (m_types.isValid(fact.narrowedType)) {
        if (!m_types.isValid(merged.narrowedType) || isTypeSubtypeOfOrEqual(fact.narrowedType, merged.narrowedType)) {
            merged.narrowedType = fact.narrowedType;
        } else if (!isTypeSubtypeOfOrEqual(merged.narrowedType, fact.narrowedType)) {
            merged.narrowedType = fact.narrowedType;
        }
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
        fact.enumVariantOrdinal = cond->checkEnumVariantOrdinal;
        if (!cond->isNegatedCheck) {
            applyFactToEnv(cf.whenTrue, key, fact);
        } else {
            applyFactToEnv(cf.whenFalse, key, fact);
        }
        return cf;
    }
    case HirExpr::Kind::Equals:
    case HirExpr::Kind::RefEq:
    case HirExpr::Kind::RefNeq: {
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
        SmartCastFact nullFact;
        nullFact.isNullKnown = true;
        SmartCastFact nonNullFact;
        if (m_types.isNullable(target->type) && target->type != m_types.nullableNothingType()) {
            nonNullFact.narrowedType = m_types.unwrapNullable(target->type);
        }
        if (!isNeg) {
            applyFactToEnv(cf.whenTrue, key, nullFact);
            if (m_types.isValid(nonNullFact.narrowedType)) {
                applyFactToEnv(cf.whenFalse, key, nonNullFact);
            }
        } else {
            applyFactToEnv(cf.whenFalse, key, nullFact);
            if (m_types.isValid(nonNullFact.narrowedType)) {
                applyFactToEnv(cf.whenTrue, key, nonNullFact);
            }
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
    if (!unwrapNull && !narrowType && !hasEnumOrd) {
        return expr;
    }
    auto sc = std::make_unique<HirExpr>();
    sc->kind = HirExpr::Kind::SmartCastRef;
    sc->loc = expr->loc;
    sc->type = narrowType ? target : (hasEnumOrd ? curUnwrapped : curType);
    sc->checkEnumVariantOrdinal = fact->enumVariantOrdinal;
    sc->object = std::move(expr);
    return sc;
}

TypeChecker::SmartCastEnv TypeChecker::intersectEnvs(const SmartCastEnv& a, const SmartCastEnv& b) const {
    SmartCastEnv out;
    for (const auto& [ka, fa] : a.entries) {
        const SmartCastFact* fb = b.find(ka);
        if (!fb) {
            continue;
        }
        SmartCastFact merged;
        merged.isNullKnown = fa.isNullKnown && fb->isNullKnown;
        if (m_types.isValid(fa.narrowedType) && m_types.isValid(fb->narrowedType)) {
            if (fa.narrowedType == fb->narrowedType) {
                merged.narrowedType = fa.narrowedType;
            } else if (isTypeSubtypeOfOrEqual(fa.narrowedType, fb->narrowedType)) {
                merged.narrowedType = fb->narrowedType;
            } else if (isTypeSubtypeOfOrEqual(fb->narrowedType, fa.narrowedType)) {
                merged.narrowedType = fa.narrowedType;
            }
        }
        if (fa.enumVariantOrdinal >= 0 && fa.enumVariantOrdinal == fb->enumVariantOrdinal) {
            merged.enumVariantOrdinal = fa.enumVariantOrdinal;
        }
        if (merged.isNullKnown || m_types.isValid(merged.narrowedType) || merged.enumVariantOrdinal >= 0) {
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
        if (expr->trailingLambda && expr->trailingLambda->body) {
            collectAssignedLocalsInExpr(expr->trailingLambda->body.get(), outLocals);
        }
        break;
    case AstExpr::Kind::MemberAccess:
    case AstExpr::Kind::SafeMemberAccess:
        collectAssignedLocalsInExpr(expr->object.get(), outLocals);
        break;
    case AstExpr::Kind::IndexAccess:
        collectAssignedLocalsInExpr(expr->object.get(), outLocals);
        collectAssignedLocalsInExpr(expr->indexExpr.get(), outLocals);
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
                    outResolvedAsVariant = true;
                    return true;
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
                    outResolvedAsVariant = true;
                    return true;
                }
            }
            auto sit = m_structs.find(cur);
            cur = (sit != m_structs.end()) ? sit->second.outerTypeId : INVALID_TYPE_ID;
        }
        outType = resolveTypeName(tn, file);
        return m_types.isValid(outType);
    }

    // 含点路径：先查嵌套真实类型，否则解析为 EnumType.Variant
    TypeId exactNamed = lookupNamedType(tn.name);
    if (exactNamed != INVALID_TYPE_ID) {
        if (tn.isNullable) {
            outType = m_types.internNullable(exactNamed);
        } else {
            outType = exactNamed;
        }
        return true;
    }

    std::string prefix = tn.name.substr(0, dotPos);
    std::string suffix = tn.name.substr(dotPos + 1);
    TypeId candEnum = lookupNamedType(prefix);
    if (candEnum != INVALID_TYPE_ID && m_types.get(candEnum).kind == TypeKind::Enum) {
        const auto& emeta = m_structs[candEnum];
        auto vit = emeta.enumVariantByName.find(suffix);
        if (vit != emeta.enumVariantByName.end()) {
            if (tn.isNullable) {
                diagError(file, tn.loc, "enum variant '" + tn.name + "' is not a standalone type and cannot be nullable");
            }
            outType = candEnum;
            outVariantOrd = static_cast<int32_t>(vit->second);
            outResolvedAsVariant = true;
            return true;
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
    if (!im.isSealed) {
        // 开放子接口未被 is OpenSub 显式覆盖时，即使具体实现类全写了也不算穷尽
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
        if (!m_types.isValid(m_state.currentStructType)) {
            outErrReason = "'this' is not in scope";
            return false;
        }
        if (!m_state.inClass && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
            outErrReason = "cannot mutate 'this' in non-mutating method";
            return false;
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
        bool crossedFunc = false;
        uint32_t capId = INVALID_LIR_ID;
        bool crossedType = false;
        uint32_t typeCapIdx = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossedFunc, &capId, &crossedType, &typeCapIdx)) {
            if (crossedType) {
                outErrReason = "local class or anonymous object cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 Phase 4 closures)";
                return false;
            }
            if (crossedFunc) {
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
            auto pit = meta.props.find(expr.name);
            if (pit != meta.props.end()) {
                if (!m_state.inClass && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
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
            outErrReason = "'this' cannot be used outside a class or struct";
            return false;
        }
        if (requireWritable && !m_state.inClass && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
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
            return true;
        }
        auto resolveOwnProp = [&](const StructMeta& meta, TypeId ownerId) -> bool {
            auto pit = meta.props.find(expr.name);
            if (pit == meta.props.end()) {
                return false;
            }
            const auto& pm = pit->second;
            bool isClass = (m_types.get(ownerId).kind == TypeKind::Class);
            if (requireWritable) {
                if (!isClass && !m_state.inStructMutating && !m_state.inStructCtorOrInit) {
                    outErrReason = "cannot mutate property '" + expr.name + "' in non-mutating method";
                    return true;
                }
                if (pm.isVal) {
                    outErrReason = "'val' property '" + expr.name + "' cannot be reassigned";
                    return true;
                }
            }
            out.rootKind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirLValue::RootKind::Local : HirLValue::RootKind::This;
            out.rootId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
            out.rootType = ownerId;
            HirLValueStep st;
            st.loc = expr.loc;
            st.resultType = pm.type;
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

        bool crossedFunc = false;
        uint32_t capId = INVALID_LIR_ID;
        bool crossedType = false;
        uint32_t typeCapIdx = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossedFunc, &capId, &crossedType, &typeCapIdx)) {
            if (crossedType) {
                outErrReason = "local class or anonymous object cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 Phase 4 closures)";
                return false;
            }
            if (crossedFunc) {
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
            if (meta.props.find(expr.name) != meta.props.end()) {
                resolveOwnProp(meta, m_state.currentStructType);
                return outErrReason.empty();
            }
            if (m_types.isValid(meta.companionTypeId)) {
                const auto& cmeta = m_structs[meta.companionTypeId];
                auto cpit = cmeta.props.find(expr.name);
                if (cpit != cmeta.props.end()) {
                    const auto& pm = cpit->second;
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
            out.rootExpr = std::move(objExprHir);
            out.steps.clear();
        }
        TypeId baseType = out.steps.empty() ? out.rootType : out.steps.back().resultType;
        TypeKind bk = m_types.get(baseType).kind;
        if (bk != TypeKind::Struct && bk != TypeKind::Class && bk != TypeKind::Interface) {
            outErrReason = "cannot mutate member '" + expr.name + "' on type '" + m_types.nameOf(baseType) + "'";
            return false;
        }
        if (bk == TypeKind::Struct && requireWritable) {
            // 值类型路径要求根及外层结构体都可写
            std::string wErr;
            if (out.rootKind == HirLValue::RootKind::Expr) {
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
            st.getterSlotHash = ipm->slotHashGet;
            st.setterSlotHash = ipm->slotHashSet;
            st.resultType = ipm->type;
            out.steps.push_back(std::move(st));
            return true;
        }

        const auto& meta = m_structs[baseType];
        auto pit = meta.props.find(expr.name);
        if (pit == meta.props.end()) {
            outErrReason = "type '" + m_types.nameOf(baseType) + "' has no property '" + expr.name + "'";
            return false;
        }
        const auto& pm = pit->second;
        if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(baseType)) {
            outErrReason = "cannot access private property '" + expr.name + "'";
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
        st.resultType = pm.type;
        if (pm.hasCustomSetter || pm.hasCustomGetter) {
            st.kind = HirLValueStep::Kind::PropAccessor;
            st.fieldIndex = pm.physicalFieldIndex;
            st.getterFuncId = pm.getterFuncId;
            st.setterFuncId = pm.setterFuncId;
        } else {
            st.kind = (bk == TypeKind::Class) ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;
            st.fieldIndex = pm.physicalFieldIndex;
        }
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
        size_t paramOffset = (sig.isStructMethod || sig.isClassMethod) ? 1u : 0u;
        size_t captureTail = sig.captureTailCount;
        size_t userParamCount = (sig.paramTypes.size() >= paramOffset + captureTail) ? (sig.paramTypes.size() - paramOffset - captureTail) : 0u;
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
        if (m_types.isValid(expected) && m_types.isValid(valHir->type) && !m_types.isSubtype(valHir->type, expected)) {
            diagError(m_currentFile, ca.loc, "argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(valHir->type) + "'");
        }
        valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
        result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + targetPi), std::move(valHir)});
    }

    for (size_t pi = 0; pi < userCount; ++pi) {
        if (!provided[pi] && paramDefaults[paramOffset + pi] != nullptr) {
            TypeId expected = paramTypes[paramOffset + pi];
            auto defHir = checkDefaultExprImpl(*paramDefaults[paramOffset + pi], expected, paramTypes, paramNames, paramOffset + pi);
            if (m_types.isValid(expected) && m_types.isValid(defHir->type) && !m_types.isSubtype(defHir->type, expected)) {
                diagError(m_currentFile, paramDefaults[paramOffset + pi]->loc, "default argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(defHir->type) + "'");
            }
            defHir = coerceExprToType(std::move(defHir), expected, paramDefaults[paramOffset + pi]->loc, nullptr);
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

    for (const auto& ann : decl.annotations) {
        if (ann.name == "Native") {
            diagError(m_currentFile, ann.loc, "@Native is not allowed on local functions");
        }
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
    bool savedInClass = m_state.inClass;
    TypeId savedStruct = m_state.currentStructType;
    SmartCastEnv savedSmartCasts = std::move(m_state.smartCasts);

    m_state.loops.clear();
    m_state.deferDepth = 0;
    m_state.deferLoopBases.clear();
    m_state.inStructCtorOrInit = false;
    m_state.inStructMutating = false;
    m_state.inClass = false;
    m_state.currentStructType = INVALID_TYPE_ID;
    m_state.smartCasts.entries.clear();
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
            if (!m_types.isSubtype(bodyHir->type, lfPtr->returnType) && bodyHir->type != m_types.nothingType()) {
                diagError(m_currentFile, decl.body->loc, "return type mismatch: expected '" + m_types.nameOf(lfPtr->returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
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
    m_state.activeLocalFuncs.pop_back();
    m_state.currentReturnType = savedRet;
    m_state.loops = std::move(savedLoops);
    m_state.deferDepth = savedDefer;
    m_state.deferLoopBases = std::move(savedDeferBases);
    m_state.inStructCtorOrInit = savedInCtor;
    m_state.inStructMutating = savedMut;
    m_state.inClass = savedInClass;
    m_state.currentStructType = savedStruct;
    m_state.smartCasts = std::move(savedSmartCasts);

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
        out->isLateinit = stmt.isLateinit;
        out->varName = stmt.varName;
        TypeId annotType = stmt.hasTypeAnnot ? resolveTypeName(stmt.typeAnnot, m_currentFile) : m_types.invalidType();
        TypeId finalType = annotType;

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

        if (stmt.initExpr) {
            auto initHir = checkExpr(*stmt.initExpr, annotType, false);
            if (!m_types.isValid(annotType)) {
                finalType = initHir->type;
                if (finalType == m_types.nothingType()) {
                    diagError(m_currentFile, stmt.loc, "cannot infer variable type from 'Nothing'");
                    finalType = m_types.invalidType();
                }
            } else if (m_types.isValid(initHir->type) && !m_types.isSubtype(initHir->type, annotType)) {
                diagError(m_currentFile, stmt.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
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

            if (m_types.isValid(srcType) && (m_types.get(srcType).kind == TypeKind::Struct || m_types.get(srcType).kind == TypeKind::Class)) {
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
                diagError(m_currentFile, stmt.loc, "destructuring requires a struct or data class providing 'componentN()' (got '" + m_types.nameOf(srcType) + "')");
            }

            if (m_types.isValid(annot) && m_types.isValid(hb.varType) && !m_types.isSubtype(hb.varType, annot)) {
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
            if (m_types.isValid(targetType) && m_types.isValid(rhsHir->type) && !m_types.isSubtype(rhsHir->type, targetType)) {
                diagError(m_currentFile, stmt.value->loc, "type mismatch: expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(rhsHir->type) + "'");
            }
        }
        TypeId rawRhsType = rhsHir->type;
        rhsHir = coerceExprToType(std::move(rhsHir), targetType, stmt.value->loc, nullptr);
        if (out->lvalue.rootKind == HirLValue::RootKind::Local) {
            m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->lvalue.rootId);
            if (out->lvalue.steps.empty() && stmt.assignOp == AssignOp::Assign && m_types.isValid(targetType) && m_types.isNullable(targetType) && m_types.isValid(rawRhsType) && !m_types.isNullable(rawRhsType) &&
                rawRhsType != m_types.nothingType()) {
                SmartCastFact assignFact;
                assignFact.narrowedType = rawRhsType;
                applyFactToEnv(m_state.smartCasts, SmartCastKey{SmartCastKey::RootKind::Local, out->lvalue.rootId, {}}, assignFact);
            }
        } else if (out->lvalue.rootKind == HirLValue::RootKind::This) {
            m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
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
        if (out->lvalue.rootKind == HirLValue::RootKind::Local) {
            m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, out->lvalue.rootId);
        } else if (out->lvalue.rootKind == HirLValue::RootKind::This) {
            m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::This, 0u);
        }
        return out;
    }
    case AstStmt::Kind::While: {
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
    case AstStmt::Kind::DoWhile: {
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
                if (m_types.isValid(elemType) && (m_types.get(elemType).kind == TypeKind::Struct || m_types.get(elemType).kind == TypeKind::Class)) {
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
    case AstStmt::Kind::LocalType:
        if (stmt.localType) {
            checkLocalOrAnonType(*stmt.localType, false, INVALID_TYPE_ID);
        }
        out->kind = HirStmt::Kind::Expr;
        out->expr = std::make_unique<HirExpr>();
        out->expr->kind = HirExpr::Kind::UnitLit;
        out->expr->loc = stmt.loc;
        out->expr->type = m_types.unitType();
        return out;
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
                    if (resolveTypeOrEnumVariant(ac.typeAnnot, subjType, m_currentFile, targetT, varOrd, asVariant)) {
                        if (!checkStaticTypeRelation(subjType, targetT, varOrd)) {
                            diagError(m_currentFile, ac.loc, "incompatible 'is' condition in 'when': '" + m_types.nameOf(subjType) + "' and '" + ac.typeAnnot.name + "'");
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
                        } else if (m_types.isSubtype(baseSubj, m_types.unwrapNullable(targetT))) {
                            coveredAllViaType = true;
                            if (m_types.isNullable(targetT)) {
                                coveredNull = true;
                            }
                        }
                        if (singleCond) {
                            SmartCastFact pf;
                            pf.narrowedType = targetT;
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
                                if (m_types.isNullable(subjType) && subjType != m_types.nullableNothingType()) {
                                    if (singleCond) {
                                        SmartCastFact nf;
                                        nf.narrowedType = m_types.unwrapNullable(subjType);
                                        applyWhenFact(nextNegEnv, nf);
                                    }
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
        he.body = checkExpr(*ae.body, expectedType, isStmtPosition);
        branchExitEnvs.push_back(m_state.smartCasts);
        branchDiverges.push_back(exprAlwaysDiverges(*he.body));
        cumNegEnv = std::move(nextNegEnv);

        if (!isStmtPosition) {
            TypeId bt = he.body->type;
            if (m_types.isValid(bt) && bt != m_types.nothingType()) {
                if (!m_types.isValid(resultType)) {
                    resultType = bt;
                } else if (resultType != bt) {
                    if (m_types.isValid(expectedType) && m_types.isSubtype(resultType, expectedType) && m_types.isSubtype(bt, expectedType)) {
                        resultType = expectedType;
                    } else {
                        TypeId common = commonBranchType(resultType, bt);
                        if (m_types.isValid(common)) {
                            resultType = common;
                        } else {
                            diagError(m_currentFile, ae.body->loc, "incompatible 'when' branch types: '" + m_types.nameOf(resultType) + "' and '" + m_types.nameOf(bt) + "'");
                        }
                    }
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
    } else {
        out->type = resultType;
        for (size_t ei = 0; ei < out->whenEntries.size(); ++ei) {
            auto& he = out->whenEntries[ei];
            if (he.body && !exprAlwaysDiverges(*he.body)) {
                he.body = coerceExprToType(std::move(he.body), out->type, he.body->loc, nullptr);
            }
        }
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
    if (!m_types.isValid(elemType) || elemType == m_types.unitType() || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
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
    if (m_types.isValid(out->arrayInitBody->type) && !m_types.isSubtype(out->arrayInitBody->type, elemType) && out->arrayInitBody->type != m_types.nothingType()) {
        diagError(m_currentFile, expr.trailingLambda->loc, "InlineArray initializer type mismatch: expected '" + m_types.nameOf(elemType) + "', got '" + m_types.nameOf(out->arrayInitBody->type) + "'");
    }
    out->arrayInitBody = coerceExprToType(std::move(out->arrayInitBody), elemType, expr.trailingLambda->loc, nullptr);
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

    bool explicitElemType = m_types.isValid(elemType);
    for (size_t i = 0; i < expr.callArgs.size(); ++i) {
        if (!expr.callArgs[i].name.empty()) {
            diagError(m_currentFile, expr.callArgs[i].loc, "named arguments are not allowed in 'inlineArrayOf'");
        }
        auto elemHir = checkExpr(*expr.callArgs[i].value, explicitElemType ? elemType : INVALID_TYPE_ID, false);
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

        // struct / class / object / companion 方法隐式 this 调用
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
            if (m_types.isValid(meta.companionTypeId)) {
                const auto& cmeta = m_structs[meta.companionTypeId];
                auto cmit = cmeta.methodOverloads.find(name);
                if (cmit != cmeta.methodOverloads.end()) {
                    uint32_t matchedId = INVALID_LIR_ID;
                    std::vector<uint32_t> evalMap;
                    if (matchOverload(cmit->second, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, name) == 0) {
                        const auto& sig = m_funcSigs[matchedId];
                        if (!m_funcChecked[matchedId] && sig.astDecl != nullptr) {
                            checkFunction(matchedId, *m_hirMod);
                        }
                        const auto& checkedSig = m_funcSigs[matchedId];
                        auto out = std::make_unique<HirExpr>();
                        out->kind = HirExpr::Kind::MethodCall;
                        out->loc = expr.loc;
                        out->symbolId = matchedId;
                        out->type = checkedSig.returnType;
                        auto sing = std::make_unique<HirExpr>();
                        sing->kind = HirExpr::Kind::GetSingleton;
                        sing->loc = expr.loc;
                        sing->symbolId = cmeta.singletonId;
                        sing->type = meta.companionTypeId;
                        out->object = std::move(sing);
                        out->callArgs = checkAndOrderCallArgs(expr.callArgs, checkedSig.paramTypes, checkedSig.paramNames, checkedSig.paramDefaults, true);
                        return out;
                    }
                }
            }
        }

        // struct / class / enum 构造函数与变体构造调用
        TypeId ctorTypeId = lookupNamedType(name);
        if (ctorTypeId != INVALID_TYPE_ID) {
            if (m_types.get(ctorTypeId).kind == TypeKind::Interface) {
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
            if (matchOverload(ctorCands, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, name) == 0) {
                const auto& sig = m_funcSigs[matchedId];
                out->symbolId = matchedId;
                std::vector<TypeId> userPT(sig.paramTypes.begin(), sig.paramTypes.begin() + static_cast<ptrdiff_t>(sig.paramTypes.size() - sig.captureTailCount));
                std::vector<std::string> userPN(sig.paramNames.begin(), sig.paramNames.begin() + static_cast<ptrdiff_t>(sig.paramNames.size() - sig.captureTailCount));
                std::vector<const AstExpr*> userPD(sig.paramDefaults.begin(), sig.paramDefaults.begin() + static_cast<ptrdiff_t>(sig.paramDefaults.size() - sig.captureTailCount));
                out->callArgs = checkAndOrderCallArgs(expr.callArgs, userPT, userPN, userPD, false);
            }
            return out;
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
                        out->enumVariantIndex = vIdx;
                        if (!vm.hasPayload) {
                            diagError(m_currentFile, expr.loc, "enum variant '" + name + "' takes no payload arguments and should be referenced without '()'");
                        } else {
                            std::vector<const AstExpr*> defs(vm.fieldTypes.size(), nullptr);
                            std::vector<HirCallArgInit> ordered = checkAndOrderCallArgs(expr.callArgs, vm.fieldTypes, vm.fieldNames, defs, false);
                            if (expr.callArgs.size() != vm.fieldTypes.size()) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + name + "' expects " + std::to_string(vm.fieldTypes.size()) + " argument(s), got " + std::to_string(expr.callArgs.size()));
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
        if (sig.isBuiltin && sig.name == "panic") {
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
        // 检查是否为嵌套类型构造 `Outer.Inner(...)`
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
            // 仅当根名称不是局部/全局变量时解析为嵌套类型构造
            size_t dotPos = qualPath.find('.');
            std::string rootName = (dotPos == std::string::npos) ? qualPath : qualPath.substr(0, dotPos);
            bool shadowed = (lookupLocal(rootName) != nullptr || lookupGlobal(rootName) != nullptr);
            if (!shadowed) {
                TypeId nestedTid = lookupNamedType(qualPath);
                if (nestedTid != INVALID_TYPE_ID) {
                    if (m_types.get(nestedTid).kind == TypeKind::Interface) {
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
                    if (matchOverload(ctorCands, expr.callArgs, nullptr, matchedId, evalMap, expr.loc, qualPath) == 0) {
                        const auto& sig = m_funcSigs[matchedId];
                        out->symbolId = matchedId;
                        out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, false);
                    }
                    return out;
                }
                size_t lastDot = qualPath.rfind('.');
                if (lastDot != std::string::npos) {
                    std::string enumPath = qualPath.substr(0, lastDot);
                    std::string varName = qualPath.substr(lastDot + 1);
                    TypeId enumTid = lookupNamedType(enumPath);
                    if (enumTid != INVALID_TYPE_ID && m_types.get(enumTid).kind == TypeKind::Enum) {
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
                            std::vector<HirCallArgInit> ordered = checkAndOrderCallArgs(expr.callArgs, vm.fieldTypes, vm.fieldNames, defs, false);
                            if (expr.callArgs.size() != vm.fieldTypes.size()) {
                                diagError(m_currentFile, expr.loc, "enum variant '" + qualPath + "' expects " + std::to_string(vm.fieldTypes.size()) + " argument(s), got " + std::to_string(expr.callArgs.size()));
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

        auto recv = checkExpr(*mem.object, INVALID_TYPE_ID, false);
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

        TypeId unwrapped = m_types.unwrapNullable(recvType);
        uint32_t tmpId = allocLocalId();
        auto tmpRef = std::make_unique<HirExpr>();
        tmpRef->kind = HirExpr::Kind::LocalRef;
        tmpRef->loc = mem.object->loc;
        tmpRef->type = unwrapped;
        tmpRef->symbolId = tmpId;

        TypeId actionExp = m_types.isValid(expectedType) ? m_types.unwrapNullable(expectedType) : INVALID_TYPE_ID;
        auto action = checkCallOnMemberExpr(expr, std::move(tmpRef), mem.name, mem.object.get(), actionExp);

        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::SafeCall;
        out->loc = expr.loc;
        out->safeTempLocalId = tmpId;
        out->object = std::move(recv);
        out->safeIsMutatingCall = action->isMutatingCall;
        if (action->isMutatingCall) {
            out->mutatingLValue = std::move(action->mutatingLValue);
            action->isMutatingCall = false;
        }
        TypeId actType = action->type;
        out->safeAction = std::move(action);
        if (!m_types.isValid(actType)) {
            out->type = m_types.invalidType();
        } else if (actType == m_types.nothingType()) {
            out->type = m_types.nullableNothingType();
        } else {
            out->type = m_types.isNullable(actType) ? actType : m_types.internNullable(actType);
        }
        return out;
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

    TypeKind rKind = m_types.get(recvType).kind;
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
            const InterfaceMethodSig* matched = nullptr;
            for (const auto* cand : cands) {
                if (cand->paramTypes.size() == expr.callArgs.size()) {
                    matched = cand;
                    break;
                }
            }
            if (matched == nullptr) {
                diagError(m_currentFile, expr.loc, "no overload of interface method '" + mName + "' matches argument count");
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            std::vector<TypeId> pTypes = matched->paramTypes;
            std::vector<std::string> pNames = matched->paramNames;
            std::vector<const AstExpr*> pDefs(pTypes.size(), nullptr);
            auto out = std::make_unique<HirExpr>();
            out->kind = HirExpr::Kind::VirtualCall;
            out->loc = expr.loc;
            out->type = matched->returnType;
            out->vslotHash = matched->slotHash;
            out->object = std::move(recv);
            out->callArgs = checkAndOrderCallArgs(expr.callArgs, pTypes, pNames, pDefs, false);
            return out;
        }
    }

    if (rKind == TypeKind::Struct || rKind == TypeKind::Class || rKind == TypeKind::Enum) {
        const auto& meta = m_structs[recvType];
        if (meta.isData && rKind != TypeKind::Enum && mName == "copy") {
            const auto& psig = m_funcSigs[meta.primaryCtorFuncId];
            size_t userParamCount = psig.paramTypes.size() - meta.captures.size();
            std::vector<bool> assigned(userParamCount, false);
            std::vector<HirCallArgInit> explicitArgs;
            for (size_t ai = 0; ai < expr.callArgs.size(); ++ai) {
                const auto& ca = expr.callArgs[ai];
                size_t targetPi = ai;
                if (!ca.name.empty()) {
                    targetPi = userParamCount;
                    for (size_t pi = 0; pi < userParamCount; ++pi) {
                        if (psig.paramNames[pi] == ca.name) {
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
                TypeId expected = psig.paramTypes[targetPi];
                auto valHir = checkExpr(*ca.value, expected, false);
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
            if (m_funcSigs[matchedId].visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(recvType)) {
                diagError(m_currentFile, expr.loc, "cannot call private method '" + mName + "' on type '" + m_types.nameOf(recvType) + "'");
            }
            if (!m_funcChecked[matchedId] && m_funcSigs[matchedId].astDecl != nullptr) {
                checkFunction(matchedId, *m_hirMod);
            }
            const auto& sig = m_funcSigs[matchedId];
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
            out->object = std::move(recv);
            out->type = sig.returnType;
            out->callArgs = checkAndOrderCallArgs(expr.callArgs, sig.paramTypes, sig.paramNames, sig.paramDefaults, true);
            return out;
        }
    }

    if (mName == "toString" && expr.callArgs.empty()) {
        auto out = std::make_unique<HirExpr>();
        out->kind = (rKind == TypeKind::AnyRef || rKind == TypeKind::Interface) ? HirExpr::Kind::AnyToString : HirExpr::Kind::ToString;
        out->loc = expr.loc;
        out->type = m_types.stringType();
        out->operand = std::move(recv);
        return out;
    }
    if (mName == "hashCode" && expr.callArgs.empty()) {
        auto out = std::make_unique<HirExpr>();
        out->kind = (rKind == TypeKind::AnyRef || rKind == TypeKind::Interface) ? HirExpr::Kind::AnyHashCode : HirExpr::Kind::HashCode;
        out->loc = expr.loc;
        out->type = m_types.intType();
        out->operand = std::move(recv);
        return out;
    }
    if (mName == "equals" && expr.callArgs.size() == 1 && expr.callArgs[0].name.empty()) {
        bool dynEq = (rKind == TypeKind::AnyRef || rKind == TypeKind::Interface);
        TypeId expRhs = dynEq ? m_types.internNullable(m_types.anyRefType()) : recvType;
        auto rhs = checkExpr(*expr.callArgs[0].value, expRhs, false);
        if (!dynEq && m_types.isValid(rhs->type) && !m_types.isSubtype(rhs->type, recvType) && rhs->type != m_types.nothingType()) {
            diagError(m_currentFile, expr.callArgs[0].loc, "type mismatch in 'equals': expected '" + m_types.nameOf(recvType) + "', got '" + m_types.nameOf(rhs->type) + "'");
        } else if (dynEq && m_types.isValid(rhs->type) && !m_types.isReference(rhs->type) && rhs->type != m_types.nothingType() && rhs->type != m_types.nullableNothingType()) {
            diagError(m_currentFile, expr.callArgs[0].loc, "type mismatch in 'equals': expected reference type, got '" + m_types.nameOf(rhs->type) + "'");
        }
        rhs = coerceExprToType(std::move(rhs), expRhs, expr.callArgs[0].loc, nullptr);
        auto out = std::make_unique<HirExpr>();
        out->kind = dynEq ? HirExpr::Kind::AnyEquals : HirExpr::Kind::Equals;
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

std::unique_ptr<HirExpr> TypeChecker::checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition) {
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
    case AstExpr::Kind::StringTemplate: {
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
                toStr->kind = (ek == TypeKind::AnyRef || ek == TypeKind::Interface) ? HirExpr::Kind::AnyToString : HirExpr::Kind::ToString;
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
        return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
    }
    case AstExpr::Kind::ObjectExpr: {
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
            } else if (sups.size() > 1) {
                if (m_types.isValid(expectedType) && m_types.isSubtype(anonTid, expectedType)) {
                    resType = expectedType;
                } else {
                    diagError(m_currentFile, expr.loc, "cannot infer type for anonymous object implementing multiple interfaces; specify expected type");
                    resType = m_types.anyRefType();
                }
            }
        }
        out->kind = HirExpr::Kind::StructConstruct;
        out->symbolId = meta.primaryCtorFuncId;
        out->type = resType;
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
        if (m_state.inAccessor && expr.name == "field") {
            if (!m_state.activePropHasBackingField) {
                diagError(m_currentFile, expr.loc, "property has no backing field");
                out->kind = HirExpr::Kind::LocalRef;
                out->type = m_types.invalidType();
                return out;
            }
            auto thisRef = std::make_unique<HirExpr>();
            thisRef->kind = HirExpr::Kind::ThisRef;
            thisRef->loc = expr.loc;
            thisRef->type = m_state.currentStructType;
            out->kind = m_state.inClass ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
            out->object = std::move(thisRef);
            out->fieldIndex = m_state.activePropFieldIdx;
            out->type = m_state.activePropType;
            return out;
        }
        auto makeThisPropRead = [&](const StructMeta& meta, TypeId ownerId, bool forceLocalSelf) -> std::unique_ptr<HirExpr> {
            auto pit = meta.props.find(expr.name);
            if (pit == meta.props.end()) {
                return nullptr;
            }
            const auto& pm = pit->second;
            bool isCls = (m_types.get(ownerId).kind == TypeKind::Class);
            auto thisRef = std::make_unique<HirExpr>();
            if (forceLocalSelf || (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID)) {
                thisRef->kind = HirExpr::Kind::LocalRef;
                thisRef->symbolId = m_state.ctorSelfLocalId;
            } else {
                thisRef->kind = HirExpr::Kind::ThisRef;
            }
            thisRef->loc = expr.loc;
            thisRef->type = ownerId;
            auto res = std::make_unique<HirExpr>();
            res->loc = expr.loc;
            res->type = pm.type;
            if (pm.hasCustomGetter) {
                if (!m_funcChecked[pm.getterFuncId] && pm.astField != nullptr) {
                    // getter body checked in checkPropertyAccessors; returnType may be inferred there if needed
                }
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
            return wrapWithSmartCastIfNeeded(std::move(res), m_state.smartCasts);
        };

        bool crossedFunc = false;
        uint32_t capId = INVALID_LIR_ID;
        bool crossedType = false;
        uint32_t typeCapIdx = INVALID_LIR_ID;
        if (const LocalBinding* lb = lookupLocal(expr.name, &crossedFunc, &capId, &crossedType, &typeCapIdx)) {
            if (crossedType) {
                if (!lb->isVal && !lb->isParam) {
                    diagError(m_currentFile, expr.loc, "local class or anonymous object cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 Phase 4 closures)");
                    out->kind = HirExpr::Kind::LocalRef;
                    out->type = lb->type;
                    return out;
                }
                // 局部类型内通过隐式 this 的捕获字段读取外层只读 val/参数
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirExpr::Kind::LocalRef : HirExpr::Kind::ThisRef;
                thisRef->symbolId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
                thisRef->type = m_state.activeLocalTypes.back().typeId;
                out->kind = (m_types.get(thisRef->type).kind == TypeKind::Class) ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
                out->object = std::move(thisRef);
                out->fieldIndex = typeCapIdx;
                out->type = lb->type;
                return out;
            }
            if (crossedFunc && !lb->isVal && !lb->isParam) {
                diagError(m_currentFile, expr.loc, "local function cannot capture mutable 'var' variable '" + expr.name + "' (requires M2 closures)");
                out->kind = HirExpr::Kind::LocalRef;
                out->type = lb->type;
                return out;
            }
            if (crossedFunc && capId != INVALID_LIR_ID) {
                out->kind = HirExpr::Kind::ParamRef;
                out->symbolId = capId;
                out->type = lb->type;
                return out;
            }
            out->kind = lb->isParam ? HirExpr::Kind::ParamRef : HirExpr::Kind::LocalRef;
            out->symbolId = lb->id;
            out->type = lb->type;
            if (lb->isLateinit) {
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
        if (m_types.isValid(m_state.currentStructType)) {
            const auto& meta = m_structs[m_state.currentStructType];
            if (auto r = makeThisPropRead(meta, m_state.currentStructType, m_state.inStructCtorOrInit)) {
                return r;
            }
            if (meta.isEnum) {
                if (expr.name == "name" || expr.name == "ordinal") {
                    auto thisRef = std::make_unique<HirExpr>();
                    thisRef->kind = HirExpr::Kind::ThisRef;
                    thisRef->loc = expr.loc;
                    thisRef->type = m_state.currentStructType;
                    out->kind = (expr.name == "name") ? HirExpr::Kind::EnumName : HirExpr::Kind::EnumOrdinal;
                    out->type = (expr.name == "name") ? m_types.stringType() : m_types.intType();
                    out->object = std::move(thisRef);
                    return out;
                }
                const SmartCastFact* thisFact = m_state.smartCasts.find(SmartCastKey{SmartCastKey::RootKind::This, 0u, {}});
                if (thisFact && thisFact->enumVariantOrdinal >= 0 && static_cast<size_t>(thisFact->enumVariantOrdinal) < meta.enumVariants.size()) {
                    const auto& vm = meta.enumVariants[static_cast<size_t>(thisFact->enumVariantOrdinal)];
                    for (size_t fi = 0; fi < vm.fieldNames.size(); ++fi) {
                        if (vm.fieldNames[fi] == expr.name) {
                            auto thisRef = std::make_unique<HirExpr>();
                            thisRef->kind = HirExpr::Kind::ThisRef;
                            thisRef->loc = expr.loc;
                            thisRef->type = m_state.currentStructType;
                            out->kind = HirExpr::Kind::EnumFieldAccess;
                            out->object = std::move(thisRef);
                            out->enumVariantIndex = vm.ordinal;
                            out->fieldIndex = vm.variantFieldIndices[fi];
                            out->symbolId = vm.physicalFieldIndices[fi];
                            out->type = vm.fieldTypes[fi];
                            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
                        }
                    }
                }
            }
            if (m_types.isValid(meta.companionTypeId)) {
                const auto& cmeta = m_structs[meta.companionTypeId];
                auto cpit = cmeta.props.find(expr.name);
                if (cpit != cmeta.props.end()) {
                    const auto& pm = cpit->second;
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
        if (const GlobalInfo* gb = lookupGlobal(expr.name)) {
            if (m_state.inGlobalInit && !gb->initialized && !gb->isConst && !gb->isLateinit) {
                diagError(m_currentFile, expr.loc, "top-level variable '" + expr.name + "' referenced before initialization");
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
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = cmeta.singletonId;
                    out->type = im.companionTypeId;
                    return out;
                }
            } else {
                const auto& tmeta = m_structs[namedTid];
                if (tmeta.isSingleton) {
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = tmeta.singletonId;
                    out->type = namedTid;
                    return out;
                }
                if (m_types.isValid(tmeta.companionTypeId)) {
                    const auto& cmeta = m_structs[tmeta.companionTypeId];
                    out->kind = HirExpr::Kind::GetSingleton;
                    out->symbolId = cmeta.singletonId;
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
    case AstExpr::Kind::MemberAccess: {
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
    case AstExpr::Kind::SafeMemberAccess: {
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
        TypeId unwrapped = m_types.unwrapNullable(recvType);
        uint32_t tmpId = allocLocalId();
        auto tmpRef = std::make_unique<HirExpr>();
        tmpRef->kind = HirExpr::Kind::LocalRef;
        tmpRef->loc = expr.object->loc;
        tmpRef->type = unwrapped;
        tmpRef->symbolId = tmpId;

        auto action = checkMemberAccessOnExpr(expr.loc, expr.name, std::move(tmpRef));
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::SafeMemberAccess;
        out->loc = expr.loc;
        out->safeTempLocalId = tmpId;
        out->object = std::move(recv);
        TypeId actType = action->type;
        out->safeAction = std::move(action);
        if (!m_types.isValid(actType)) {
            out->type = m_types.invalidType();
        } else if (actType == m_types.nothingType()) {
            out->type = m_types.nullableNothingType();
        } else {
            out->type = m_types.isNullable(actType) ? actType : m_types.internNullable(actType);
        }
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
    case AstExpr::Kind::NullAssert: {
        auto operand = checkExpr(*expr.operand, INVALID_TYPE_ID, false);
        TypeId opType = operand->type;
        if (!m_types.isValid(opType) || opType == m_types.nothingType()) {
            return operand;
        }
        if (!m_types.isNullable(opType)) {
            return operand;
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::NullAssert;
        out->loc = expr.loc;
        out->type = m_types.unwrapNullable(opType);
        out->operand = std::move(operand);
        return out;
    }
    case AstExpr::Kind::Propagate: {
        auto operand = checkExpr(*expr.operand, INVALID_TYPE_ID, false);
        TypeId opType = operand->type;
        if (!m_types.isValid(opType)) {
            return operand;
        }
        if (!m_types.isNullable(opType)) {
            diagError(m_currentFile, expr.loc, "postfix '?' requires a nullable operand, got '" + m_types.nameOf(opType) + "'");
            return operand;
        }
        if (m_state.deferDepth > 0) {
            diagError(m_currentFile, expr.loc, "postfix '?' cannot be used inside 'defer'");
        }
        if (m_state.inGlobalInit || !m_types.isValid(m_state.currentReturnType) || !m_types.isNullable(m_state.currentReturnType)) {
            diagError(m_currentFile, expr.loc, "postfix '?' requires enclosing function to have a nullable return type");
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Propagate;
        out->loc = expr.loc;
        out->type = m_types.unwrapNullable(opType);
        out->castTargetType = m_state.currentReturnType;
        out->operand = std::move(operand);
        return out;
    }
    case AstExpr::Kind::TypeCheck: {
        const AstExpr* targetOperand = expr.lhs ? expr.lhs.get() : expr.operand.get();
        auto lhs = checkExpr(*targetOperand, INVALID_TYPE_ID, false);
        TypeId targetT = INVALID_TYPE_ID;
        int32_t varOrd = -1;
        bool asVariant = false;
        if (resolveTypeOrEnumVariant(expr.targetType, lhs->type, m_currentFile, targetT, varOrd, asVariant)) {
            if (!checkStaticTypeRelation(lhs->type, targetT, varOrd)) {
                diagError(m_currentFile, expr.loc, "incompatible type check: '" + m_types.nameOf(lhs->type) + "' can never be '" + expr.targetType.name + "'");
            }
        }
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::TypeCheck;
        out->loc = expr.loc;
        out->type = m_types.booleanType();
        out->object = std::move(lhs);
        out->castTargetType = targetT;
        out->checkEnumVariantOrdinal = varOrd;
        out->isNegatedCheck = expr.isNegatedCheck;
        return out;
    }
    case AstExpr::Kind::TypeCast: {
        const AstExpr* targetOperand = expr.lhs ? expr.lhs.get() : expr.operand.get();
        auto lhs = checkExpr(*targetOperand, INVALID_TYPE_ID, false);
        TypeId targetT = INVALID_TYPE_ID;
        int32_t varOrd = -1;
        bool asVariant = false;
        if (resolveTypeOrEnumVariant(expr.targetType, lhs->type, m_currentFile, targetT, varOrd, asVariant)) {
            if (asVariant) {
                diagError(m_currentFile, expr.loc, "enum variant '" + expr.targetType.name + "' is not a standalone type and cannot be used with 'as'/'as?'; use 'is' or 'when' instead");
                targetT = INVALID_TYPE_ID;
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
        if (!m_types.isValid(targetT)) {
            out->type = m_types.invalidType();
        } else if (expr.isSafeCast) {
            out->type = m_types.isNullable(targetT) ? targetT : m_types.internNullable(targetT);
        } else {
            out->type = targetT;
        }
        return out;
    }
    case AstExpr::Kind::Binary: {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::Binary;
        out->loc = expr.loc;

        // 空合并运算符 ?:
        if (expr.binaryOp == BinaryOp::Elvis) {
            TypeId lhsExp = m_types.isValid(expectedType) ? m_types.internNullable(expectedType) : INVALID_TYPE_ID;
            auto lhsHir = checkExpr(*expr.lhs, lhsExp, false);
            TypeId lt = lhsHir->type;
            TypeId rhsExp = m_types.isValid(expectedType) ? expectedType : (m_types.isValid(lt) ? m_types.unwrapNullable(lt) : INVALID_TYPE_ID);
            auto rhsHir = checkExpr(*expr.rhs, rhsExp, false);
            TypeId rt = rhsHir->type;
            TypeId resType = m_types.invalidType();
            if (m_types.isValid(lt) && m_types.isValid(rt)) {
                if (lt == m_types.nothingType()) {
                    resType = lt;
                } else if (lt == m_types.nullableNothingType()) {
                    resType = rt;
                } else if (rt == m_types.nothingType()) {
                    resType = m_types.unwrapNullable(lt);
                } else {
                    resType = commonBranchType(m_types.unwrapNullable(lt), rt);
                    if (!m_types.isValid(resType)) {
                        diagError(m_currentFile, expr.loc, "incompatible types in '?:' operator: '" + m_types.nameOf(lt) + "' and '" + m_types.nameOf(rt) + "'");
                    }
                }
            }
            rhsHir = coerceExprToType(std::move(rhsHir), resType, expr.rhs->loc, nullptr);
            out->kind = HirExpr::Kind::Elvis;
            out->object = std::move(lhsHir);
            out->fallbackExpr = std::move(rhsHir);
            out->type = resType;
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
                useAnyEq = (!isRefOp) && (lk == TypeKind::AnyRef || rk == TypeKind::AnyRef || lk == TypeKind::Interface || rk == TypeKind::Interface);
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
        ConditionFacts cf = extractConditionFacts(out->cond.get(), m_state.smartCasts);

        if (!expr.elseBranch) {
            if (!isStmtPosition) {
                diagError(m_currentFile, expr.loc, "'if' used as an expression must have an 'else' branch");
            }
            m_state.smartCasts = std::move(cf.whenTrue);
            out->thenBranch = checkExpr(*expr.thenBranch, m_types.unitType(), true);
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
        out->thenBranch = checkExpr(*expr.thenBranch, expectedType, isStmtPosition);
        SmartCastEnv thenExitEnv = std::move(m_state.smartCasts);

        m_state.smartCasts = std::move(cf.whenFalse);
        out->elseBranch = checkExpr(*expr.elseBranch, expectedType, isStmtPosition);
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
        } else if (et == m_types.nothingType()) {
            out->type = tt;
        } else if (tt == et) {
            out->type = tt;
        } else if (m_types.isValid(expectedType) && m_types.isSubtype(tt, expectedType) && m_types.isSubtype(et, expectedType)) {
            out->type = expectedType;
        } else {
            TypeId common = commonBranchType(tt, et);
            if (m_types.isValid(common)) {
                out->type = common;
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
                } else if (m_types.isValid(out->returnValue->type) && !m_types.isSubtype(out->returnValue->type, m_state.currentReturnType)) {
                    diagError(m_currentFile, expr.returnValue->loc, "return type mismatch: expected '" + m_types.nameOf(m_state.currentReturnType) + "', got '" + m_types.nameOf(out->returnValue->type) + "'");
                }
                out->returnValue = coerceExprToType(std::move(out->returnValue), m_state.currentReturnType, expr.returnValue->loc, nullptr);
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
    TypeKind ok = m_types.get(objType).kind;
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
            out->vslotHash = ipm->slotHashGet;
            out->object = std::move(objHir);
            out->type = ipm->type;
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
            if (pm.visibility == AstVisibility::Private && !isSameOrNestedTypeAccess(objType)) {
                diagError(m_currentFile, loc, "cannot access private property '" + name + "' on type '" + m_types.nameOf(objType) + "'");
            }
            if (pm.hasCustomGetter) {
                out->kind = HirExpr::Kind::PropGetCall;
                out->symbolId = pm.getterFuncId;
                out->object = std::move(objHir);
                out->type = m_types.isValid(pm.type) ? pm.type : m_funcSigs[pm.getterFuncId].returnType;
            } else {
                out->kind = (ok == TypeKind::Class) ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
                out->object = std::move(objHir);
                out->fieldIndex = pm.physicalFieldIndex;
                out->type = pm.type;
                if (pm.isLateinit) {
                    auto chk = std::make_unique<HirExpr>();
                    chk->kind = HirExpr::Kind::LateinitCheck;
                    chk->loc = loc;
                    chk->type = out->type;
                    chk->lateinitPropName = name;
                    chk->object = std::move(out);
                    out = std::move(chk);
                }
            }
            return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
        }
    }
    diagError(m_currentFile, loc, "unresolved member '" + name + "' on type '" + m_types.nameOf(objType) + "'");
    out->kind = HirExpr::Kind::FieldAccess;
    out->type = m_types.invalidType();
    return out;
}

} // namespace yk
