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

// 左操作数或 when 主体已经读取，后续求值若改写其来源，比较结果不再能收窄原绑定
static bool rewritesSmartCastRoot(const HirExpr& expr, const auto& key) {
    using Root = decltype(key.rootKind);
    bool written = false;
    walkHir(expr, [&]<class N>(const N& node) {
        if constexpr (std::is_same_v<N, HirLValue>) {
            written |= (key.rootKind == Root::Local && node.rootKind == HirLValue::RootKind::Local && node.rootId == key.rootId) || (key.rootKind == Root::This && node.rootKind == HirLValue::RootKind::This);
        }
        return !written && !std::is_same_v<N, HirFunction>;
    });
    return written;
}

TypeChecker::ConditionFacts TypeChecker::extractConditionFacts(const HirExpr* cond, const SmartCastEnv& baseEnv) {
    ConditionFacts cf;
    cf.computed = true;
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
            return sub;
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
        if (isMut && target == cond->lhs.get() && cond->rhs->kind != HirExpr::Kind::NullLit && rewritesSmartCastRoot(*cond->rhs, key))
            return cf;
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
    // 默认值写入接收者或前序形参的字段时，根也要参与调用槽改写，不能借用调用者同号的 this 或局部量
    auto receiverIsExpression = [&](const EnclosingThisCtx& ctx) { return ctx.isParam && (ctx.localId != 0u || (!m_activeDefaults.empty() && !ctx.isMutating && !ctx.isCtorOrInit)); };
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
        if (crossed || receiverIsExpression(tctx)) {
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
            if (crossed || receiverIsExpression(tctx)) {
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
            if (crossed || (lb->isParam && !m_activeDefaults.empty())) {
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
                    const PropMeta* ipm = interfaceProperty(tctx.structType, expr.name);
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
                        st.isVirtual = !ipm->isVal;
                        st.getterIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
                        st.vcallIfaceHash = st.isVirtual ? st.getterIfaceHash : 0;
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
            const PropMeta* ipm = interfaceProperty(baseType, expr.name);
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
            st.isVirtual = !ipm->isVal;
            st.getterIfaceHash = m_types.get(ipm->declaringInterface).typeHash;
            st.vcallIfaceHash = st.isVirtual ? st.getterIfaceHash : 0;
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
        st.isVirtual = setM.found && setM.isVirtual;
        st.vcallIfaceHash = st.isVirtual ? setM.ifaceHash : 0;
        st.getterIfaceHash = getM.found && getM.isVirtual ? getM.ifaceHash : 0;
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

std::vector<TypeChecker::InlineArgMode> TypeChecker::inlineArgModes(const FuncSig* sig) const {
    if (!sig || !sig->isInline)
        return {};
    std::vector<InlineArgMode> modes(sig->paramTypes.size());
    for (size_t i = 0; i < modes.size(); ++i) {
        TypeId t = sig->paramTypes[i];
        if ((i < sig->paramIsNoinline.size() && sig->paramIsNoinline[i]) || !m_types.isValid(t) || m_types.get(m_types.unwrapNullable(t)).kind != TypeKind::Function)
            continue;
        modes[i] = i < sig->paramIsCrossinline.size() && sig->paramIsCrossinline[i] ? InlineArgMode::Crossinline : InlineArgMode::Direct;
    }
    return modes;
}

// 显式实参与默认实参共用直接展开、转交及捕获限制
std::unique_ptr<HirExpr> TypeChecker::checkArgumentValue(const AstExpr& expr, TypeId expectedType, SymTypeId expectedSym, const std::string& label, InlineArgMode mode) {
    if (expr.kind == AstExpr::Kind::Lambda && (mode != InlineArgMode::Ordinary || !label.empty())) {
        ExpectedSymScope symScope(*this, expectedSym);
        return checkLambdaExpr(expr, expectedType, label, mode != InlineArgMode::Ordinary, mode == InlineArgMode::Crossinline);
    }
    bool savedAllowForward = m_state.allowingInlineParamForward;
    if (mode != InlineArgMode::Ordinary && expr.kind == AstExpr::Kind::Ident) {
        if (const LocalBinding* fwd = lookupLocal(expr.name); fwd && fwd->isInlinedFuncParam && mode == InlineArgMode::Crossinline && !fwd->isCrossinlineFuncParam)
            diagError(m_currentFile, expr.loc, "cannot pass non-crossinline inline parameter '" + expr.name + "' to a 'crossinline' parameter");
        m_state.allowingInlineParamForward = true;
    }
    auto result = checkExpr(expr, expectedType, false, expectedSym);
    m_state.allowingInlineParamForward = savedAllowForward;
    return result;
}

std::unique_ptr<HirExpr> TypeChecker::checkDefaultExprImpl(const AstExpr& expr, TypeId expectedType, const std::vector<TypeId>& paramTypes, const std::vector<std::string>& paramNames, size_t maxParamIdx,
                                                           const std::vector<SymTypeId>& paramSyms, bool canSuspend, const std::vector<InlineArgMode>& modes, const LocalDefaultScope* lexical) {
    if (std::ranges::find(m_activeDefaults, &expr) != m_activeDefaults.end()) {
        diagError(m_currentFile, expr.loc, "recursive default argument expansion");
        auto invalid = std::make_unique<HirExpr>();
        invalid->loc = expr.loc;
        invalid->type = m_types.invalidType();
        return invalid;
    }
    m_activeDefaults.push_back(&expr);
    // 默认实参按声明环境解析名字和挂起能力，其临时局部值实际保存在调用者的函数、局部函数或 Lambda 中
    const uint32_t localBase = localIdCounter();
    // 绑定期间参数与局部量共用智能转换键，不能让此前声明的参数与调用方新分配的局部量重号
    const uint32_t paramBase = lexical ? localBase : 0u;
    const uint32_t bindingBase = std::max(localBase, paramBase + static_cast<uint32_t>(maxParamIdx));
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    auto swapCaptures = [&] {
        std::swap(saved.activeLocalFuncs, m_state.activeLocalFuncs);
        std::swap(saved.activeLocalTypes, m_state.activeLocalTypes);
        std::swap(saved.activeLambdas, m_state.activeLambdas);
        std::swap(saved.captureBarriers, m_state.captureBarriers);
        std::swap(saved.lexicalPathStack, m_state.lexicalPathStack);
        std::swap(saved.allDeclCounts, m_state.allDeclCounts);
        std::swap(saved.createdLocalTypes, m_state.createdLocalTypes);
        std::swap(saved.nextDeclScopeToken, m_state.nextDeclScopeToken);
    };
    if (lexical) {
        m_state.scopes = lexical->scopes;
        m_state.localFuncScopes = lexical->functions;
        m_state.localTypeScopes = lexical->types;
        m_state.enclosingThisStack = lexical->receivers;
        // 调用者可能在更深的 Lambda 或局部函数内。保留其捕获屏障的深度，但不让内层同名声明遮蔽定义方
        while (m_state.scopes.size() < saved.scopes.size())
            pushScope();
        swapCaptures();
        m_state.declScopeToken = m_state.nextDeclScopeToken++;
        m_state.currentFuncAstDecl = saved.currentFuncAstDecl;
        m_state.currentFuncTypeParams = saved.currentFuncTypeParams;
    }
    localIdCounter() = bindingBase;
    m_state.forbidPrivateDeps = saved.forbidPrivateDeps;
    m_state.privateDepContext = saved.privateDepContext;
    m_state.inPublicInline = saved.inPublicInline;
    m_state.inSuspend = canSuspend;
    // 默认值可能自己声明并捕获可变局部量，不能借用调用者或被调函数体的装箱结果
    collectBoxedVarDeclsForExpr(&expr);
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
        lb.id = paramBase + static_cast<uint32_t>(i);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = paramTypes[i];
        lb.symType = symOfParam(i);
        lb.isInlinedFuncParam = i < modes.size() && modes[i] != InlineArgMode::Ordinary;
        lb.isCrossinlineFuncParam = i < modes.size() && modes[i] == InlineArgMode::Crossinline;
        declareLocal(paramNames[i], lb, expr.loc);
        if (paramNames[i] == "this") {
            bool thisIsCls = m_types.isValid(paramTypes[i]) && !m_types.isNullable(paramTypes[i]) && m_types.get(paramTypes[i]).kind == TypeKind::Class;
            m_state.enclosingThisStack.push_back(
                EnclosingThisCtx{paramTypes[i], m_state.scopes.size() - 1, static_cast<uint32_t>(i), true, thisIsCls, false, false, m_types.nameOf(paramTypes[i]), "", false, collectDslMarkersForType(paramTypes[i]), symOfParam(i)});
        }
    }
    const auto previousFuncs = m_localFuncs.size();
    auto res = checkArgumentValue(expr, expectedType, symOfParam(maxParamIdx), {}, maxParamIdx < modes.size() ? modes[maxParamIdx] : InlineArgMode::Ordinary);
    // 直接读取由本次调用的参数槽提供。词法作用域中的外围参数仍由调用者提供
    auto parameter = [&](const HirExpr& node) -> uint32_t {
        if (!lexical && node.kind == HirExpr::Kind::ThisRef && maxParamIdx)
            return 0;
        if (node.kind == HirExpr::Kind::ParamRef && node.symbolId >= paramBase && node.symbolId - paramBase < maxParamIdx)
            return node.symbolId - paramBase;
        return INVALID_LIR_ID;
    };
    if (res && maxParamIdx)
        rewriteDefaultRefs(*res, [&](HirExpr& node) {
            if (auto slot = parameter(node); slot != INVALID_LIR_ID) {
                node.kind = HirExpr::Kind::CallArgParamRef;
                node.symbolId = slot;
            }
        });

    // 局部函数的捕获和嵌套默认值不能直接读取外层调用槽。只为跨过该边界的实参建立局部绑定
    if (res && m_localFuncs.size() != previousFuncs && maxParamIdx) {
        std::vector<uint32_t> captures(maxParamIdx, INVALID_LIR_ID);
        std::unique_ptr<HirExpr> scope;
        auto capture = [&](uint32_t slot) {
            auto& local = captures[slot];
            if (local != INVALID_LIR_ID)
                return local;
            if (!scope) {
                scope = std::make_unique<HirExpr>();
                scope->kind = HirExpr::Kind::Block;
                scope->type = res->type;
                scope->symType = res->symType;
                scope->loc = res->loc;
            }
            auto vd = std::make_unique<HirStmt>();
            vd->kind = HirStmt::Kind::VarDecl;
            vd->loc = expr.loc;
            vd->isVal = true;
            vd->varId = local = allocLocalId();
            vd->varType = paramTypes[slot];
            vd->varName = paramNames[slot];
            vd->value = std::make_unique<HirExpr>();
            vd->value->kind = HirExpr::Kind::CallArgParamRef;
            vd->value->symbolId = slot;
            vd->value->type = vd->varType;
            vd->value->symType = symOfParam(slot);
            vd->value->loc = expr.loc;
            scope->stmts.push_back(std::move(vd));
            return local;
        };
        transformHir(
            *res, [](auto&) {},
            [&]<class N>(N& node) {
                if constexpr (std::is_same_v<N, HirFunction>) {
                    for (auto& c : node.captures) {
                        if (!c.outerIsParam || c.outerVarId < paramBase || c.outerVarId - paramBase >= maxParamIdx)
                            continue;
                        c.outerVarId = capture(c.outerVarId - paramBase);
                        c.outerIsParam = false;
                    }
                    return false;
                } else if constexpr (std::is_same_v<N, HirExpr>) {
                    // 上一步跳过了嵌套调用的默认值，因此余下的外层参数引用都必须跨槽捕获
                    if (auto slot = parameter(node); slot != INVALID_LIR_ID) {
                        node.kind = HirExpr::Kind::LocalRef;
                        node.symbolId = capture(slot);
                    }
                }
                return true;
            });
        if (scope) {
            rewriteDefaultRefs(*res, [&](HirExpr& node) {
                if (node.kind == HirExpr::Kind::CallArgParamRef && node.symbolId < captures.size() && captures[node.symbolId] != INVALID_LIR_ID) {
                    node.kind = HirExpr::Kind::LocalRef;
                    node.symbolId = captures[node.symbolId];
                }
            });
            scope->tailExpr = std::move(res);
            res = std::move(scope);
        }
    }
    popScope();
    const uint32_t nextLocal = localIdCounter();
    if (lexical)
        swapCaptures();
    m_state = std::move(saved);
    localIdCounter() = nextLocal == bindingBase ? localBase : nextLocal;
    m_activeDefaults.pop_back();
    return res;
}

std::vector<TypeChecker::AstCallArgView> TypeChecker::buildCallArgViews(const std::vector<AstCallArg>& callArgs, const AstExpr* trailingLambda, const std::string& implicitLabel) const {
    std::vector<AstCallArgView> out;
    out.reserve(callArgs.size() + (trailingLambda != nullptr ? 1u : 0u));
    for (const auto& ca : callArgs) {
        out.push_back(AstCallArgView{ca.loc, ca.name, ca.isSpread, ca.value.get(), ""});
    }
    if (trailingLambda != nullptr) {
        out.push_back(AstCallArgView{trailingLambda->loc, "", false, trailingLambda, implicitLabel, true});
    }
    return out;
}

// 候选筛选与最终绑定共用签名规则，筛选阶段不生成闭包或触发类型推断
static bool matchesReferenceResult(const TypeTable& types, TypeId result, TypeId expectedResult) {
    if (!types.isValid(expectedResult) || !types.isValid(result))
        return true;
    if (expectedResult == types.unitType())
        return result == types.unitType() || result == types.nothingType();
    return result == expectedResult || types.isSubtype(result, expectedResult);
}

static bool matchesReference(const TypeTable& types, std::span<const TypeId> params, TypeId result, bool suspend, std::span<const TypeId> expected, TypeId expectedResult, bool expectedSuspend) {
    return suspend == expectedSuspend && std::ranges::equal(params, expected) && matchesReferenceResult(types, result, expectedResult);
}

// 构造器和枚举变体引用按逻辑形参试配与绑定，未共享时直接使用声明的形参
static const std::vector<TypeId>& referenceParams(const std::unordered_map<uint32_t, std::vector<TypeId>>& logical, uint32_t id, const std::vector<TypeId>& physical) {
    const auto it = logical.find(id);
    return it == logical.end() ? physical : it->second;
}

// 试配外层重载与最终绑定共用泛型引用的签名判定，唯一候选的约束错误留给正式实例化报告
std::optional<int> TypeChecker::probeGenericReference(const GenericFuncTemplate& tmpl, const StructMeta* owner, const std::vector<TypeId>& params, TypeId result, bool suspend, std::vector<TypeId>& inferred, bool checkConstraints) {
    if (!tmpl.astDecl || tmpl.astDecl->params.size() != params.size() || tmpl.astDecl->isSuspend != suspend)
        return std::nullopt;
    const auto& f = *tmpl.astDecl;
    // 声明用元素类型推断 T，函数引用本身则接收已打包的 List<T>
    const auto vararg = std::ranges::find_if(f.params, &AstParam::isVararg);
    const auto index = static_cast<size_t>(vararg - f.params.begin());
    std::vector<TypeId> inputs;
    if (vararg != f.params.end()) {
        const auto element = spreadElementType(m_types, params[index]);
        if (!m_types.isValid(element))
            return std::nullopt;
        inputs = params;
        inputs[index] = element;
    }
    if (owner)
        m_typeParamStack.push_back({owner->typeParamBindings});
    const bool deduced = tryInferGenericArgs(f.typeParams, nullptr, INVALID_TYPE_ID, f.params, inputs.empty() ? params : inputs, f.hasReturnType ? &f.returnType : nullptr, result, {}, inferred);
    if (!deduced)
        inferred.clear();
    TypeId ret = f.isExprBody ? result : m_types.unitType();
    std::vector<TypeId> resolved;
    const bool ok = deduced && probeGenericParameters(tmpl, inferred, checkConstraints, resolved, nullptr, &ret);
    if (owner)
        m_typeParamStack.pop_back();
    if (!ok || !matchesReferenceResult(m_types, ret, result))
        return std::nullopt;
    if (vararg != f.params.end())
        resolved[index] = varargListType(resolved[index], vararg->loc, tmpl.sourceFile);
    int score = 0;
    for (size_t i = 0; i < params.size(); ++i) {
        if (params[i] == resolved[i])
            score += 20;
        else if (m_types.isSubtype(params[i], resolved[i]))
            score += 10;
        else
            return std::nullopt;
    }
    return score;
}

// 泛型构造器与枚举变体从期望形参和返回类型共同反推所属类型
TypeId TypeChecker::inferReferenceOwner(const AstExpr& expr, const std::string& name, const GenericTypeTemplate& tmpl, const std::vector<TypeId>& params, TypeId result) {
    const auto& decl = *tmpl.astDecl;
    const auto* args = &decl.primaryParams;
    if (expr.hasQualifier) {
        if (decl.kind != AstTypeDeclKind::Enum)
            return INVALID_TYPE_ID;
        const auto variant = std::ranges::find(decl.enumVariants, expr.name, &AstEnumVariantDecl::name);
        if (variant == decl.enumVariants.end())
            return INVALID_TYPE_ID;
        args = &variant->params;
    } else if (decl.kind != AstTypeDeclKind::Class && decl.kind != AstTypeDeclKind::Struct) {
        return INVALID_TYPE_ID;
    }
    AstTypeName self;
    self.name = tmpl.name;
    for (const auto& tp : decl.typeParams)
        self.typeArgs.emplace_back().name = tp.name;
    std::vector<TypeId> inferred;
    if (!tryInferGenericArgs(decl.typeParams, nullptr, INVALID_TYPE_ID, *args, params, &self, result, {}, inferred))
        return INVALID_TYPE_ID;
    return instantiateGenericType(name, inferred, expr.loc, m_currentFile);
}

TypeId TypeChecker::namedReferenceReceiver(const AstExpr& expr, std::string& path, const GenericTypeTemplate*& generic) {
    const AstExpr* root = expr.object.get();
    while (root && root->kind == AstExpr::Kind::MemberAccess) {
        path = root->name + (path.empty() ? "" : "." + path);
        root = root->object.get();
    }
    if (!root || root->kind != AstExpr::Kind::Ident || lookupLocal(root->name) || lookupGlobal(root->name))
        return INVALID_TYPE_ID;
    path = root->name + (path.empty() ? "" : "." + path);
    generic = lookupGenericTypeTemplate(path, m_currentFile);
    if (!generic || expr.funcRefTypeArgs.empty())
        return lookupNamedType(path, m_currentFile);
    std::vector<TypeId> args;
    for (const auto& arg : expr.funcRefTypeArgs)
        args.push_back(resolveTypeName(arg, m_currentFile));
    return instantiateGenericType(path, args, expr.loc, m_currentFile);
}

// 展开实参按元素参与重载试配，与 arrayOf 共用可静态确定的元素类型
TypeId TypeChecker::spreadElementType(const TypeTable& types, TypeId container) {
    if (!types.isValid(container))
        return INVALID_TYPE_ID;
    const auto& info = types.get(container);
    if (info.kind == TypeKind::InlineArray)
        return info.elemType;
    if (info.isBuiltinArray)
        return types.builtinArrayElemType(container);
    if ((info.genericBaseName == "List" || info.genericBaseName == "Slice" || info.genericBaseName == "MutableSlice") && !info.genericDisplayArgs.empty())
        return info.genericDisplayArgs.front();
    for (auto id : info.implementedInterfaces) {
        const auto& iface = types.get(id);
        if (iface.genericBaseName == "List" && !iface.genericDisplayArgs.empty())
            return iface.genericDisplayArgs.front();
    }
    return INVALID_TYPE_ID;
}

bool TypeChecker::canMatchLambdaOrFuncRef(const AstExpr& argAst, TypeId expectedType, int& outMatchScore, ReferenceReceiver qualifier) {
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
        // 解析泛型签名可能扩容类型表，先复制期望形参
        const auto refParams = *expParams;
        auto matches = [&](std::span<const TypeId> params, TypeId result, bool suspends) { return matchesReference(m_types, params, result, suspends, refParams, ret, suspend); };
        auto probeOwner = [&](const std::string& path, const GenericTypeTemplate& generic) {
            const auto saved = m_diag.items().size();
            const auto errors = m_checkedFunctionErrors;
            const auto owner = inferReferenceOwner(argAst, path, generic, refParams, ret);
            if (m_diag.items().size() == saved)
                return owner;
            if (errors == m_checkedFunctionErrors)
                m_diag.truncate(saved);
            return INVALID_TYPE_ID;
        };
        auto matchesVariant = [&](const StructMeta& meta, uint32_t id) {
            const auto& variant = meta.enumVariants[id];
            return variant.hasPayload && matches(referenceParams(meta.logicalEnumVariantFieldTypes, id, variant.fieldTypes), meta.typeId, false);
        };
        auto matchesMethod = [&](TypeId receiver, bool unbound) {
            auto expected = std::span(refParams);
            const auto owner = m_structs.find(receiver);
            if (unbound && owner != m_structs.end() && owner->second.isEnum) {
                const auto& meta = owner->second;
                if (auto it = meta.enumVariantByName.find(name); it != meta.enumVariantByName.end())
                    return matchesVariant(meta, it->second);
            }
            if (unbound && (owner == m_structs.end() || !owner->second.isSingleton)) {
                if (expected.empty() || expected.front() != receiver)
                    return false;
                expected = expected.subspan(1);
            }
            if (m_interfaces.contains(receiver)) {
                std::vector<const InterfaceMethodSig*> methods;
                collectInterfaceMethods(receiver, name, methods);
                return std::ranges::any_of(methods, [&](const auto* method) { return matchesReference(m_types, method->paramTypes, method->returnType, method->isSuspend, expected, ret, suspend); });
            }
            if (owner == m_structs.end())
                return true;
            const auto& meta = owner->second;
            auto methods = meta.methodOverloads.find(name);
            if (methods != meta.methodOverloads.end() && std::ranges::any_of(methods->second, [&](uint32_t id) {
                    const auto sig = logicalMethod(meta, id);
                    return !sig.paramTypes.empty() && matchesReference(m_types, std::span(sig.paramTypes).subspan(1), sig.returnType, sig.isSuspend, expected, ret, suspend);
                }))
                return true;
            auto generic = meta.genericMethods.find(name);
            if (generic == meta.genericMethods.end())
                return methods == meta.methodOverloads.end();
            const std::vector<TypeId> params(expected.begin(), expected.end());
            return std::ranges::any_of(generic->second, [&](const auto& method) {
                std::vector<TypeId> inferred;
                return probeGenericReference(method, &meta, params, ret, suspend, inferred).has_value();
            });
        };
        if (argAst.hasQualifier) {
            if (m_types.isValid(qualifier.type))
                return matchesMethod(qualifier.type, qualifier.unbound);
            if (qualifier.unbound && argAst.funcRefTypeArgs.empty()) {
                std::string path;
                const GenericTypeTemplate* generic = nullptr;
                namedReferenceReceiver(argAst, path, generic);
                if (generic && generic->astDecl && generic->astDecl->kind == AstTypeDeclKind::Enum) {
                    const TypeId owner = probeOwner(path, *generic);
                    return m_types.isValid(owner) && matchesMethod(owner, true);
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
                return matchesMethod(it->structType, false);
        }
        const auto* scope = currentFileScope();
        const auto candidates = visibleFunctions(name, scope);
        if (std::ranges::any_of(candidates, [&](uint32_t id) {
                const auto& sig = m_funcSigs[id];
                return matches(sig.paramTypes, sig.returnType, sig.isSuspend);
            }))
            return true;
        TypeId ctor = lookupNamedType(name, m_currentFile);
        bool knownConstructor = m_types.isValid(ctor);
        if (!knownConstructor) {
            const auto* generic = lookupGenericTypeTemplate(name, m_currentFile);
            if (generic && generic->astDecl) {
                knownConstructor = true;
                ctor = probeOwner(name, *generic);
            }
        }
        if (auto it = m_structs.find(ctor); it != m_structs.end() && !it->second.isSingleton) {
            const auto& meta = it->second;
            auto matchesCtor = [&](uint32_t id) { return matches(referenceParams(meta.logicalMethodParamTypes, id, m_funcSigs[id].paramTypes), ctor, false); };
            if ((meta.primaryCtorFuncId != INVALID_LIR_ID && matchesCtor(meta.primaryCtorFuncId)) || std::ranges::any_of(meta.secondaryCtorFuncIds, matchesCtor))
                return true;
        }
        const auto resultOwner = m_structs.find(m_types.isValid(ret) ? m_types.unwrapNullable(ret) : INVALID_TYPE_ID);
        if (resultOwner != m_structs.end() && resultOwner->second.isEnum) {
            const auto& meta = resultOwner->second;
            if (auto it = meta.enumVariantByName.find(name); it != meta.enumVariantByName.end()) {
                knownConstructor = true;
                if (matchesVariant(meta, it->second))
                    return true;
            }
        }
        const auto generic = visibleGenericFunctions(name);
        if (!generic.empty()) {
            return std::ranges::any_of(generic, [&](const auto* tmpl) {
                std::vector<TypeId> inferred;
                return probeGenericReference(*tmpl, nullptr, refParams, ret, suspend, inferred).has_value();
            });
        }
        const auto& lookup = scope && scope->exactImports.contains(name) ? scope->exactImports.at(name).second : name;
        return candidates.empty() && !knownConstructor && !m_genericFuncs.contains(lookup) && !m_genericFuncs.contains(name);
    }
    return false;
}

// 重载试配不创建函数值。Lambda 取候选的期望类型，函数引用还要检查目标调用能力
int TypeChecker::scoreArgument(const AstExpr& arg, TypeId expected, const PrecheckedArgs& prechecked, size_t index) {
    using K = AstExpr::Kind;
    if (arg.kind == K::IntLit || arg.kind == K::FloatLit) {
        uint64_t bits = 0;
        std::string error;
        return checkLiteralFitsType(arg, expected, bits, error) ? scoreLiteralSpecificity(arg, expected) : -1;
    }
    if (arg.kind == K::Lambda || arg.kind == K::FuncRef) {
        int score = 0;
        if (!canMatchLambdaOrFuncRef(arg, expected, score, prechecked.receiver(index)))
            return -1;
        // 显式参数标注属于签名，不试执行 Lambda 体或据此更改挂起上下文
        if (arg.kind == K::Lambda && std::ranges::any_of(arg.lambdaParams, [](const auto& p) { return p.hasTypeAnnot; })) {
            const auto base = m_types.unwrapNullable(expected);
            InterfaceMethodSig sam;
            const bool isSam = m_types.get(base).kind == TypeKind::Interface;
            if (isSam && !extractFunInterfaceMethodSig(base, sam))
                return -1;
            for (size_t i = 0; i < arg.lambdaParams.size(); ++i) {
                const auto& param = arg.lambdaParams[i];
                if (!param.hasTypeAnnot)
                    continue;
                const auto annotated = resolveTypeName(param.typeAnnot, m_currentFile);
                const auto& params = isSam ? sam.paramTypes : m_types.get(base).funcParamTypes;
                if (m_types.isValid(annotated) && annotated != params[params.size() - arg.lambdaParams.size() + i])
                    return -1;
            }
        }
        return score;
    }
    const TypeId actual = prechecked.types[index];
    if (!m_types.isValid(actual))
        return arg.kind == K::NullLit ? (m_types.isNullable(expected) ? 10 : -1) : 0;
    if (m_types.isValid(expected) && !m_types.isSubtype(actual, expected))
        return -1;
    return actual == expected ? 20 : (expected == m_types.anyRefType() ? 6 : 12);
}

TypeChecker::OverloadMatch TypeChecker::matchOrdinaryMethod(const AstExpr& expr, const StructMeta& meta, const std::string& name, const std::vector<AstCallArgView>& args, uint32_t& matchedId, bool hasFallback) {
    if (!expr.callTypeArgs.empty())
        return OverloadMatch::NotApplicable;
    auto methods = meta.methodOverloads.find(name);
    if (methods == meta.methodOverloads.end())
        return OverloadMatch::NotApplicable;
    auto generic = meta.genericMethods.find(name);
    if (m_collectTemplate && generic != meta.genericMethods.end()) {
        auto& candidates = m_templateFacts[&expr].candidates;
        for (auto id : methods->second)
            if (auto* decl = m_funcSigs[id].astDecl)
                candidates.push_back(decl);
        for (const auto& method : generic->second)
            candidates.push_back(method.astDecl);
    }
    return matchOverload(methods->second, args, matchedId, expr.loc, name, &meta, hasFallback || generic != meta.genericMethods.end());
}

TypeChecker::OverloadMatch TypeChecker::matchOverload(const std::vector<uint32_t>& candidates, const std::vector<AstCallArgView>& callArgs, uint32_t& outMatchedId, const SourceLoc& callLoc, const std::string& funcDisplayName,
                                                      const StructMeta* ownerMeta, bool hasFallback, const std::unordered_map<uint32_t, int>* extensionPriorities) {
    return matchOverloadImpl(candidates, callArgs, outMatchedId, callLoc, funcDisplayName, ownerMeta, hasFallback, extensionPriorities);
}

template <class Signature>
const Signature* TypeChecker::matchSimpleOverload(const std::vector<const Signature*>& candidates, const std::vector<AstCallArgView>& callArgs, const SourceLoc& callLoc, const std::string& funcDisplayName, bool* notApplicable) {
    const Signature* matched = nullptr;
    const auto result = matchOverloadImpl(candidates, callArgs, matched, callLoc, funcDisplayName, nullptr, notApplicable != nullptr, nullptr);
    if (notApplicable)
        *notApplicable = result == OverloadMatch::NotApplicable;
    return matched;
}

// 普通函数使用签名表下标，局部函数和接口方法使用声明视图，形参与实参的匹配规则相同
template <class Candidate>
TypeChecker::OverloadMatch TypeChecker::matchOverloadImpl(const std::vector<Candidate>& candidates, const std::vector<AstCallArgView>& callArgs, Candidate& matched, const SourceLoc& callLoc, const std::string& funcDisplayName,
                                                          const StructMeta* ownerMeta, bool hasFallback, const std::unordered_map<uint32_t, int>* extensionPriorities) {
    constexpr bool indexed = std::is_same_v<Candidate, uint32_t>;
    constexpr auto kind = indexed ? "" : std::is_same_v<Candidate, const LocalFuncInfo*> ? "local function " : "interface method ";
    auto signature = [&](Candidate candidate) -> const auto& {
        if constexpr (indexed)
            return m_funcSigs[candidate];
        else
            return *candidate;
    };
    struct CandFit {
        Candidate id{};
        int score = 0;
        int defaultsUsed = 0;
        std::vector<uint32_t> paramMap;
    };

    std::vector<CandFit> shapeMatches;
    for (auto cid : candidates) {
        if constexpr (!indexed)
            if (!cid)
                continue;
        const auto& sig = signature(cid);
        size_t paramOffset = 0u;
        size_t captureTail = 0u;
        if constexpr (indexed) {
            paramOffset = sig.isMemberExtension ? 2u : (sig.isExtension || sig.isStructMethod || sig.isClassMethod) ? 1u : 0u;
            captureTail = sig.captureTailCount;
        }
        size_t userParamCount = (sig.paramTypes.size() >= paramOffset + captureTail) ? (sig.paramTypes.size() - paramOffset - captureTail) : 0u;
        std::vector<bool> assigned(userParamCount, false);
        std::vector<uint32_t> pmap;
        pmap.reserve(callArgs.size());

        bool ok = true;
        const size_t varargUserIdx = (sig.varargParamIndex >= 0 && static_cast<size_t>(sig.varargParamIndex) >= paramOffset) ? static_cast<size_t>(sig.varargParamIndex) - paramOffset : SIZE_MAX;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            const auto& ca = callArgs[ai];
            const auto pi = ca.parameter(ai, ai + 1u == callArgs.size(), userParamCount, varargUserIdx, [&](size_t p) -> const auto& { return sig.paramNames[paramOffset + p]; });
            if (pi >= userParamCount || (assigned[pi] && (pi != varargUserIdx || !ca.name.empty())) || (ca.isSpread && pi != varargUserIdx)) {
                ok = false;
                break;
            }
            assigned[pi] = true;
            pmap.push_back(static_cast<uint32_t>(paramOffset + pi));
        }
        if (!ok)
            continue;
        int defaultsUsed = 0;
        for (size_t pi = 0; pi < userParamCount; ++pi) {
            if (!assigned[pi]) {
                if (pi == varargUserIdx) {
                    continue; // vararg 允许 0 个实参
                }
                if (paramOffset + pi >= sig.paramDefaults.size() || sig.paramDefaults[paramOffset + pi] == nullptr) {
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
        if (hasFallback)
            return OverloadMatch::NotApplicable;
        diagError(m_currentFile, callLoc, std::string("no overload of ") + kind + "'" + funcDisplayName + "' matches the provided arguments");
        return OverloadMatch::Rejected;
    }

    // 只有普通候选时保留原快路。有泛型后备时先核对适用性，不以返回类型、挂起上下文或可见性替换已命中的候选
    if (shapeMatches.size() == 1 && (!hasFallback || callArgs.empty())) {
        matched = shapeMatches[0].id;
        return OverloadMatch::Selected;
    }

    std::vector<CandFit> typeMatches;
    auto consider = [&](CandFit& cand, const PrecheckedArgs* shared) {
        const auto& sig = signature(cand.id);
        const std::vector<TypeId>* logicalPT = nullptr;
        if constexpr (indexed) {
            if (ownerMeta) {
                auto lpit = ownerMeta->logicalMethodParamTypes.find(cand.id);
                if (lpit != ownerMeta->logicalMethodParamTypes.end())
                    logicalPT = &lpit->second;
            }
        }
        auto expectedAt = [&](uint32_t pidx) {
            TypeId expected = (logicalPT != nullptr && pidx < logicalPT->size()) ? (*logicalPT)[pidx] : sig.paramTypes[pidx];
            if (sig.varargParamIndex >= 0 && pidx == static_cast<uint32_t>(sig.varargParamIndex))
                return m_types.isValid(expected) && !m_types.get(expected).genericDisplayArgs.empty() ? m_types.get(expected).genericDisplayArgs.front() : sig.varargElemType;
            return expected;
        };
        PrecheckedArgs contextual;
        if (!shared) {
            std::vector<TypeId> expected;
            expected.reserve(cand.paramMap.size());
            for (uint32_t pidx : cand.paramMap)
                expected.push_back(expectedAt(pidx));
            contextual = precheckArgs(callArgs, ArgumentCheck::OverloadWithFallback, expected);
            shared = &contextual;
        }
        int totalScore = 0;
        for (size_t ai = 0; ai < callArgs.size(); ++ai) {
            if (!shared->hadError.empty() && shared->hadError[ai])
                return;
            const TypeId expected = expectedAt(cand.paramMap[ai]);
            if (callArgs[ai].isSpread) {
                const auto elem = spreadElementType(m_types, shared->types[ai]);
                if (m_types.isValid(elem)) {
                    if (!m_types.isSubtype(elem, expected))
                        return;
                    totalScore += elem == expected ? 20 : 12;
                }
                continue;
            }
            const int score = scoreArgument(*callArgs[ai].value, expected, *shared, ai);
            if (score < 0)
                return;
            totalScore += score;
        }
        cand.score = totalScore - cand.defaultsUsed;
        typeMatches.push_back(cand);
    };
    // 多个普通候选先按原规则比较，已有命中或歧义时都不改选
    if (shapeMatches.size() > 1) {
        const auto shared = precheckArgs(callArgs, hasFallback ? ArgumentCheck::OverloadWithFallback : ArgumentCheck::Overload);
        for (auto& cand : shapeMatches)
            consider(cand, &shared);
    }
    // 转向后备前按普通形参下推期望类型，保留 if 分支、arrayOf 和嵌套调用在唯一候选快路中的推断结果
    if (hasFallback && typeMatches.empty()) {
        for (auto& cand : shapeMatches)
            consider(cand, nullptr);
    }

    if (typeMatches.empty()) {
        if (hasFallback)
            return OverloadMatch::NotApplicable;
        diagError(m_currentFile, callLoc, std::string("argument type mismatch in call to ") + kind + "'" + funcDisplayName + "'");
        return OverloadMatch::Rejected;
    }

    // 扩展的接收者已单独过滤，导入优先级只用于实参得分相同的候选
    auto rank = [&](const CandFit& cand) {
        int priority = 0;
        if constexpr (indexed)
            if (extensionPriorities)
                priority = extensionPriorities->at(cand.id);
        return std::pair{cand.score, priority};
    };
    const auto best = std::ranges::max_element(typeMatches, {}, rank);
    if (std::ranges::count(typeMatches, rank(*best), rank) > 1) {
        if (extensionPriorities) {
            matched = best->id;
            diagError(m_currentFile, callLoc, "ambiguous call to extension function '" + funcDisplayName + "'");
        } else {
            diagError(m_currentFile, callLoc, "overload resolution ambiguity for '" + funcDisplayName + "'");
        }
        return OverloadMatch::Rejected;
    }

    matched = best->id;
    return OverloadMatch::Selected;
}

std::vector<HirCallArgInit> TypeChecker::checkAndOrderCallArgs(const std::vector<AstCallArgView>& callArgs, const std::vector<TypeId>& inParamTypes, const std::vector<std::string>& inParamNames,
                                                               const std::vector<const AstExpr*>& inParamDefaults, size_t paramOffset, const std::vector<ExternalParamMode>* inExternalParamModes, const FuncSig* inlineCalleeSig,
                                                               const CallArgSyms& argSyms, const LocalDefaultScope* lexical) {
    // 拷贝参数签名，防止求值参数（如 SAM 包装生成注册函数）触发 m_funcSigs 扩容导致引用悬空
    std::vector<TypeId> paramTypes = inParamTypes;
    const std::vector<std::string> paramNames = inParamNames;
    const std::vector<const AstExpr*> paramDefaults = inParamDefaults;
    const std::vector<ExternalParamMode> extModes = inExternalParamModes ? *inExternalParamModes : std::vector<ExternalParamMode>{};
    bool hasDefaults = std::ranges::any_of(paramDefaults, [](auto expr) { return expr != nullptr; });
    auto calleeFile = hasDefaults && inlineCalleeSig ? inlineCalleeSig->sourceFile : std::string{};
    auto defaultOwner = inlineCalleeSig ? inlineCalleeSig->ownerModule : std::string{};
    GenericTypeArgScope defaultScope;
    bool inheritedDefaults = false;
    if (hasDefaults && inlineCalleeSig)
        defaultScope.bindings = inlineCalleeSig->typeParamBindings;
    if (hasDefaults && paramOffset && !inParamTypes.empty()) {
        if (auto owner = m_structs.find(inParamTypes.front()); owner != m_structs.end()) {
            const auto& origins = owner->second.inheritedMembers;
            if (inlineCalleeSig && origins.contains(inlineCalleeSig->id)) {
                const auto iface = origins.at(inlineCalleeSig->id).iface;
                // 实参映射跳过接收者。默认值的 this 按原接口查找，避免实现类或委托类的同名方法遮蔽声明处的函数
                paramTypes.front() = iface;
                inheritedDefaults = true;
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
    const bool suspendDefaults = inlineCalleeSig ? inlineCalleeSig->isSuspend : argSyms.suspendDefaults;
    const auto modes = inlineArgModes(inlineCalleeSig);
    const int32_t varargFullIdx = inlineCalleeSig ? inlineCalleeSig->varargParamIndex : argSyms.varargParamIndex;
    const TypeId varargElemType = inlineCalleeSig ? inlineCalleeSig->varargElemType : argSyms.varargElemType;
    const int32_t varargUserIdx = (varargFullIdx >= 0 && static_cast<size_t>(varargFullIdx) >= paramOffset) ? static_cast<int32_t>(static_cast<size_t>(varargFullIdx) - paramOffset) : -1;
    size_t userCount = paramTypes.size() - paramOffset;
    auto expectedSymAt = [&](size_t fullPi) { return fullPi < argSyms.params.size() ? argSyms.params[fullPi] : INVALID_SYM_TYPE_ID; };
    std::vector<bool> provided(userCount, false);
    std::vector<HirCallArgInit> result;
    result.reserve(userCount);

    std::vector<AstCallArgView> varargViews;
    // 位置实参必须先于具名实参，故同一 vararg 的各项必连续，须在检查后续实参前按源码顺序建表
    auto emitVararg = [&]() {
        const SourceLoc varargLoc = !varargViews.empty() ? varargViews.front().loc : !callArgs.empty() ? callArgs.front().loc : SourceLoc{1, 1, 0, 0};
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
        varargViews.clear();
    };

    for (size_t ai = 0; ai < callArgs.size(); ++ai) {
        const auto& ca = callArgs[ai];
        const size_t targetPi = ca.parameter(ai, ai + 1u == callArgs.size(), userCount, static_cast<size_t>(varargUserIdx), [&](size_t p) -> const auto& { return paramNames[paramOffset + p]; });
        if (varargUserIdx >= 0 && static_cast<int32_t>(targetPi) == varargUserIdx) {
            varargViews.push_back(ca);
            continue;
        }
        if (!varargViews.empty())
            emitVararg();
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
        if ((ca.value->kind == AstExpr::Kind::Lambda || ca.value->kind == AstExpr::Kind::FuncRef) && m_types.isValid(expBase) && m_types.get(expBase).kind == TypeKind::Interface && m_interfaces[expBase].isFunInterface) {
            valHir = wrapSamLambdaOrFuncRef(expBase, *ca.value, ca.loc, ca.implicitLabel, m_symTypes.unwrapNullable(expectedSym));
            valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
        } else {
            size_t fullPi = paramOffset + targetPi;
            valHir = checkArgumentValue(*ca.value, expected, expectedSym, ca.implicitLabel, fullPi < modes.size() ? modes[fullPi] : InlineArgMode::Ordinary);
        }
        if (m_types.isValid(expected) && m_types.isValid(valHir->type) && !m_types.isSubtype(valHir->type, expected)) {
            diagError(m_currentFile, ca.loc, "argument type mismatch: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(valHir->type) + "'");
        } else if (m_types.isValid(expected)) {
            checkExprSymRelation(*valHir, expectedSym, expected);
        }
        valHir = coerceExprToType(std::move(valHir), expected, ca.loc, nullptr);
        result.push_back(HirCallArgInit{static_cast<uint32_t>(paramOffset + targetPi), std::move(valHir)});
    }

    if (varargUserIdx >= 0 && !provided[static_cast<size_t>(varargUserIdx)])
        emitVararg();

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
        if (inheritedDefaults && !argSyms.params.empty())
            bindOwnerTypeParams(paramTypes.front(), argSyms.params.front(), callee.bindings);
        else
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
            if (lexical)
                m_typeParamStack = lexical->arguments;
            else
                m_typeParamStack.push_back(defaultScope);
            std::unique_ptr<HirExpr> defHir;
            {
                SymEnvironment calleeEnv(*this, lexical ? lexical->symbols : defaultSymScopes(), m_symTypeActive);
                defHir = checkDefaultExprImpl(*paramDefaults[paramOffset + pi], expected, paramTypes, paramNames, paramOffset + pi, argSyms.params, suspendDefaults, modes, lexical);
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
        SymTypeId ps = m_symTypeActive ? resolveSymTypeName(decl.params[pi].type, m_currentFile) : concreteSym(pt);
        if (decl.params[pi].isVararg)
            pt = bindVararg(decl, pi, m_currentFile, pt, 0u, lf->varargParamIndex, lf->varargElemType, &ps);
        lf->paramNames.push_back(decl.params[pi].name);
        lf->paramTypes.push_back(pt);
        lf->paramSymTypes.push_back(ps);
        lf->paramDefaults.push_back(decl.params[pi].defaultValue.get());
        const auto kind = decl.params[pi].isVararg ? HirParam::Kind::Vararg : HirParam::Kind::Value;
        hirFn->params.push_back(HirParam{static_cast<uint32_t>(pi), decl.params[pi].loc, decl.params[pi].name, pt, ExternalParamMode::Value, kind});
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
    if (hasDefault(decl))
        lfPtr->defaultScope = std::make_unique<LocalDefaultScope>(m_state.scopes, m_state.localFuncScopes, m_state.localTypeScopes, m_state.enclosingThisStack, m_typeParamStack, m_symTypeParamStack);

    // 局部函数的声明环境仅在此处可用。隔离检查完成后恢复槽计数，省略实参时仍在调用点重新绑定
    // 泛型只在声明的符号环境中报告，不能采用共享候选的擦除类型
    if (m_defaultDiagnostics && m_hirMod->usesSuspend && lfPtr->defaultScope && (!m_inGenericInstantiation || m_collectTemplate) && (!currentFileScope() || !currentFileScope()->isDep)) {
        auto savedBarriers = std::exchange(m_state.captureBarriers, {});
        auto savedLocal = localIdCounter();
        const auto savedDependent = m_dependent;
        for (size_t i = 0; i < lfPtr->paramDefaults.size(); ++i) {
            if (const auto* expr = lfPtr->paramDefaults[i]) {
                auto start = m_diag.items().size();
                m_dependent = false;
                checkDefaultExprImpl(*expr, lfPtr->paramTypes[i], lfPtr->paramTypes, lfPtr->paramNames, i, lfPtr->paramSymTypes, decl.isSuspend, {}, lfPtr->defaultScope.get());
                reportDefaultBoundary(start);
                m_diag.truncate(start);
            }
        }
        m_dependent = savedDependent;
        localIdCounter() = savedLocal;
        m_state.captureBarriers = std::move(savedBarriers);
    }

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
    out->lvalue.storeOnly = stmt.assignOp == AssignOp::Assign;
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
    invalidateLoopWrites(stmt);
    SmartCastEnv preLoopEnv = m_state.smartCasts;
    ConditionFacts cf;
    out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false, INVALID_SYM_TYPE_ID, &cf);
    if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
        diagError(m_currentFile, stmt.cond->loc, "while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
    }
    m_state.smartCasts = std::move(cf.whenTrue);
    m_state.loops.push_back(LoopCtx{out->loopId, stmt.label});
    out->body = checkBlock(*stmt.body, m_types.unitType(), true);
    const bool hasBreak = m_state.loops.back().hasBreak;
    m_state.loops.pop_back();
    if (hasBreak) {
        m_state.smartCasts = std::move(preLoopEnv);
    } else {
        m_state.smartCasts = std::move(cf.whenFalse);
    }
    return out;
}

std::unique_ptr<HirStmt> TypeChecker::checkDoWhileStmt(const AstStmt& stmt) {
    ScopedLexicalTag dwTag(m_state, "dw");
    auto out = std::make_unique<HirStmt>();
    out->loc = stmt.loc;
    out->kind = HirStmt::Kind::DoWhile;
    out->loopId = nextLoopId();
    invalidateLoopWrites(stmt);
    SmartCastEnv preLoopEnv = m_state.smartCasts;
    m_state.loops.push_back(LoopCtx{out->loopId, stmt.label, true});
    const size_t deferBase = m_state.deferWrites.size();
    m_state.loops.back().nestedDeferBase = deferBase;

    // LANG 7.3：do-while 循环体作用域延续至 while(cond) 求值完毕
    pushScope();
    auto bodyHir = std::make_unique<HirExpr>();
    bodyHir->kind = HirExpr::Kind::Block;
    bodyHir->loc = stmt.body->loc;
    bodyHir->type = m_types.unitType();
    checkBlockStatements(*stmt.body, *bodyHir, stmt.cond.get());
    if (stmt.body->tailExpr) {
        bodyHir->tailExpr = checkExpr(*stmt.body->tailExpr, m_types.unitType(), true);
    }
    out->body = std::move(bodyHir);

    // continue 和正常落到末尾的路径都会进入条件，只有共同成立的事实可以继续使用
    auto& loop = m_state.loops.back();
    loop.checkingDoBody = false;
    const uint32_t firstSkipped = loop.firstSkippedLocal;
    const uint32_t bodyEnd = localIdCounter();
    if (firstSkipped != INVALID_LIR_ID) {
        m_state.smartCasts = exprAlwaysDiverges(*out->body) ? std::move(loop.continueFacts) : intersectEnvs(m_state.smartCasts, loop.continueFacts);
    }
    invalidateLoopWrites(stmt, true);
    out->cond = checkExpr(*stmt.cond, m_types.booleanType(), false);
    if (firstSkipped < bodyEnd) {
        // 不能引用可能被跳过的声明。闭包只查本层捕获，内部局部槽独立编号
        bool reported = false;
        auto checkLocal = [&](uint32_t id, SourceLoc loc) {
            if (!reported && firstSkipped <= id && id < bodyEnd) {
                diagError(m_currentFile, loc, "do-while condition uses a local whose initialization may be skipped by 'continue'");
                reported = true;
            }
        };
        walkHir(*out->cond, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                if (node.kind == HirExpr::Kind::LocalRef)
                    checkLocal(node.symbolId, node.loc);
            } else if constexpr (std::is_same_v<N, HirLValue>) {
                if (node.rootKind == HirLValue::RootKind::Local || node.rootKind == HirLValue::RootKind::DelegatedLocal)
                    checkLocal(node.rootId, node.loc);
            } else if constexpr (std::is_same_v<N, HirFunction>) {
                for (const auto& capture : node.captures) {
                    if (!capture.outerIsParam)
                        checkLocal(capture.outerVarId, stmt.cond->loc);
                }
                return false;
            }
            return !reported;
        });
    }
    if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
        diagError(m_currentFile, stmt.cond->loc, "do-while condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
    }
    invalidateDeferWrites(preLoopEnv, deferBase);
    m_state.deferWrites.resize(deferBase);
    popScope();
    m_state.loops.pop_back();
    m_state.smartCasts = std::move(preLoopEnv);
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
    invalidateLoopWrites(stmt);
    SmartCastEnv preLoopEnv = m_state.smartCasts;
    out->body = checkBlock(*stmt.body, m_types.unitType(), true);
    m_state.smartCasts = std::move(preLoopEnv);
    popScope();
    m_state.loops.pop_back();
    return out;
}

void TypeChecker::invalidateDeferWrites(SmartCastEnv& env, size_t first) const {
    for (size_t i = first; i < m_state.deferWrites.size() && !env.entries.empty(); ++i) {
        const auto& [kind, id] = m_state.deferWrites[i];
        env.invalidateRoot(kind, id);
    }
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

    // 收集实际左值，包含嵌套清理和可变接收者。独立函数体有自己的局部编号
    walkHir(*out->body, [&]<class N>(const N& node) {
        if constexpr (std::is_same_v<N, HirLValue>) {
            if (node.rootKind == HirLValue::RootKind::Local)
                m_state.deferWrites.emplace_back(SmartCastKey::RootKind::Local, node.rootId);
            else if (node.rootKind == HirLValue::RootKind::This)
                m_state.deferWrites.emplace_back(SmartCastKey::RootKind::This, 0u);
        }
        return !std::is_same_v<N, HirFunction>;
    });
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

void TypeChecker::checkBlockStatements(const AstExpr& block, HirExpr& out, const AstExpr* doCondition) {
    for (size_t i = 0; i < block.stmts.size(); ++i) {
        if (block.stmts[i]->kind == AstStmt::Kind::Defer)
            return checkDeferSuffix(block, out, doCondition, i);
        out.stmts.push_back(checkStmt(*block.stmts[i]));
    }
}

std::unique_ptr<HirExpr> TypeChecker::checkBlock(const AstExpr& blockExpr, TypeId expectedType, bool isStmtPosition) {
    ScopedLexicalTag blkTag(m_state, "blk");
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Block;
    out->loc = blockExpr.loc;
    pushScope();

    const size_t deferBase = m_state.deferWrites.size();
    checkBlockStatements(blockExpr, *out);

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
        invalidateDeferWrites(m_state.smartCasts, deferBase);
    }
    m_state.deferWrites.resize(deferBase);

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
    bool mutSubj = false;
    SmartCastKey valSubjKey;
    bool hasValSubjKey = false;

    if (expr.hasWhenSubject) {
        out->whenSubject = checkExpr(*expr.whenSubject, INVALID_TYPE_ID, false);
        subjType = out->whenSubject->type;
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
            // 条件可以改写局部变量。逗号分隔的条件在首个匹配处停止，后续条件只沿未匹配路径求值
            auto afterCondition = [&](const HirExpr& condition) {
                // when 只读取一次主体。条件改写其来源后，后续匹配只能收窄显式保存的 val
                if (hasSubjKey && mutSubj && rewritesSmartCastRoot(condition, subjKey))
                    hasSubjKey = false;
                branchEnv = singleCond ? m_state.smartCasts : intersectEnvs(branchEnv, m_state.smartCasts);
                nextNegEnv = m_state.smartCasts;
            };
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
                            hc.targetSym = checkTargetSymType(ac.typeAnnot, targetT, false);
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
                            afterCondition(*hc.expr);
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
                            ConditionFacts cf;
                            hc.expr = checkExpr(*ac.expr, m_types.booleanType(), false, INVALID_SYM_TYPE_ID, singleCond ? &cf : nullptr);
                            if (m_types.isValid(hc.expr->type) && hc.expr->type != m_types.booleanType() && hc.expr->type != m_types.nothingType()) {
                                diagError(m_currentFile, ac.loc, "'when' condition must have type 'Boolean', got '" + m_types.nameOf(hc.expr->type) + "'");
                            }
                            if (singleCond) {
                                branchEnv = std::move(cf.whenTrue);
                                nextNegEnv = std::move(cf.whenFalse);
                            } else
                                afterCondition(*hc.expr);
                        }
                    }
                } else {
                    if (!expr.hasWhenSubject) {
                        diagError(m_currentFile, ac.loc, "'in'/'!in' branch condition requires a 'when' subject");
                    }
                    hc.kind = (ac.kind == AstWhenCondition::Kind::InRange) ? HirWhenCondition::Kind::InRange : HirWhenCondition::Kind::NotInRange;
                    TypeId expRange = (m_types.isValid(subjType) && (m_types.isInteger(subjType) || subjType == m_types.charType())) ? m_types.internRange(subjType) : INVALID_TYPE_ID;
                    hc.expr = checkExpr(*ac.expr, expRange, false);
                    afterCondition(*hc.expr);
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
        m_state.smartCasts = std::move(cumNegEnv);
        for (size_t i = 0; i < branchExitEnvs.size(); ++i)
            if (!branchDiverges[i])
                m_state.smartCasts = intersectEnvs(m_state.smartCasts, branchExitEnvs[i]);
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
        return withArraySym(buildArrayAllocHir(arrTid, std::move(sizeHir), expr.loc, elemSym));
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
            return withArraySym(buildArrayAllocHir(arrTid, std::move(sizeHir), expr.loc, elemSym));
        }

        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = expr.loc;
        blk->type = arrTid;

        uint32_t nLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(nLocal, "__arr_n", m_types.intType(), true, std::move(sizeHir), expr.loc));
        uint32_t arrLocal = allocLocalId();
        blk->stmts.push_back(makeVarDecl(arrLocal, "__arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(nLocal, m_types.intType(), expr.loc), expr.loc, elemSym), expr.loc));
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
    blk->stmts.push_back(makeVarDecl(arrLocal, "__arr", arrTid, true, buildArrayAllocHir(arrTid, makeLocalRef(nLocal, m_types.intType(), expr.loc), expr.loc, elemSym), expr.loc));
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
            const size_t saved = m_diag.items().size();
            const auto savedFunctionErrors = m_checkedFunctionErrors;
            auto probe = checkExpr(*av.value, INVALID_TYPE_ID, false);
            TypeId candT = INVALID_TYPE_ID;
            if (m_diag.items().size() == saved && m_types.isValid(probe->type) && probe->type != m_types.nothingType()) {
                candT = av.isSpread ? spreadElementType(m_types, probe->type) : probe->type;
            } else if (m_checkedFunctionErrors == savedFunctionErrors) {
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

    // 三种接收者都先按期望类型匹配普通方法，只有没有匹配项时才推断泛型方法
    auto ordinaryMethods = [&](const StructMeta& meta, const std::string& name, bool unbound) {
        std::vector<uint32_t> matches;
        auto it = meta.methodOverloads.find(name);
        if (it == meta.methodOverloads.end())
            return matches;
        std::span<const TypeId> expected(expParams);
        if (hasFnExp && unbound && !meta.isSingleton) {
            if (expected.empty() || expected.front() != meta.typeId)
                return matches;
            expected = expected.subspan(1);
        }
        for (uint32_t mid : it->second) {
            if (!m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr)
                checkFunction(mid, *m_hirMod);
            const auto sig = logicalMethod(meta, mid);
            if (!hasFnExp || (!sig.paramTypes.empty() && matchesReference(m_types, std::span(sig.paramTypes).subspan(1), sig.returnType, sig.isSuspend, expected, expRet, expIsSuspend)))
                matches.push_back(mid);
        }
        return matches;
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
                auto matches = ordinaryMethods(meta, name, false);
                if (matches.empty()) {
                    if (meta.genericMethods.contains(name)) {
                        if (isReceiverBlockedByDslMarker(ti - 1)) {
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                        }
                        auto selfRecv = buildThisRefExpr(tctx, expr.loc);
                        if (auto gmr = resolveGenericMethodRefExpr(expr, tctx.structType, &selfRecv, meta, name, false, expParams, expRet, hasFnExp, expectedType)) {
                            return gmr;
                        }
                    }
                    if (!meta.methodOverloads.contains(name))
                        continue;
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
                ctorTid = inferReferenceOwner(expr, name, *gtmpl, expParams, expRet);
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
                        const auto& lps = referenceParams(meta.logicalMethodParamTypes, cid, csig.paramTypes);
                        if (matchesExpSig(lps, ctorTid)) {
                            matches.push_back(cid);
                        }
                    }
                    if (matches.size() == 1) {
                        uint32_t cid = matches[0];
                        const auto& csig = m_funcSigs[cid];
                        checkMemberOrCtorVisibility(meta, csig, "constructor of '" + name + "'", expr.loc);
                        const auto lps = referenceParams(meta.logicalMethodParamTypes, cid, csig.paramTypes);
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
                    const auto lfts = referenceParams(emeta.logicalEnumVariantFieldTypes, vIdx, vm.fieldTypes);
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
    const GenericTypeTemplate* gtmpl = nullptr;
    TypeId qualTypeId = namedReferenceReceiver(expr, qualPath, gtmpl);
    if (qualTypeId == INVALID_TYPE_ID && expr.funcRefTypeArgs.empty() && gtmpl && gtmpl->astDecl && hasFnExp)
        qualTypeId = inferReferenceOwner(expr, qualPath, *gtmpl, expParams, expRet);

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
            const auto lfts = referenceParams(emeta.logicalEnumVariantFieldTypes, vIdx, vm.fieldTypes);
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
            collectInterfaceMethods(qualTypeId, mName, cands);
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
        auto matches = ordinaryMethods(meta, mName, true);
        if (matches.empty()) {
            if (auto gmr = resolveGenericMethodRefExpr(expr, qualTypeId, nullptr, meta, mName, true, expParams, expRet, hasFnExp, expectedType))
                return gmr;
            if (meta.methodOverloads.contains(mName))
                diagError(m_currentFile, expr.loc, "no matching overload for method reference '" + qualPath + "::" + mName + "'");
            else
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
        collectInterfaceMethods(recvType, mName, cands);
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
        if (auto matches = ordinaryMethods(meta, mName, false); !matches.empty()) {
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
        if (auto gmr = resolveGenericMethodRefExpr(expr, recvType, &recvHir, meta, mName, false, expParams, expRet, hasFnExp, expectedType))
            return gmr;
        if (meta.methodOverloads.contains(mName)) {
            diagError(m_currentFile, expr.loc, "no matching overload for bound method reference '" + mName + "'");
            return errOut();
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

// 先筛出可能可调用的值，实参、可见性、泛型与默认值仍交给同一条成员调用路径
TypeChecker::InvokeSource TypeChecker::invokeSource(TypeId type) const {
    if (!m_types.isValid(type))
        return InvokeSource::None;
    const TypeId base = m_types.unwrapNullable(type);
    if (m_types.get(base).kind == TypeKind::Function)
        return InvokeSource::Direct;
    if (const auto it = m_structs.find(base); it != m_structs.end() && (it->second.methodOverloads.contains("invoke") || it->second.genericMethods.contains("invoke")))
        return InvokeSource::Direct;
    if (const auto it = m_interfaces.find(base); it != m_interfaces.end()) {
        for (const auto& slot : it->second.slots) {
            if (slot.kind == InterfaceSlotSpec::Kind::Method && slot.name == "invoke")
                return InvokeSource::Direct;
        }
    }
    auto hasExtension = [&](const auto& groups, bool member) {
        auto it = groups.find("invoke");
        if (it == groups.end())
            return false;
        for (uint32_t id : it->second) {
            const auto& sig = m_funcSigs[id];
            if (sig.isOperator && m_types.isSubtype(base, sig.receiverType) && (member || matchSymbolInCurrentFile("invoke", sig.ownerModule, sig.ownerNamespace, sig.ownerFileId, sig.visibility, sig.isPublishedApi, "invoke") > 0))
                return true;
        }
        return false;
    };
    for (const auto& ctx : m_state.enclosingThisStack) {
        const auto it = m_structs.find(ctx.structType);
        if (it != m_structs.end() && hasExtension(it->second.memberExtFuncs, true))
            return InvokeSource::Extension;
    }
    if (hasExtension(m_extFuncs, false))
        return InvokeSource::Extension;
    if (const auto it = m_genericExtFuncs.find("invoke"); it != m_genericExtFuncs.end()) {
        for (const auto& tmpl : it->second) {
            if (!tmpl.astDecl || !tmpl.astDecl->isOperator || matchSymbolInCurrentFile("invoke", tmpl.ownerModule, tmpl.ownerNamespace, tmpl.ownerFileId, tmpl.astDecl->visibility, tmpl.isPublishedApi, "invoke") <= 0)
                continue;
            const auto& decl = *tmpl.astDecl;
            const auto& pattern = decl.receiverType;
            if (std::any_of(decl.typeParams.begin(), decl.typeParams.end(), [&](const auto& param) { return param.name == pattern.name; }))
                return InvokeSource::Extension;
            if (!pattern.typeArgs.empty()) {
                const auto* generic = lookupGenericTypeTemplate(pattern.name, tmpl.sourceFile);
                if (generic) {
                    const auto matches = [&](TypeId id) { return m_types.get(id).genericBaseName == generic->name; };
                    const auto& info = m_types.get(base);
                    if (!matches(base) && !std::any_of(info.implementedInterfaces.begin(), info.implementedInterfaces.end(), matches))
                        continue;
                }
            } else {
                TypeId receiver = lookupNamedType(pattern.name, tmpl.sourceFile);
                if (m_types.isValid(receiver) && !m_types.isSubtype(base, receiver))
                    continue;
            }
            return InvokeSource::Extension;
        }
    }
    return InvokeSource::None;
}

void TypeChecker::checkInvokeOperator(const AstExpr& call, const AstExpr* receiver, const std::string& method, bool isOperator) {
    // x() 的接收者是整个被调表达式，x.invoke() 的接收者只是其子表达式
    if (!isOperator && method == "invoke" && receiver && receiver == call.callee.get())
        diagError(m_currentFile, call.loc, "calling a value with '()' requires 'operator fun invoke'; use '.invoke(...)' for an ordinary method");
}

std::unique_ptr<HirExpr> TypeChecker::checkPropertyCall(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& name, TypeId expectedType) {
    auto value = checkMemberAccessOnExpr(expr.loc, name, std::move(recv));
    if (m_types.isNullable(value->type)) {
        diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function property '" + name + "'; use '" + name + "?.invoke(...)'");
        value->type = m_types.invalidType();
        return value;
    }
    return checkCallOnMemberExpr(expr, std::move(value), "invoke", expr.callee.get(), expectedType);
}

std::unique_ptr<HirExpr> TypeChecker::checkCallExpr(const AstExpr& expr, TypeId expectedType) {
    auto checkNamedCtor = [&](TypeId ctorTypeId, const std::string& name, const std::vector<AstCallArgView>& argViews) {
        const auto& meta = m_structs[ctorTypeId];
        auto out = std::make_unique<HirExpr>();
        out->loc = expr.loc;
        if (meta.isSingleton) {
            if (hasInvokeCandidate(ctorTypeId))
                return checkCallOnMemberExpr(expr, checkExpr(*expr.callee, ctorTypeId, false), "invoke", expr.callee.get(), expectedType);
            diagError(m_currentFile, expr.loc, "singleton object '" + name + "' cannot be instantiated");
            out->type = m_types.invalidType();
            return out;
        }
        std::vector<uint32_t> ctorCands;
        if (meta.primaryCtorFuncId != INVALID_LIR_ID)
            ctorCands.push_back(meta.primaryCtorFuncId);
        ctorCands.insert(ctorCands.end(), meta.secondaryCtorFuncIds.begin(), meta.secondaryCtorFuncIds.end());
        out->kind = HirExpr::Kind::StructConstruct;
        out->type = ctorTypeId;
        uint32_t matchedId = INVALID_LIR_ID;
        if (matchOverload(ctorCands, argViews, matchedId, expr.loc, name, &meta) != OverloadMatch::Selected)
            return out;
        out->symbolId = matchedId;
        const auto& sig = m_funcSigs[matchedId];
        checkMemberOrCtorVisibility(meta, sig, "constructor of '" + name + "'", expr.loc);

        // 闭合泛型的别名已确定所有者视图，沿用泛型构造的逻辑形参与类型上下文，不从实参重新推断
        if (!m_types.get(ctorTypeId).genericDisplayArgs.empty()) {
            checkPublicInlineAccess(meta.visibility, meta.isPublishedApi, m_types.nameOf(ctorTypeId), expr.loc);
            auto logical = logicalMethod(meta, matchedId);
            logical.typeParamBindings = meta.typeParamBindings;
            out->kind = HirExpr::Kind::Call;
            out->symType = m_symTypeActive ? concreteSym(ctorTypeId) : INVALID_SYM_TYPE_ID;
            out->genericCall = std::make_shared<HirGenericCall>(HirGenericCall{{}, logical.paramTypes});
            out->callArgs = checkAndOrderCallArgs(argViews, logical.paramTypes, logical.paramNames, logical.paramDefaults, 0u, nullptr, &logical, callArgSymsOf(logical, out->symType, logical.paramTypes));
            return out;
        }
        if (sig.captureTailCount == 0) {
            out->callArgs = checkAndOrderCallArgs(argViews, sig.paramTypes, sig.paramNames, sig.paramDefaults, 0u, nullptr, &sig, callArgSymsOf(sig, INVALID_SYM_TYPE_ID, sig.paramTypes));
        } else {
            auto userEnd = [&](const auto& values) { return values.end() - static_cast<ptrdiff_t>(sig.captureTailCount); };
            std::vector<TypeId> userPT(sig.paramTypes.begin(), userEnd(sig.paramTypes));
            std::vector<std::string> userPN(sig.paramNames.begin(), userEnd(sig.paramNames));
            std::vector<const AstExpr*> userPD(sig.paramDefaults.begin(), userEnd(sig.paramDefaults));
            out->callArgs = checkAndOrderCallArgs(argViews, userPT, userPN, userPD, 0u, nullptr, &sig, callArgSymsOf(sig, INVALID_SYM_TYPE_ID, userPT));
        }
        const bool isActiveLocal = std::ranges::any_of(m_state.activeLocalTypes, [&](const auto& alt) { return alt.typeId == ctorTypeId; });
        if (!isActiveLocal && !meta.captureOrigins.empty()) {
            for (const auto& origin : meta.captureOrigins)
                out->closureCaptureExprs.push_back(buildCapturedStorageReadExpr(origin, expr.loc));
        } else if (isActiveLocal && !m_state.enclosingThisStack.empty()) {
            out->object = buildThisRefExpr(m_state.enclosingThisStack.back(), expr.loc);
        }
        return out;
    };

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
            const auto elemSym = declaredElemSymType(expr, expectedType);
            if (m_symTypes.isValid(elemSym))
                out->castTargetSym = m_symTypes.internRawArray(elemSym);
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
            return buildArrayAllocHir(arrTid, std::move(out->operand), expr.loc, declaredElemSymType(expr, expectedType));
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

        // 按名字解析成功后不能因缺少挂起能力而回退。先只记录扩展接收者，不读取或捕获该值
        TypeId deferredInvoke = INVALID_TYPE_ID;
        size_t deferredThis = SIZE_MAX;
        auto directValue = [&](TypeId type, size_t receiver = SIZE_MAX) {
            const auto source = invokeSource(type);
            if (source == InvokeSource::Extension && deferredInvoke == INVALID_TYPE_ID) {
                deferredInvoke = type;
                deferredThis = receiver;
            }
            return source == InvokeSource::Direct;
        };
        size_t locScopeIdx = 0;
        const LocalBinding* local = lookupLocal(name, &locScopeIdx);
        const bool directLocal = local && directValue(local->type);

        // 局部函数调用
        if (const auto* lfList = lookupLocalFuncOverloads(name)) {
            std::vector<const LocalFuncInfo*> candidates;
            candidates.reserve(lfList->size());
            for (uint32_t id : *lfList)
                candidates.push_back(m_localFuncs[id].get());
            bool skip = false;
            const auto* matched = matchSimpleOverload(candidates, argViews, expr.loc, name, deferredInvoke != INVALID_TYPE_ID ? &skip : nullptr);
            if (!matched && !skip) {
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            if (matched) {
                const auto& lf = *matched;
                auto out = std::make_unique<HirExpr>();
                out->kind = HirExpr::Kind::LocalFuncCall;
                out->loc = expr.loc;
                out->symbolId = lf.id;
                out->type = lf.returnTypeKnown ? lf.returnType : m_types.invalidType();
                if (!lf.returnTypeKnown && lf.isChecking) {
                    diagError(m_currentFile, expr.loc, "recursive call to local function '" + name + "' requires explicit return type");
                }
                if (m_symTypeActive) {
                    out->symType = lf.returnTypeKnown && m_symTypes.isValid(lf.returnSymType) ? lf.returnSymType : m_symTypes.unknown();
                }
                const CallArgSyms syms{lf.paramSymTypes, {}, true, m_hirMod->localContracts[lf.id].isSuspend, lf.varargParamIndex, lf.varargElemType};
                out->callArgs = checkAndOrderCallArgs(argViews, lf.paramTypes, lf.paramNames, lf.paramDefaults, 0u, nullptr, nullptr, syms, lf.defaultScope.get());
                for (const auto& origin : lf.captureOrigins) {
                    out->closureCaptureExprs.push_back(buildCapturedStorageReadExpr(origin, expr.loc));
                }
                return out;
            }
        }

        // 函数值和成员 invoke 保持原有优先级
        if (directLocal) {
            const bool isClosure = m_types.get(m_types.unwrapNullable(local->type)).kind == TypeKind::Function;
            auto calleeHir = buildLocalValueReadExpr(name, *local, locScopeIdx, expr.callee->loc);
            if (!isClosure)
                return checkCallOnMemberExpr(expr, std::move(calleeHir), "invoke", expr.callee.get(), expectedType);
            if (m_types.isNullable(calleeHir->type)) {
                diagError(m_currentFile, expr.loc, "cannot directly invoke nullable function '" + name + "'; use '" + name + "?.invoke(...)'");
                calleeHir->type = m_types.invalidType();
                return calleeHir;
            }
            return checkClosureCall(expr, std::move(calleeHir), argViews);
        }

        // 隐式 this 的方法、函数类型属性及带 invoke 的属性
        bool hasImplicitGenericExtension = false;
        TypeId genericCompanion = INVALID_TYPE_ID;
        auto callCompanion = [&](TypeId type) {
            auto sing = std::make_unique<HirExpr>();
            sing->kind = HirExpr::Kind::GetSingleton;
            sing->loc = expr.loc;
            sing->symbolId = m_structs.at(type).singletonId;
            sing->type = type;
            return checkCallOnMemberExpr(expr, std::move(sing), name, nullptr, expectedType, deferredInvoke != INVALID_TYPE_ID);
        };
        auto callImplicitProperty = [&](size_t index) {
            const auto ctx = m_state.enclosingThisStack[index];
            if (isReceiverBlockedByDslMarker(index))
                diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + ctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + ctx.typeLabel + "' explicitly");
            return checkPropertyCall(expr, buildThisRefExpr(ctx, expr.loc), name, expectedType);
        };
        if (!m_state.enclosingThisStack.empty()) {
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                if (m_types.get(tctx.structType).kind == TypeKind::Interface) {
                    std::vector<const InterfaceMethodSig*> cands;
                    collectInterfaceMethods(tctx.structType, name, cands);
                    const auto* prop = interfaceProperty(tctx.structType, name);
                    const bool directProperty = prop && directValue(prop->type, ti - 1);
                    if (!cands.empty()) {
                        bool skip = false;
                        const InterfaceMethodSig* matched = matchSimpleOverload(cands, argViews, expr.loc, name, deferredInvoke != INVALID_TYPE_ID ? &skip : nullptr);
                        if (skip)
                            continue;
                        if (isReceiverBlockedByDslMarker(ti - 1))
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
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
                    if (directProperty)
                        return callImplicitProperty(ti - 1);
                    continue;
                }
                auto sit = m_structs.find(tctx.structType);
                if (sit == m_structs.end()) {
                    continue;
                }
                const auto& meta = sit->second;
                const bool directProperty = directValue(meta.propertyType(name), ti - 1);
                uint32_t matchedId = INVALID_LIR_ID;
                const auto match = matchOrdinaryMethod(expr, meta, name, argViews, matchedId, deferredInvoke != INVALID_TYPE_ID);
                if (match == OverloadMatch::Rejected) {
                    auto err = std::make_unique<HirExpr>();
                    err->loc = expr.loc;
                    err->type = m_types.invalidType();
                    return err;
                }
                if (match == OverloadMatch::Selected) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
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
                if (meta.genericMethods.count(name)) {
                    if (isReceiverBlockedByDslMarker(ti - 1)) {
                        diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                    }
                    std::unique_ptr<HirExpr> selfRecv;
                    if (auto gmCall = tryResolveGenericMethodCall(expr, tctx.structType, selfRecv, name, argViews, nullptr, expectedType, &tctx, deferredInvoke != INVALID_TYPE_ID)) {
                        return gmCall;
                    }
                }
                if (directProperty)
                    return callImplicitProperty(ti - 1);
            }
            // 在 enclosingThisStack 的隐式接收者上查找扩展函数（由内向外）
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti - 1];
                ExtFuncMatch em = resolveExtensionCall(tctx.structType, name, argViews, expr);
                hasImplicitGenericExtension |= em.hasGeneric;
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
            for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                const auto ext = lookupExtensionProp(m_state.enclosingThisStack[ti - 1].structType, name, expr.loc);
                if (ext.found && ext.prop && directValue(ext.prop->propType, ti - 1))
                    return callImplicitProperty(ti - 1);
            }
            if (auto backSit = m_structs.find(m_state.enclosingThisStack.back().structType); backSit != m_structs.end()) {
                const auto& meta = backSit->second;
                if (m_types.isValid(meta.companionTypeId)) {
                    const auto& cmeta = m_structs[meta.companionTypeId];
                    if (cmeta.methodOverloads.contains(name)) {
                        if (auto call = callCompanion(meta.companionTypeId))
                            return call;
                    } else if (auto methods = cmeta.genericMethods.find(name); methods != cmeta.genericMethods.end()) {
                        genericCompanion = meta.companionTypeId;
                        if (m_collectTemplate)
                            for (const auto& method : methods->second)
                                m_templateFacts[&expr].candidates.push_back(method.astDecl);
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
            auto type = m_structs.find(ctorTypeId);
            if (type == m_structs.end() || !type->second.isSingleton || invokeSource(ctorTypeId) != InvokeSource::Extension)
                return checkNamedCtor(ctorTypeId, name, argViews);
            directValue(ctorTypeId);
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
                    // 同读取函数值一样经过依赖访问器、委托或 lateinit 检查，保留逻辑类型与使用依赖
                    return checkClosureCall(expr, checkExpr(*expr.callee, gb->type, false), argViews);
                }
                if (directValue(gb->type))
                    return checkCallOnMemberExpr(expr, checkExpr(*expr.callee, gb->type, false), "invoke", expr.callee.get(), expectedType);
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
        auto generic = visibleGenericFunctions(name);
        if (m_collectTemplate) {
            if (expr.callTypeArgs.empty())
                for (auto id : visibleCands)
                    if (auto* d = m_funcSigs[id].astDecl)
                        m_templateFacts[&expr].candidates.push_back(d);
            for (auto* t : generic)
                m_templateFacts[&expr].candidates.push_back(t->astDecl);
        }
        uint32_t matchedId = INVALID_LIR_ID;
        auto match = OverloadMatch::NotApplicable;
        // 新增的隐式泛型候选不能抢占已适用的顶层声明，也不应在此前捕获外层接收者
        const bool hasGeneric = !generic.empty() || hasImplicitGenericExtension || genericCompanion != INVALID_TYPE_ID;
        if (!visibleCands.empty() && (expr.callTypeArgs.empty() || !hasGeneric))
            match = matchOverload(visibleCands, argViews, matchedId, expr.loc, name, nullptr, hasGeneric || deferredInvoke != INVALID_TYPE_ID);
        if (match == OverloadMatch::NotApplicable) {
            if (auto gcall = tryResolveGenericFuncCall(expr, name, generic, argViews, expectedType, deferredInvoke != INVALID_TYPE_ID))
                return gcall;
            if (hasImplicitGenericExtension) {
                for (size_t ti = m_state.enclosingThisStack.size(); ti > 0; --ti) {
                    const auto tctx = m_state.enclosingThisStack[ti - 1];
                    std::unique_ptr<HirExpr> selfRecv;
                    if (auto ext = tryResolveGenericExtCall(expr, selfRecv, name, argViews, nullptr, expectedType, &tctx, deferredInvoke != INVALID_TYPE_ID)) {
                        if (isReceiverBlockedByDslMarker(ti - 1))
                            diagError(m_currentFile, expr.loc, "implicit access to outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
                        return ext;
                    }
                }
            }
            if (genericCompanion != INVALID_TYPE_ID) {
                if (auto call = callCompanion(genericCompanion))
                    return call;
            }
            if (deferredInvoke != INVALID_TYPE_ID) {
                if (deferredThis != SIZE_MAX)
                    return callImplicitProperty(deferredThis);
                auto receiver = checkExpr(*expr.callee, deferredInvoke, false);
                return checkCallOnMemberExpr(expr, std::move(receiver), "invoke", expr.callee.get(), expectedType);
            }
            if (!visibleCands.empty())
                diagError(m_currentFile, expr.loc, "no overload of '" + name + "' matches the provided arguments");
            else if (!name.empty() && name != "<invalid>")
                diagError(m_currentFile, expr.loc, "unresolved function '" + name + "'");
        }
        if (match != OverloadMatch::Selected) {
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
                if (hasGeneric) {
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
                                if (sawNamed && !argViews[ai].trailingLambda) {
                                    shapeOk = false;
                                    break;
                                }
                                pidx = static_cast<uint32_t>(argViews[ai].position(ai, csig.paramTypes.size()));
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
                                    if (argViews[ai].name.empty() && ca.paramIndex == argViews[ai].position(ai, chosenSig.paramTypes.size())) {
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
            const bool hasRivals = visibleCands.size() > 1u || !generic.empty();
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
                    return checkNamedCtor(nestedTid, qualPath, argViews);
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
        // 空接收者或 Err 不会求值任何实参，不能带入只在调用路径建立的事实
        auto skipped = m_state.smartCasts;
        {
            ExpectedSymScope symScope(*this, actionExpSym);
            action = checkCallOnMemberExpr(expr, std::move(tmpRef), mem.name, mem.object.get(), actionExp);
        }
        if (isResultRecv || mayBeNullable(recvType, recv->symType))
            m_state.smartCasts = action->type == m_types.nothingType() ? std::move(skipped) : intersectEnvs(skipped, m_state.smartCasts);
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

std::unique_ptr<HirExpr> TypeChecker::checkCallOnMemberExpr(const AstExpr& expr, std::unique_ptr<HirExpr> recv, const std::string& mName, const AstExpr* rawRecvAst, TypeId expectedType, bool hasFallback) {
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

    const bool operatorSyntax = rawRecvAst && rawRecvAst == expr.callee.get();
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
            for (TypeId boundIface : bit->second) {
                collectInterfaceMethods(boundIface, mName, cands);
            }
            if (!cands.empty()) {
                const InterfaceMethodSig* matched = matchSimpleOverload(cands, argViews, expr.loc, mName);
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

    // 属性只靠扩展 invoke 可调用时，先尝试同名方法及扩展函数
    auto property = InvokeSource::None;
    if (rKind == TypeKind::Interface) {
        if (!operatorSyntax) {
            if (const auto* ipm = interfaceProperty(recvType, mName))
                property = invokeSource(ipm->type);
        }
        std::vector<const InterfaceMethodSig*> cands;
        collectInterfaceMethods(recvType, mName, cands);
        if (!cands.empty()) {
            bool skip = false;
            const auto* matched = matchSimpleOverload(cands, argViews, expr.loc, mName, property == InvokeSource::Extension ? &skip : nullptr);
            if (!matched && !skip) {
                auto err = std::make_unique<HirExpr>();
                err->loc = expr.loc;
                err->type = m_types.invalidType();
                return err;
            }
            if (matched) {
                if (mName == "invoke" && rawRecvAst == expr.callee.get() && !matched->isOperator) {
                    // 菱形继承的首个声明提供参数名和默认值，运算符资格按合并后的同签名槽判定
                    const auto& slots = m_interfaces.at(recvType).slots;
                    const bool inherited = std::ranges::any_of(slots, [&](const auto& slot) { return slot.kind == InterfaceSlotSpec::Kind::Method && slot.name == mName && slot.isOperator && slot.paramTypes == matched->paramTypes; });
                    checkInvokeOperator(expr, rawRecvAst, mName, inherited);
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
        }
        if (property == InvokeSource::Direct)
            return checkPropertyCall(expr, std::move(recv), mName, expectedType);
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

        uint32_t matchedId = INVALID_LIR_ID;
        if (!operatorSyntax)
            property = invokeSource(meta.propertyType(mName));
        const bool canDefer = hasFallback || property == InvokeSource::Extension;
        const auto match = matchOrdinaryMethod(expr, meta, mName, argViews, matchedId, canDefer);
        if (match == OverloadMatch::Rejected) {
            auto err = std::make_unique<HirExpr>();
            err->loc = expr.loc;
            err->type = m_types.invalidType();
            return err;
        }
        if (match == OverloadMatch::Selected) {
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
            if (mName == "invoke")
                checkInvokeOperator(expr, rawRecvAst, mName, meta.isOperatorMethod(matchedId, sig));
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
            if (auto gmCall = tryResolveGenericMethodCall(expr, recvType, recv, mName, argViews, rawRecvAst, expectedType, nullptr, canDefer)) {
                return gmCall;
            }
        }
        if (property == InvokeSource::Direct)
            return checkPropertyCall(expr, std::move(recv), mName, expectedType);
        if (hasFallback)
            return nullptr;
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
        ExtFuncMatch em = resolveExtensionCall(recvType, mName, argViews, expr);
        if (em.found) {
            const FuncSig sig = m_funcSigs[em.funcId];
            checkInvokeOperator(expr, rawRecvAst, mName, sig.isOperator);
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
    if (auto gext = tryResolveGenericExtCall(expr, recv, mName, argViews, rawRecvAst, expectedType, nullptr, property == InvokeSource::Extension)) {
        return gext;
    }

    if (!operatorSyntax) {
        if (property == InvokeSource::Extension)
            return checkPropertyCall(expr, std::move(recv), mName, expectedType);
        const auto ext = lookupExtensionProp(recvType, mName, expr.loc);
        if (ext.found && ext.prop && hasInvokeCandidate(ext.prop->propType))
            return checkPropertyCall(expr, std::move(recv), mName, expectedType);

        // 支持接收者函数值以成员语法调用：scope.fn(args...) -> fn(scope, args...)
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
                const PropMeta* ipm = interfaceProperty(tctx.structType, expr.name);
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

std::unique_ptr<HirExpr> TypeChecker::checkUnaryExpr(const AstExpr& expr, TypeId expectedType, ConditionFacts* condition) {
    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::Unary;
    out->loc = expr.loc;
    out->unaryOp = expr.unaryOp;
    TypeId operandExpected = (expr.unaryOp == UnaryOp::Not) ? m_types.booleanType() : expectedType;
    out->operand = checkExpr(*expr.operand, operandExpected, false, INVALID_SYM_TYPE_ID, expr.unaryOp == UnaryOp::Not ? condition : nullptr);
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
        if (condition)
            std::swap(condition->whenTrue, condition->whenFalse);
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
        if (!checkStaticTypeRelation(lhs->type, targetT, varOrd)) {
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
        out->castTargetSym = tSym;
        if (m_symTypes.isValid(tSym)) {
            out->symType = expr.isSafeCast ? m_symTypes.internNullable(tSym) : tSym;
        } else {
            out->symType = m_symTypes.unknown();
        }
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::checkBinaryExpr(const AstExpr& expr, TypeId expectedType, ConditionFacts* condition) {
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
        auto skipped = m_state.smartCasts;
        auto rhsHir = checkExpr(*expr.rhs, rhsExp, false, m_types.isValid(expectedType) ? expectedSym : unwrappedLhsSym);
        TypeId rt = rhsHir->type;
        // 左侧非空或为 Ok 时跳过右项。提前退出也不参加后续事实的汇合
        if (lt != m_types.nullableNothingType()) {
            if (rt == m_types.nothingType() || (!isResultLhs && !mayBeNullable(lt, lhsHir->symType)))
                m_state.smartCasts = std::move(skipped);
            else
                m_state.smartCasts = intersectEnvs(skipped, m_state.smartCasts);
        }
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
        // 直接传递左右项求值后的事实，不能从整棵表达式重新提取已经被右项改写的左项判定
        const bool isAnd = expr.binaryOp == BinaryOp::And;
        ConditionFacts left;
        out->lhs = checkExpr(*expr.lhs, m_types.booleanType(), false, INVALID_SYM_TYPE_ID, &left);
        m_state.smartCasts = std::move(isAnd ? left.whenTrue : left.whenFalse);
        out->rhs = checkExpr(*expr.rhs, m_types.booleanType(), false, INVALID_SYM_TYPE_ID, condition);
        auto& skipped = isAnd ? left.whenFalse : left.whenTrue;
        auto& evaluated = condition ? (isAnd ? condition->whenFalse : condition->whenTrue) : m_state.smartCasts;
        evaluated = out->rhs->type == m_types.nothingType() ? std::move(skipped) : intersectEnvs(skipped, evaluated);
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
    ConditionFacts cf;
    out->cond = checkExpr(*expr.cond, m_types.booleanType(), false, INVALID_SYM_TYPE_ID, &cf);
    if (m_types.isValid(out->cond->type) && out->cond->type != m_types.booleanType() && out->cond->type != m_types.nothingType()) {
        diagError(m_currentFile, expr.cond->loc, "if condition must have type 'Boolean', got '" + m_types.nameOf(out->cond->type) + "'");
    }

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
    auto& target = m_state.loops[targetIdx];
    if (isBreak) {
        target.hasBreak = true;
    } else if (target.checkingDoBody) {
        target.continueFacts = target.firstSkippedLocal == INVALID_LIR_ID ? m_state.smartCasts : intersectEnvs(target.continueFacts, m_state.smartCasts);
        // 到达条件前仅退出内层块，目标 do 自己的清理在条件求值之后才运行
        invalidateDeferWrites(target.continueFacts, target.nestedDeferBase);
        target.firstSkippedLocal = std::min(target.firstSkippedLocal, localIdCounter());
    }
    out->symbolId = target.loopId;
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
std::unique_ptr<HirExpr> TypeChecker::checkExpr(const AstExpr& expr, TypeId expectedType, bool isStmtPosition, SymTypeId expectedSym, ConditionFacts* condition) {
    ExpectedSymScope symScope(*this, expectedSym);
    bool outer = m_dependent;
    if (m_collectTemplate)
        m_dependent = dependsOnParameter(expectedType);
    auto result = checkExprImpl(expr, expectedType, isStmtPosition, condition);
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
            checkSuspendCallAllowed(expr, *call);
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
    if (condition && !condition->computed)
        *condition = extractConditionFacts(result.get(), m_state.smartCasts);
    return result;
}

std::unique_ptr<HirExpr> TypeChecker::checkExprImpl(const AstExpr& expr, TypeId expectedType, bool isStmtPosition, ConditionFacts* condition) {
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
        return checkUnaryExpr(expr, expectedType, condition);
    case AstExpr::Kind::NullAssert:
        return checkNullAssertExpr(expr);
    case AstExpr::Kind::Propagate:
        return checkPropagateExpr(expr);
    case AstExpr::Kind::TypeCheck:
        return checkTypeCheckExpr(expr);
    case AstExpr::Kind::TypeCast:
        return checkTypeCastExpr(expr);
    case AstExpr::Kind::Binary:
        return checkBinaryExpr(expr, expectedType, condition);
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
        const PropMeta* ipm = interfaceProperty(objType, name);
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
