#include "frontend/typechecker.hpp"

#include "frontend/hir_visit.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>

namespace yk {

void TypeChecker::diagError(const std::string& file, const SourceLoc& loc, std::string msg) {
    m_diag.error(file.empty() ? m_sourceFile : file, loc, std::move(msg));
}

uint32_t TypeChecker::nextLoopId() {
    return m_nextLoopId++;
}

uint32_t& TypeChecker::localIdCounter() {
    if (!m_state.captureBarriers.empty()) {
        const auto& b = m_state.captureBarriers.back();
        if (b.kind == CaptureBarrierKind::Lambda) {
            return m_state.activeLambdas[b.ctxIndex].nextLocalId;
        }
        if (b.kind == CaptureBarrierKind::LocalFunc) {
            return m_localFuncs[m_state.activeLocalFuncs[b.ctxIndex].localFuncId]->nextLocalId;
        }
    }
    return m_state.nextLocalId;
}

uint32_t TypeChecker::allocLocalId() {
    return localIdCounter()++;
}

void TypeChecker::pushScope() {
    m_state.scopes.emplace_back();
    m_state.localFuncScopes.emplace_back();
    m_state.localTypeScopes.emplace_back();
}

void TypeChecker::popScope() {
    if (!m_state.scopes.empty()) {
        m_state.scopes.pop_back();
    }
    if (!m_state.localFuncScopes.empty()) {
        m_state.localFuncScopes.pop_back();
    }
    if (!m_state.localTypeScopes.empty()) {
        m_state.localTypeScopes.pop_back();
    }
}

bool TypeChecker::declareLocal(const std::string& name, LocalBinding binding, const SourceLoc& loc) {
    if (m_state.scopes.empty() || name == "<invalid>") {
        return false;
    }
    auto& top = m_state.scopes.back();
    if (top.find(name) != top.end()) {
        diagError(m_currentFile, loc, "redeclaration of local variable '" + name + "' in the same scope");
        return false;
    }
    if (m_symTypeActive && !m_symTypes.isValid(binding.symType)) {
        binding.symType = independentConcreteSym(binding.type);
    }
    if (binding.scopePath.empty()) {
        binding.scopePath = currentLexicalPath();
    }
    uint32_t rank = 0u;
    for (size_t si = 0u; si + 1u < m_state.scopes.size(); ++si) {
        if (m_state.scopes[si].find(name) != m_state.scopes[si].end()) {
            ++rank;
        }
    }
    binding.declCountKey = makeDeclCountKey(name, rank, binding.scopePath);
    ++m_state.allDeclCounts[binding.declCountKey];
    top.emplace(name, binding);
    return true;
}

std::string TypeChecker::currentLexicalPath() const {
    std::string out;
    for (size_t i = 0; i < m_state.lexicalPathStack.size(); ++i) {
        if (i > 0u) {
            out.push_back('/');
        }
        out += m_state.lexicalPathStack[i];
    }
    return out;
}

std::string TypeChecker::makeDeclCountKey(const std::string& name, uint32_t shadowRank, const std::string& scopePath) const {
    return std::to_string(m_state.declScopeToken) + "|" + name + "#" + std::to_string(shadowRank) + "@" + scopePath;
}

void TypeChecker::patchCaptureDeclCounts(HirExpr* root, const std::unordered_map<std::string, uint32_t>& counts) {
    if (root == nullptr) {
        return;
    }
    auto patchFunc = [&](auto&& selfFn, HirFunction& fn) -> void {
        for (auto& cid : fn.captureIdentities) {
            if (!cid.transientDeclCountKey.empty()) {
                auto it = counts.find(cid.transientDeclCountKey);
                if (it != counts.end() && it->second > cid.scopeDeclCount) {
                    cid.scopeDeclCount = it->second;
                }
                cid.transientDeclCountKey.clear();
            }
        }
        if (fn.body != nullptr) {
            patchCaptureDeclCounts(fn.body.get(), counts);
        }
        (void)selfFn;
    };
    std::function<void(HirExpr*)> walkE;
    auto walkLV = [&](const HirLValue& lv) {
        walkE(lv.rootExpr.get());
        for (const auto& s : lv.steps) {
            walkE(s.indexExpr.get());
            for (const auto& ia : s.indexArgs) {
                walkE(ia.get());
            }
        }
    };
    walkE = [&](HirExpr* e) {
        if (e == nullptr) {
            return;
        }
        if (e->closureFunc != nullptr) {
            patchFunc(patchFunc, *e->closureFunc);
        }
        for (const auto& te : e->templateExprs) {
            walkE(te.get());
        }
        walkE(e->object.get());
        walkE(e->indexExpr.get());
        walkE(e->safeAction.get());
        walkE(e->fallbackExpr.get());
        for (const auto& ea : e->enumPayloadArgs) {
            walkE(ea.get());
        }
        walkE(e->operand.get());
        walkE(e->lhs.get());
        walkE(e->rhs.get());
        if (e->isMutatingCall) {
            walkLV(e->mutatingLValue);
        }
        for (const auto& ca : e->callArgs) {
            walkE(ca.value.get());
            if (ca.isMutPtr) {
                walkLV(ca.mutPtrLValue);
            }
        }
        walkE(e->arrayInitBody.get());
        for (const auto& ae : e->arrayElems) {
            walkE(ae.get());
        }
        for (const auto& ce : e->closureCaptureExprs) {
            walkE(ce.get());
        }
        walkE(e->cond.get());
        walkE(e->thenBranch.get());
        walkE(e->elseBranch.get());
        walkE(e->whenSubject.get());
        for (const auto& we : e->whenEntries) {
            for (const auto& wc : we.conditions) {
                walkE(wc.expr.get());
            }
            walkE(we.body.get());
        }
        for (const auto& st : e->stmts) {
            if (st == nullptr) {
                continue;
            }
            if (st->localFunc != nullptr) {
                patchFunc(patchFunc, *st->localFunc);
            }
            walkE(st->value.get());
            walkLV(st->lvalue);
            walkE(st->iterable.get());
            walkE(st->cond.get());
            walkE(st->body.get());
            walkE(st->expr.get());
        }
        walkE(e->tailExpr.get());
        walkE(e->returnValue.get());
    };
    walkE(root);
}

void TypeChecker::patchLocalTypeCaptureDeclCounts(const std::vector<TypeId>& localTypes, const std::unordered_map<std::string, uint32_t>& counts) {
    for (TypeId ltid : localTypes) {
        auto sit = m_structs.find(ltid);
        if (sit == m_structs.end() || sit->second.captureOrigins.empty()) {
            continue;
        }
        auto& dst = m_typeCaptureDeclCounts[ltid];
        if (dst.size() < sit->second.captureOrigins.size()) {
            dst.resize(sit->second.captureOrigins.size(), 1u);
        }
        for (size_t oi = 0; oi < sit->second.captureOrigins.size(); ++oi) {
            const auto& k = sit->second.captureOrigins[oi].declCountKey;
            if (!k.empty()) {
                if (auto it = counts.find(k); it != counts.end() && it->second > dst[oi]) {
                    dst[oi] = it->second;
                }
            }
        }
    }
}

HirCaptureIdentity TypeChecker::makeHirCaptureIdentity(const CaptureOrigin& o) const {
    return makeHirCaptureIdentity(o, currentSymDeclScope());
}

HirCaptureIdentity TypeChecker::makeHirCaptureIdentity(const CaptureOrigin& o, const SymDeclScope& scope) const {
    HirCaptureIdentity cid;
    cid.sourceKind = static_cast<uint8_t>(o.kind == CaptureOrigin::Kind::This ? 2u : (o.storageIsParam && !o.isBoxed ? 1u : 0u));
    cid.isBoxed = static_cast<uint8_t>(o.isBoxed ? 1u : 0u);
    cid.shadowRank = o.shadowRank;
    cid.varName = o.varName;
    cid.scopePath = o.scopePath;
    cid.semanticType = o.semanticType;
    cid.storageType = o.storageType;
    cid.transientDeclCountKey = o.declCountKey;
    // 环境非空即处于泛型声明内，此时缺失的来源不得退回具体类型
    if (m_symTypes.isValid(o.symSemanticType) || !scope.empty()) {
        cid.logicalSemanticTypeKey = m_symTypes.isValid(o.symSemanticType) ? m_symTypes.format(o.symSemanticType, true, m_types, scope) : "#unknown";
    }
    if (m_symTypes.isValid(o.symStorageType) || !scope.empty()) {
        cid.logicalStorageTypeKey = m_symTypes.isValid(o.symStorageType) ? m_symTypes.format(o.symStorageType, true, m_types, scope) : "#unknown";
    }
    return cid;
}

void TypeChecker::collectExprCaptureOrigins(const HirExpr* expr, std::vector<CaptureOrigin>& outOrigins) const {
    if (expr == nullptr) {
        return;
    }
    std::unordered_set<uint32_t> boundLocals;
    std::unordered_set<uint64_t> seenKeys;
    auto pushOrigin = [&](const CaptureOrigin& o) {
        if (seenKeys.insert(o.key()).second) {
            outOrigins.push_back(o);
        }
    };
    auto resolveLocalId = [&](uint32_t id, bool isParam) -> bool {
        if (isParam && !m_state.activeLocalFuncs.empty()) {
            const auto& lf = *m_localFuncs[m_state.activeLocalFuncs.back().localFuncId];
            for (const auto& [ok, capId] : lf.outerKeyToCaptureId) {
                if (capId == id) {
                    for (const auto& orig : lf.captureOrigins) {
                        if (orig.key() == ok) {
                            pushOrigin(orig);
                            return true;
                        }
                    }
                }
            }
        }
        for (size_t si = m_state.scopes.size(); si > 0u; --si) {
            size_t scopeIdx = si - 1u;
            for (const auto& [name, lb] : m_state.scopes[scopeIdx]) {
                if (lb.isBoxed && !isParam && lb.boxLocalId == id) {
                    pushOrigin(makeLocalCaptureOrigin(name, lb, scopeIdx));
                    return true;
                }
                if (lb.id == id && lb.isParam == isParam) {
                    pushOrigin(makeLocalCaptureOrigin(name, lb, scopeIdx));
                    return true;
                }
            }
        }
        for (size_t ti = m_state.enclosingThisStack.size(); ti > 0u; --ti) {
            const auto& tctx = m_state.enclosingThisStack[ti - 1u];
            if (tctx.isParam == isParam && tctx.localId == id) {
                pushOrigin(makeThisCaptureOrigin(tctx));
                return true;
            }
        }
        return false;
    };
    auto tryResolveEnvAccess = [&](const HirExpr* e) -> bool {
        if (e == nullptr || e->kind != HirExpr::Kind::ClassFieldAccess || e->object == nullptr) {
            return false;
        }
        const HirExpr* obj = e->object.get();
        if (obj->kind == HirExpr::Kind::ParamRef && obj->symbolId == 0u && !m_state.activeLambdas.empty()) {
            const auto& lam = m_state.activeLambdas.back();
            for (const auto& c : lam.captures) {
                if (c.fieldIndex == e->fieldIndex) {
                    pushOrigin(c.origin);
                    return true;
                }
            }
        }
        if (!m_state.activeLocalTypes.empty()) {
            const auto& ltc = m_state.activeLocalTypes.back();
            bool isSelfRef = (obj->kind == HirExpr::Kind::ThisRef) || (m_state.inStructCtorOrInit && m_state.currentStructType == ltc.typeId && obj->kind == HirExpr::Kind::LocalRef && obj->symbolId == m_state.ctorSelfLocalId);
            if (isSelfRef) {
                auto sit = m_structs.find(ltc.typeId);
                if (sit != m_structs.end()) {
                    for (size_t ci = 0; ci < sit->second.captures.size() && ci < sit->second.captureOrigins.size(); ++ci) {
                        if (sit->second.captures[ci].innerParamIndex == e->fieldIndex) {
                            pushOrigin(sit->second.captureOrigins[ci]);
                            return true;
                        }
                    }
                }
            }
        }
        if (obj->kind == HirExpr::Kind::LocalRef && e->fieldIndex == 0u) {
            for (size_t si = m_state.scopes.size(); si > 0u; --si) {
                size_t scopeIdx = si - 1u;
                for (const auto& [name, lb] : m_state.scopes[scopeIdx]) {
                    if (lb.isBoxed && lb.boxLocalId == obj->symbolId) {
                        pushOrigin(makeLocalCaptureOrigin(name, lb, scopeIdx));
                        return true;
                    }
                }
            }
        }
        return false;
    };
    std::function<void(const HirExpr*)> walkExpr;
    std::function<void(const HirLValue&)> walkLV = [&](const HirLValue& lv) {
        if (lv.rootKind == HirLValue::RootKind::Local && !boundLocals.contains(lv.rootId)) {
            resolveLocalId(lv.rootId, false);
        } else if (lv.rootKind == HirLValue::RootKind::This) {
            if (!m_state.enclosingThisStack.empty()) {
                pushOrigin(makeThisCaptureOrigin(m_state.enclosingThisStack.back()));
            }
        }
        walkExpr(lv.rootExpr.get());
        for (const auto& st : lv.steps) {
            walkExpr(st.indexExpr.get());
            for (const auto& ia : st.indexArgs) {
                walkExpr(ia.get());
            }
        }
    };
    walkExpr = [&](const HirExpr* e) {
        if (e == nullptr) {
            return;
        }
        if (tryResolveEnvAccess(e)) {
            return;
        }
        if (e->kind == HirExpr::Kind::LocalRef) {
            if (!boundLocals.contains(e->symbolId)) {
                resolveLocalId(e->symbolId, false);
            }
            return;
        }
        if (e->kind == HirExpr::Kind::ParamRef || e->kind == HirExpr::Kind::CallArgParamRef) {
            resolveLocalId(e->symbolId, true);
            return;
        }
        if (e->kind == HirExpr::Kind::ThisRef) {
            if (!m_state.enclosingThisStack.empty()) {
                const EnclosingThisCtx* best = &m_state.enclosingThisStack.back();
                for (size_t ti = m_state.enclosingThisStack.size(); ti > 0u; --ti) {
                    const auto& tc = m_state.enclosingThisStack[ti - 1u];
                    if (tc.isParam && tc.localId == 0u && tc.structType == e->type) {
                        best = &tc;
                        break;
                    }
                }
                pushOrigin(makeThisCaptureOrigin(*best));
            }
            return;
        }
        if (e->kind == HirExpr::Kind::When && e->hasWhenSubjectVal) {
            boundLocals.insert(e->whenSubjectLocalId);
        }
        if (e->kind == HirExpr::Kind::ArrayInitLambda) {
            boundLocals.insert(e->arrayIdxLocalId);
        }
        if ((e->kind == HirExpr::Kind::SafeCall || e->kind == HirExpr::Kind::SafeMemberAccess) && e->safeTempLocalId != 0u) {
            boundLocals.insert(e->safeTempLocalId);
        }
        for (const auto& te : e->templateExprs) {
            walkExpr(te.get());
        }
        walkExpr(e->object.get());
        walkExpr(e->indexExpr.get());
        walkExpr(e->safeAction.get());
        walkExpr(e->fallbackExpr.get());
        for (const auto& ea : e->enumPayloadArgs) {
            walkExpr(ea.get());
        }
        walkExpr(e->operand.get());
        walkExpr(e->lhs.get());
        walkExpr(e->rhs.get());
        if (e->isMutatingCall) {
            walkLV(e->mutatingLValue);
        }
        for (const auto& ca : e->callArgs) {
            walkExpr(ca.value.get());
            if (ca.isMutPtr) {
                walkLV(ca.mutPtrLValue);
            }
        }
        walkExpr(e->arrayInitBody.get());
        for (const auto& ae : e->arrayElems) {
            walkExpr(ae.get());
        }
        for (const auto& ce : e->closureCaptureExprs) {
            walkExpr(ce.get());
        }
        walkExpr(e->cond.get());
        walkExpr(e->thenBranch.get());
        walkExpr(e->elseBranch.get());
        walkExpr(e->whenSubject.get());
        for (const auto& we : e->whenEntries) {
            for (const auto& wc : we.conditions) {
                walkExpr(wc.expr.get());
            }
            walkExpr(we.body.get());
        }
        for (const auto& st : e->stmts) {
            if (st == nullptr) {
                continue;
            }
            if (st->kind == HirStmt::Kind::VarDecl || st->kind == HirStmt::Kind::For) {
                boundLocals.insert(st->varId);
            } else if (st->kind == HirStmt::Kind::DestructureDecl) {
                for (const auto& d : st->destructureItems) {
                    boundLocals.insert(d.varId);
                }
            }
            walkExpr(st->value.get());
            walkLV(st->lvalue);
            walkExpr(st->iterable.get());
            walkExpr(st->cond.get());
            walkExpr(st->body.get());
            walkExpr(st->expr.get());
        }
        walkExpr(e->tailExpr.get());
        walkExpr(e->returnValue.get());
    };
    walkExpr(expr);
}

const TypeChecker::LocalBinding* TypeChecker::lookupLocal(const std::string& name, size_t* outScopeIdx) const {
    for (size_t idx = m_state.scopes.size(); idx > 0; --idx) {
        size_t scopeIdx = idx - 1;
        auto found = m_state.scopes[scopeIdx].find(name);
        if (found != m_state.scopes[scopeIdx].end()) {
            if (outScopeIdx != nullptr) {
                *outScopeIdx = scopeIdx;
            }
            return &found->second;
        }
    }
    return nullptr;
}

bool TypeChecker::hasCrossedBarrierForScope(size_t originScopeIdx) const {
    for (const auto& b : m_state.captureBarriers) {
        if (b.scopeDepth > originScopeIdx) {
            return true;
        }
    }
    return false;
}

TypeChecker::CaptureOrigin TypeChecker::makeLocalCaptureOrigin(const std::string& name, const LocalBinding& lb, size_t originScopeIdx) const {
    CaptureOrigin origin;
    origin.kind = CaptureOrigin::Kind::Local;
    origin.originScopeIdx = originScopeIdx;
    origin.varName = name;
    origin.scopePath = lb.scopePath;
    origin.declCountKey = lb.declCountKey;
    uint32_t rank = 0u;
    for (size_t si = 0u; si < originScopeIdx && si < m_state.scopes.size(); ++si) {
        if (m_state.scopes[si].find(name) != m_state.scopes[si].end()) {
            ++rank;
        }
    }
    origin.shadowRank = rank;
    origin.isBoxed = lb.isBoxed;
    origin.isLateinit = lb.isLateinit;
    origin.semanticType = lb.type;
    origin.symSemanticType = lb.symType;
    if (lb.isBoxed) {
        origin.storageId = lb.boxLocalId;
        origin.storageIsParam = false;
        origin.storageType = lb.boxClassType;
        if (m_symTypes.isValid(lb.symType)) {
            origin.symStorageType = const_cast<TypeChecker*>(this)->m_symTypes.internVarBox(lb.symType);
        }
    } else {
        origin.storageId = lb.id;
        origin.storageIsParam = lb.isParam;
        origin.storageType = lb.type;
        origin.symStorageType = lb.symType;
    }
    return origin;
}

TypeChecker::CaptureOrigin TypeChecker::makeThisCaptureOrigin(const EnclosingThisCtx& tctx) const {
    CaptureOrigin origin;
    origin.kind = CaptureOrigin::Kind::This;
    origin.originScopeIdx = tctx.scopeIdx;
    origin.varName = "this";
    origin.scopePath = tctx.scopePath;
    origin.declCountKey = tctx.declCountKey;
    uint32_t rank = 0u;
    for (const auto& e : m_state.enclosingThisStack) {
        if (e.scopeIdx < tctx.scopeIdx) {
            ++rank;
        }
    }
    origin.shadowRank = rank;
    origin.storageId = tctx.localId;
    origin.storageIsParam = tctx.isParam;
    origin.storageType = tctx.structType;
    origin.semanticType = tctx.structType;
    origin.symStorageType = tctx.symType;
    origin.symSemanticType = tctx.symType;
    origin.isThisClass = tctx.isClass;
    origin.isThisMutating = tctx.isMutating;
    return origin;
}

std::unique_ptr<HirExpr> TypeChecker::buildCapturedStorageReadExpr(const CaptureOrigin& origin, const SourceLoc& loc) {
    auto makeDirect = [&]() {
        auto out = std::make_unique<HirExpr>();
        out->loc = loc;
        if (origin.kind == CaptureOrigin::Kind::This) {
            if (!origin.storageIsParam) {
                out->kind = HirExpr::Kind::LocalRef;
                out->symbolId = origin.storageId;
            } else if (origin.storageId == 0u) {
                out->kind = HirExpr::Kind::ThisRef;
                out->symbolId = 0u;
            } else {
                out->kind = HirExpr::Kind::ParamRef;
                out->symbolId = origin.storageId;
            }
            out->type = origin.semanticType;
        } else {
            out->kind = origin.storageIsParam ? HirExpr::Kind::ParamRef : HirExpr::Kind::LocalRef;
            out->symbolId = origin.storageId;
            out->type = origin.storageType;
        }
        return out;
    };

    std::vector<CaptureBarrier> crossed;
    for (const auto& b : m_state.captureBarriers) {
        if (b.scopeDepth > origin.originScopeIdx) {
            crossed.push_back(b);
        }
    }
    if (crossed.empty()) {
        return makeDirect();
    }

    if (origin.kind == CaptureOrigin::Kind::This && !origin.isThisClass && origin.isThisMutating) {
        diagError(m_currentFile, loc, "cannot capture 'this' of a mutating struct method or initializer in a closure or local declaration");
        return makeDirect();
    }

    uint32_t curVarId = origin.storageId;
    bool curIsParam = origin.storageIsParam;
    const TypeId storageType = origin.storageType;
    const uint64_t originKey = origin.key();

    for (const auto& b : crossed) {
        if (b.kind == CaptureBarrierKind::LocalFunc) {
            auto& lf = m_localFuncs[m_state.activeLocalFuncs[b.ctxIndex].localFuncId];
            auto capIt = lf->outerKeyToCaptureId.find(originKey);
            if (capIt != lf->outerKeyToCaptureId.end()) {
                curVarId = capIt->second;
                curIsParam = true;
            } else {
                uint32_t capParamId = lf->nextLocalId++;
                uint32_t capParamIdx = static_cast<uint32_t>(lf->paramTypes.size() + lf->captures.size());
                HirCapture cap{curVarId, curIsParam, storageType, capParamIdx};
                lf->captures.push_back(cap);
                lf->captureOrigins.push_back(origin);
                lf->outerKeyToCaptureId.emplace(originKey, capParamId);
                if (lf->hirFunc != nullptr) {
                    lf->hirFunc->captures.push_back(cap);
                    lf->hirFunc->captureIdentities.push_back(makeHirCaptureIdentity(origin));
                    lf->hirFunc->localCount = lf->nextLocalId;
                    lf->hirFunc->params.push_back(HirParam{capParamId, SourceLoc{}, "__cap_" + origin.varName, storageType});
                }
                curVarId = capParamId;
                curIsParam = true;
            }
        } else if (b.kind == CaptureBarrierKind::LocalType) {
            auto& typeCtx = m_state.activeLocalTypes[b.ctxIndex];
            auto& meta = m_structs[typeCtx.typeId];
            if (typeCtx.outerKeyToFieldIdx.find(originKey) == typeCtx.outerKeyToFieldIdx.end()) {
                std::vector<StructFieldInfo> fields = m_types.get(typeCtx.typeId).fields;
                uint32_t capFieldIdx = static_cast<uint32_t>(fields.size());
                std::string capFieldName = "__cap_" + origin.varName + "_" + std::to_string(capFieldIdx);
                fields.push_back(StructFieldInfo{capFieldName, storageType, 0u, 0u, true, false});
                if (m_types.get(typeCtx.typeId).kind == TypeKind::Class) {
                    m_types.finalizeClassLayout(typeCtx.typeId, std::move(fields));
                } else {
                    m_types.finalizeStructLayout(typeCtx.typeId, std::move(fields));
                }
                m_types.refreshCompositeLayouts();
                meta.captures.push_back(HirCapture{curVarId, curIsParam, storageType, capFieldIdx});
                meta.captureOrigins.push_back(origin);
                typeCtx.outerKeyToFieldIdx.emplace(originKey, capFieldIdx);
            }
        } else if (b.kind == CaptureBarrierKind::Lambda) {
            auto& lamCtx = m_state.activeLambdas[b.ctxIndex];
            if (lamCtx.outerKeyToFieldIdx.find(originKey) == lamCtx.outerKeyToFieldIdx.end()) {
                uint32_t capFieldIdx = static_cast<uint32_t>(lamCtx.captures.size());
                lamCtx.captures.push_back(ActiveLambdaCapture{origin, capFieldIdx, loc});
                lamCtx.outerKeyToFieldIdx.emplace(originKey, capFieldIdx);
            }
        }
    }

    const CaptureBarrier& lastB = crossed.back();
    if (lastB.kind == CaptureBarrierKind::LocalFunc) {
        auto out = std::make_unique<HirExpr>();
        out->kind = HirExpr::Kind::ParamRef;
        out->loc = loc;
        out->symbolId = curVarId;
        out->type = storageType;
        return out;
    }
    if (lastB.kind == CaptureBarrierKind::LocalType) {
        const auto& typeCtx = m_state.activeLocalTypes[lastB.ctxIndex];
        uint32_t fidx = typeCtx.outerKeyToFieldIdx.at(originKey);
        auto thisRef = std::make_unique<HirExpr>();
        bool useCtorSelf = (m_state.inStructCtorOrInit && m_state.currentStructType == typeCtx.typeId && m_state.ctorSelfLocalId != INVALID_LIR_ID);
        thisRef->kind = useCtorSelf ? HirExpr::Kind::LocalRef : HirExpr::Kind::ThisRef;
        thisRef->symbolId = useCtorSelf ? m_state.ctorSelfLocalId : 0u;
        thisRef->loc = loc;
        thisRef->type = typeCtx.typeId;
        auto out = std::make_unique<HirExpr>();
        out->kind = (m_types.get(typeCtx.typeId).kind == TypeKind::Class) ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;
        out->loc = loc;
        out->object = std::move(thisRef);
        out->fieldIndex = fidx;
        out->type = storageType;
        return out;
    }

    auto& lamCtx = m_state.activeLambdas[lastB.ctxIndex];
    uint32_t fidx = lamCtx.outerKeyToFieldIdx.at(originKey);
    auto envRef = std::make_unique<HirExpr>();
    envRef->kind = HirExpr::Kind::ParamRef;
    envRef->loc = loc;
    envRef->symbolId = 0u;
    envRef->type = m_types.anyRefType();

    auto out = std::make_unique<HirExpr>();
    out->kind = HirExpr::Kind::ClassFieldAccess;
    out->loc = loc;
    out->object = std::move(envRef);
    out->fieldIndex = fidx;
    out->type = storageType;
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::buildLocalValueReadExpr(const std::string& name, const LocalBinding& lb, size_t originScopeIdx, const SourceLoc& loc) {
    if (lb.isInlinedFuncParam && !lb.isCrossinlineFuncParam) {
        for (const auto& cb : m_state.captureBarriers) {
            if (cb.scopeDepth <= originScopeIdx) {
                continue;
            }
            bool isInlLam = (cb.kind == CaptureBarrierKind::Lambda && cb.ctxIndex < m_state.activeLambdas.size() && m_state.activeLambdas[cb.ctxIndex].isInlineLambda && !m_state.activeLambdas[cb.ctxIndex].isCrossinline);
            if (!isInlLam) {
                diagError(m_currentFile, loc, "cannot capture inline parameter '" + name + "' in a non-inline closure or local declaration; mark it 'crossinline' or 'noinline'");
                break;
            }
        }
    }
    if (lb.isDelegated && lb.delegateGetFuncId != INVALID_LIR_ID) {
        LocalBinding delStorageLb;
        delStorageLb.id = lb.delegateLocalId;
        delStorageLb.isParam = false;
        delStorageLb.isVal = lb.isVal || !lb.delegateSetMutating;
        delStorageLb.type = lb.delegateType;
        delStorageLb.symType = lb.delegateSymType;
        delStorageLb.isBoxed = lb.isBoxed;
        delStorageLb.boxLocalId = lb.boxLocalId;
        delStorageLb.boxClassType = lb.boxClassType;
        auto delRef = buildLocalValueReadExpr("$delegate_" + name, delStorageLb, originScopeIdx, loc);
        auto callGet = std::make_unique<HirExpr>();
        callGet->kind = HirExpr::Kind::MethodCall;
        callGet->loc = loc;
        callGet->symbolId = lb.delegateGetFuncId;
        callGet->type = m_funcSigs[lb.delegateGetFuncId].returnType;
        callGet->object = std::move(delRef);
        auto value = coerceExprToType(std::move(callGet), lb.type, loc, nullptr);
        if (m_symTypeActive) {
            value->symType = m_symTypes.isValid(lb.symType) ? lb.symType : m_symTypes.unknown();
        }
        return value;
    }
    CaptureOrigin origin = makeLocalCaptureOrigin(name, lb, originScopeIdx);
    auto out = buildCapturedStorageReadExpr(origin, loc);
    if (lb.isBoxed) {
        auto fieldRead = std::make_unique<HirExpr>();
        fieldRead->kind = HirExpr::Kind::ClassFieldAccess;
        fieldRead->loc = loc;
        fieldRead->object = std::move(out);
        fieldRead->fieldIndex = 0u;
        fieldRead->type = lb.type;
        out = std::move(fieldRead);
    }
    if (lb.isLateinit) {
        auto chk = std::make_unique<HirExpr>();
        chk->kind = HirExpr::Kind::LateinitCheck;
        chk->loc = loc;
        chk->type = lb.type;
        chk->lateinitPropName = name;
        chk->object = std::move(out);
        out = std::move(chk);
    }
    if (m_symTypeActive) {
        out->symType = m_symTypes.isValid(lb.symType) ? lb.symType : m_symTypes.unknown();
    }
    return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
}

std::unique_ptr<HirExpr> TypeChecker::buildThisRefExpr(const EnclosingThisCtx& tctx, const SourceLoc& loc) {
    CaptureOrigin origin = makeThisCaptureOrigin(tctx);
    auto out = buildCapturedStorageReadExpr(origin, loc);
    if (m_symTypeActive) {
        out->symType = m_symTypes.isValid(tctx.symType) ? tctx.symType : m_symTypes.unknown();
    }
    return out;
}

std::unique_ptr<HirExpr> TypeChecker::buildThisRefExpr(const SourceLoc& loc) {
    if (m_state.enclosingThisStack.empty()) {
        auto fallback = std::make_unique<HirExpr>();
        fallback->kind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirExpr::Kind::LocalRef : HirExpr::Kind::ThisRef;
        fallback->symbolId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
        fallback->loc = loc;
        fallback->type = m_state.currentStructType;
        if (m_symTypeActive) {
            fallback->symType = m_symTypes.unknown();
        }
        return fallback;
    }
    return buildThisRefExpr(m_state.enclosingThisStack.back(), loc);
}

TypeId TypeChecker::unwrapFunExpected(TypeId expectedType) const {
    if (!m_types.isValid(expectedType)) {
        return INVALID_TYPE_ID;
    }
    TypeId base = m_types.unwrapNullable(expectedType);
    if (m_types.isValid(base) && m_types.get(base).kind == TypeKind::Function) {
        return base;
    }
    return INVALID_TYPE_ID;
}

bool TypeChecker::checkTypeCheckAndCastTargetAllowed(TypeId targetType, const SourceLoc& loc, const char* op) const {
    if (!m_types.isValid(targetType)) {
        return true;
    }
    TypeId base = m_types.unwrapNullable(targetType);
    if (m_types.isValid(base) && m_types.get(base).kind == TypeKind::Function) {
        m_diag.error(m_currentFile, loc, std::string("function type '") + m_types.nameOf(targetType) + "' cannot be used as target of '" + op + "'; use a 'fun interface' instead");
        return false;
    }
    return true;
}

TypeId TypeChecker::varargListType(TypeId element, const SourceLoc& loc, const std::string& file) {
    if (!m_types.isValid(element))
        return element;
    const TypeId list = instantiateGenericType("List", {element}, loc, file);
    return m_types.isValid(list) ? list : element;
}

// 源码声明写元素类型，函数体、函数引用和分派槽统一使用 List<T>，仅调用点按元素收集实参
TypeId TypeChecker::bindVararg(const AstFuncDecl& decl, size_t index, const std::string& file, TypeId element, size_t prefix, int32_t& varargIndex, TypeId& varargType, SymTypeId* elementSym) {
    const auto& param = decl.params[index];
    if (varargIndex >= 0)
        diagError(file, param.loc, "a function can have at most one 'vararg' parameter");
    if (param.defaultValue)
        diagError(file, param.loc, "'vararg' parameter cannot have a default value");
    if (decl.isInfix)
        diagError(file, param.loc, "'infix' function cannot have a 'vararg' parameter");
    if (index + 1 != decl.params.size()) {
        const auto next = index + 2 == decl.params.size() ? resolveTypeName(decl.params[index + 1].type, file) : INVALID_TYPE_ID;
        if (!m_types.isValid(next) || m_types.get(m_types.unwrapNullable(next)).kind != TypeKind::Function)
            diagError(file, param.loc, "'vararg' parameter must be the last parameter or immediately precede a trailing function parameter");
    }
    varargIndex = static_cast<int32_t>(prefix + index);
    varargType = element;
    if (elementSym && m_symTypes.isValid(*elementSym))
        *elementSym = m_symTypes.internGeneric("std.List", {*elementSym});
    return varargListType(element, param.loc, file);
}

const TypeChecker::InterfaceMethodSig* TypeChecker::slotMethod(const InterfaceSlotSpec& slot) const {
    const auto& methods = m_interfaces.at(slot.declaringInterface).abstractMethods;
    const auto method = std::ranges::find(methods, slot.declarationSlot, &InterfaceMethodSig::slotIdx);
    return method == methods.end() ? nullptr : &*method;
}

const TypeChecker::InterfaceMethodSig* TypeChecker::defaultProvider(HirInterfaceMethod origin) const {
    if (origin.iface == INVALID_TYPE_ID)
        return nullptr;
    return slotMethod(m_interfaces.at(origin.iface).slots.at(origin.slot));
}

void TypeChecker::interfaceContractError(TypeId owner, const std::string& file, SourceLoc loc, std::string message) {
    // 模板检查使用彼此独立的类型占位符。只带回当前声明的错误，不带回试配或嵌套实例的诊断
    if (m_proof && (m_inspectingType || m_inspectingOwner != INVALID_TYPE_ID)) {
        const auto* decl = m_interfaces.contains(owner) ? m_interfaces.at(owner).astDecl : m_structs.at(owner).astDecl;
        if ((m_inspectingType && decl == m_inspectingType) || owner == m_inspectingOwner)
            m_declarationErrors.push_back({file, loc.line, loc.column, true, DiagnosticKind::General, message});
    }
    diagError(file, loc, std::move(message));
}

int TypeChecker::visibilityRank(AstVisibility vis) {
    switch (vis) {
    case AstVisibility::Private:
        return 0;
    case AstVisibility::Internal:
        return 1;
    case AstVisibility::Public:
        return 2;
    }
    return 0;
}

AstVisibility TypeChecker::widerVisibility(AstVisibility a, AstVisibility b) {
    return visibilityRank(a) >= visibilityRank(b) ? a : b;
}

bool TypeChecker::isVisibilityNarrower(AstVisibility actual, AstVisibility required) {
    return visibilityRank(actual) < visibilityRank(required);
}

const char* TypeChecker::visibilityName(AstVisibility vis) {
    switch (vis) {
    case AstVisibility::Public:
        return "public";
    case AstVisibility::Internal:
        return "internal";
    case AstVisibility::Private:
        return "private";
    }
    return "private";
}

AstVisibility TypeChecker::AccessContract::widestVisibility() const {
    AstVisibility widest = AstVisibility::Private;
    for (const auto& g : grants) {
        widest = widerVisibility(widest, g.visibility);
    }
    return widest;
}

bool TypeChecker::AccessContract::anyPublishedInternal() const {
    return std::ranges::any_of(grants, [](const AccessGrant& g) { return g.visibility == AstVisibility::Internal && g.isPublishedApi; });
}

std::string TypeChecker::accessGrantModule(const AccessGrant& grant) const {
    if (!grant.ownerModule.empty()) {
        return grant.ownerModule;
    }
    if (m_types.isValid(grant.ownerType)) {
        if (auto it = m_interfaces.find(grant.ownerType); it != m_interfaces.end() && !it->second.ownerModule.empty()) {
            return it->second.ownerModule;
        }
        if (auto it = m_structs.find(grant.ownerType); it != m_structs.end() && !it->second.ownerModule.empty()) {
            return it->second.ownerModule;
        }
    }
    return m_moduleName;
}

TypeChecker::AccessContract TypeChecker::makeAccessContract(AstVisibility visibility, TypeId ownerType, const std::string& ownerModule, bool isPublishedApi, uint32_t ownerFileId) const {
    AccessContract contract;
    AccessGrant grant;
    grant.visibility = visibility;
    grant.ownerType = ownerType;
    grant.ownerModule = ownerModule;
    grant.ownerFileId = ownerFileId;
    grant.isPublishedApi = (visibility == AstVisibility::Internal && isPublishedApi);
    addAccessGrant(contract, std::move(grant));
    return contract;
}

void TypeChecker::addAccessGrant(AccessContract& contract, AccessGrant grant) const {
    if (grant.visibility == AstVisibility::Public) {
        contract.grants.clear();
        contract.grants.push_back(AccessGrant{AstVisibility::Public, INVALID_TYPE_ID, "", 0u, false});
        return;
    }
    if (std::ranges::any_of(contract.grants, [](const AccessGrant& g) { return g.visibility == AstVisibility::Public; })) {
        return;
    }
    grant.ownerModule = accessGrantModule(grant);
    grant.isPublishedApi = (grant.visibility == AstVisibility::Internal && grant.isPublishedApi);
    if (grant.visibility == AstVisibility::Private) {
        // 同模块的 internal 授权已经严格覆盖该模块内的 private 授权
        if (std::ranges::any_of(contract.grants, [&](const AccessGrant& g) { return g.visibility == AstVisibility::Internal && g.ownerModule == grant.ownerModule; })) {
            return;
        }
        for (const auto& g : contract.grants) {
            if (g.visibility == AstVisibility::Private && g.ownerType == grant.ownerType && g.ownerModule == grant.ownerModule && g.ownerFileId == grant.ownerFileId) {
                return;
            }
        }
        contract.grants.push_back(std::move(grant));
        return;
    }
    // Internal：按归属模块去重并合并 @PublishedApi，同时移除同模块内被支配的 private 授权
    std::erase_if(contract.grants, [&](const AccessGrant& g) { return g.visibility == AstVisibility::Private && g.ownerModule == grant.ownerModule; });
    for (auto& g : contract.grants) {
        if (g.visibility == AstVisibility::Internal && g.ownerModule == grant.ownerModule) {
            g.isPublishedApi |= grant.isPublishedApi;
            return;
        }
    }
    contract.grants.push_back(std::move(grant));
}

void TypeChecker::mergeAccessContracts(AccessContract& dst, const AccessContract& src) const {
    for (const auto& g : src.grants) {
        addAccessGrant(dst, g);
    }
}

const TypeChecker::AccessGrant* TypeChecker::firstUncoveredAccessGrant(const AccessContract& actual, const AccessContract& required) const {
    for (const auto& req : required.grants) {
        const std::string reqMod = accessGrantModule(req);
        const bool covered = std::ranges::any_of(actual.grants, [&](const AccessGrant& act) {
            if (act.visibility == AstVisibility::Public) {
                return true;
            }
            if (req.visibility == AstVisibility::Public) {
                return false;
            }
            if (req.visibility == AstVisibility::Internal) {
                return act.visibility == AstVisibility::Internal && accessGrantModule(act) == reqMod;
            }
            return act.visibility == AstVisibility::Internal || act.visibility == AstVisibility::Private;
        });
        if (!covered) {
            return &req;
        }
    }
    return nullptr;
}

bool TypeChecker::accessContractCovers(const AccessContract& actual, const AccessContract& required) const {
    return firstUncoveredAccessGrant(actual, required) == nullptr;
}

void TypeChecker::checkOverrideAccess(TypeId owner, const std::string& file, SourceLoc loc, std::string_view kind, const std::string& name, const AccessContract& required, const AccessContract& actual) {
    const AccessGrant* uncovered = firstUncoveredAccessGrant(actual, required);
    if (!uncovered) {
        return;
    }
    const AstVisibility actualWidest = actual.widestVisibility();
    if (isVisibilityNarrower(actualWidest, uncovered->visibility)) {
        interfaceContractError(owner, file, loc, "overriding " + std::string(kind) + " '" + name + "' cannot have narrower visibility '" + visibilityName(actualWidest) + "' than inherited '" + visibilityName(uncovered->visibility) + "'");
    } else {
        const std::string reqMod = accessGrantModule(*uncovered);
        const std::string actMod = actual.empty() ? m_moduleName : accessGrantModule(actual.grants.front());
        interfaceContractError(owner, file, loc, "overriding " + std::string(kind) + " '" + name + "' cannot satisfy 'internal' declaration from module '" + reqMod + "' with 'internal' declaration from module '" + actMod + "'");
    }
}

void TypeChecker::checkOverrideReturn(TypeId owner, const std::string& file, const AstFuncDecl& method, TypeId expected, TypeId actual) {
    if (m_types.isValid(expected) && m_types.isValid(actual) && expected != actual)
        interfaceContractError(owner, file, method.loc, "return type of overriding method '" + method.name + "' must match the interface exactly: expected '" + m_types.nameOf(expected) + "', got '" + m_types.nameOf(actual) + "'");
}

void TypeChecker::checkOverrideDefaults(TypeId owner, const std::string& file, const AstFuncDecl& method) {
    for (const auto& param : method.params)
        if (param.defaultValue)
            interfaceContractError(owner, file, param.loc, "overriding method '" + method.name + "' cannot declare a default argument for '" + param.name + "'");
}

void TypeChecker::mergeInterfaceContract(TypeId owner, const std::string& file, SourceLoc loc, TypeId expected, ArgumentDefaults& defaults, const InterfaceSlotSpec& incoming) {
    if (m_types.isValid(expected) && m_types.isValid(incoming.returnType) && expected != incoming.returnType)
        interfaceContractError(owner, file, loc, "incompatible inherited return types for '" + incoming.name + "': '" + m_types.nameOf(expected) + "' and '" + m_types.nameOf(incoming.returnType) + "'");
    if (defaults.empty()) {
        defaults = incoming.argumentDefaults;
        return;
    }
    for (size_t i = 0; i < incoming.argumentDefaults.size(); ++i) {
        const auto source = incoming.argumentDefaults[i];
        if (source.iface == INVALID_TYPE_ID || defaults[i] == source)
            continue;
        if (defaults[i].iface != INVALID_TYPE_ID)
            interfaceContractError(owner, file, loc, "multiple inherited default arguments for parameter " + std::to_string(i + 1) + " of '" + incoming.name + "'");
        else
            defaults[i] = source;
    }
}

// 默认实现和委托桥都只是执行入口，调用点嵌入的默认实参仍归接口声明所有
const TypeChecker::InterfaceMethodSig* TypeChecker::interfaceDefaultMethod(const FuncSig& sig) const {
    if (!sig.isClassMethod)
        return nullptr;
    if (auto iface = m_interfaces.find(sig.ownerStructType); iface != m_interfaces.end()) {
        const auto& methods = iface->second.abstractMethods;
        const auto method = std::ranges::find(methods, sig.id, &InterfaceMethodSig::defaultFuncId);
        return method != methods.end() ? &*method : nullptr;
    }
    if (auto cls = m_structs.find(sig.ownerStructType); cls != m_structs.end()) {
        const auto& members = cls->second.inheritedMembers;
        if (auto it = members.find(sig.id); it != members.end())
            return slotMethod(m_interfaces.at(it->second.iface).slots.at(it->second.slot));
    }
    return nullptr;
}

std::optional<TypeChecker::InterfacePropView> TypeChecker::interfaceProperty(TypeId type, const std::string& name) const {
    if (!m_types.isValid(type) || !m_interfaces.contains(type)) {
        return std::nullopt;
    }
    const auto& iface = m_interfaces.at(type);
    if (m_types.get(type).isIntersectionBound) {
        std::optional<InterfacePropView> merged;
        for (TypeId bound : iface.directSupers) {
            auto cand = interfaceProperty(bound, name);
            if (!cand) {
                continue;
            }
            if (!merged) {
                merged = std::move(cand);
                continue;
            }
            mergeAccessContracts(merged->getterAccess, cand->getterAccess);
            merged->visibility = merged->getterAccess.widestVisibility();
            merged->isPublishedApi = merged->getterAccess.anyPublishedInternal();
            if (!cand->isVal) {
                if (merged->isVal) {
                    merged->isVal = false;
                    merged->setterAccess = cand->setterAccess;
                    merged->setDispatchIface = cand->setDispatchIface;
                    merged->setDispatchSlot = cand->setDispatchSlot;
                } else {
                    mergeAccessContracts(merged->setterAccess, cand->setterAccess);
                }
                merged->setterVisibility = merged->setterAccess.widestVisibility();
                merged->setterPublishedApi = merged->setterAccess.anyPublishedInternal();
            }
        }
        return merged;
    }
    // 直接从合并后的接口槽独立组装读/写视图，保留完整访问契约，避免多继承顺序与单祖先归属分叉
    const InterfaceSlotSpec* getSlot = nullptr;
    const InterfaceSlotSpec* setSlot = nullptr;
    for (const auto& sl : iface.slots) {
        if (sl.name != name) {
            continue;
        }
        if (sl.kind == InterfaceSlotSpec::Kind::PropGet && !getSlot) {
            getSlot = &sl;
        } else if (sl.kind == InterfaceSlotSpec::Kind::PropSet && !setSlot) {
            setSlot = &sl;
        }
    }
    if (!getSlot) {
        return std::nullopt;
    }
    InterfacePropView view;
    view.name = name;
    view.type = getSlot->returnType;
    view.getterAccess = getSlot->access;
    view.visibility = view.getterAccess.widestVisibility();
    view.isPublishedApi = view.getterAccess.anyPublishedInternal();
    view.declaringInterface = getSlot->declaringInterface;
    view.getDispatchIface = getSlot->declaringInterface;
    view.getDispatchSlot = getSlot->declarationSlot;
    const auto& declProps = m_interfaces.at(getSlot->declaringInterface).abstractProps;
    if (auto it = declProps.find(name); it != declProps.end()) {
        view.loc = it->second.loc;
        view.symType = it->second.symType;
    }
    if (setSlot) {
        view.isVal = false;
        view.setterAccess = setSlot->access;
        view.setterVisibility = view.setterAccess.widestVisibility();
        view.setterPublishedApi = view.setterAccess.anyPublishedInternal();
        view.setterInterface = setSlot->declaringInterface;
        view.setDispatchIface = setSlot->declaringInterface;
        view.setDispatchSlot = setSlot->declarationSlot;
    } else {
        view.isVal = true;
        view.setterAccess = view.getterAccess;
        view.setterVisibility = view.visibility;
        view.setterPublishedApi = view.isPublishedApi;
        view.setterInterface = view.declaringInterface;
    }
    return view;
}

void TypeChecker::collectInterfaceMethods(TypeId type, const std::string& name, std::vector<const InterfaceSlotSpec*>& candidates) const {
    const auto& iface = m_interfaces.at(type);
    if (m_types.get(type).isIntersectionBound) {
        for (auto bound : iface.directSupers)
            collectInterfaceMethods(bound, name, candidates);
        return;
    }
    // 同一个槽可能经多条继承路径到达。直接调用、函数引用与重载试配只看最终的声明视图
    for (const auto& slot : iface.slots) {
        if (slot.kind != InterfaceSlotSpec::Kind::Method || slot.name != name)
            continue;
        if (const auto* method = slotMethod(slot); method && std::ranges::none_of(candidates, [&](const auto* other) { return slotMethod(*other) == method; }))
            candidates.push_back(&slot);
    }
}

bool TypeChecker::extractFunInterfaceMethodSig(TypeId ifaceType, InterfaceMethodSig& outSig) const {
    auto it = m_interfaces.find(ifaceType);
    if (it == m_interfaces.end() || !it->second.isFunInterface) {
        return false;
    }
    // abstractMethods 也含带默认体的声明。按展平后的唯一抽象槽回到原声明，保留继承和泛型代换后的调用能力
    const auto& slots = it->second.slots;
    const auto slot = std::ranges::find_if(slots, [](const auto& s) { return s.kind == InterfaceSlotSpec::Kind::Method && s.inheritedDefaults.empty(); });
    if (slot == slots.end())
        return false;
    const auto* method = slotMethod(*slot);
    if (!method)
        return false;
    outSig = *method;
    return true;
}

void TypeChecker::invalidateMutableCapturedSmartCastsOnSuspend() {
    if (m_state.smartCasts.entries.empty())
        return;
    for (size_t si = m_state.scopes.size(); si > 0u; --si) {
        for (const auto& [vname, lb] : m_state.scopes[si - 1u]) {
            (void)vname;
            if (!lb.isVal && lb.isBoxed && !lb.readOnlyCapture) {
                m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lb.id);
                if (lb.boxLocalId != INVALID_LIR_ID) {
                    m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, lb.boxLocalId);
                }
            }
        }
    }
}

void TypeChecker::checkSuspendCallAllowed(const AstExpr& expr, const HirExpr& call) {
    using E = HirExpr::Kind;
    invalidateMutableCapturedSmartCastsOnSuspend();
    const bool cleanup = m_state.deferDepth > 0 || m_state.inDeferBoundary;
    if (m_state.inSuspend && !cleanup)
        return;
    auto kind = DiagnosticKind::SuspendBoundary;
    // 单独判断调用能力是否依赖类型实参。调用结果或同一默认值内其他表达式依赖类型，均不影响已知的挂起约束
    if (m_collectTemplate && m_dependent) {
        auto it = m_templateFacts.find(&expr);
        bool known = it != m_templateFacts.end() && !it->second.candidates.empty() && std::ranges::all_of(it->second.candidates, [](const auto* d) { return d->isSuspend; });
        if (!known && !(call.kind == E::ClosureCall && call.object && call.object->kind == E::ParamRef))
            kind = DiagnosticKind::General;
    }
    const auto* callee = (call.kind == E::Call || call.kind == E::MethodCall) ? &m_funcSigs[call.symbolId] : nullptr;
    const auto calleeDesc = callee ? (callee->astDecl ? callee->astDecl->name : callee->name) : "invoke";
    if (cleanup) {
        m_diag.error(m_currentFile, expr.loc, "suspend call '" + calleeDesc + "' is not allowed inside 'defer'", kind);
    } else {
        m_diag.error(m_currentFile, expr.loc, "suspend call '" + calleeDesc + "' is only allowed from a suspend function or suspend lambda", kind);
    }
}

void TypeChecker::registerGenericOverload(std::vector<GenericFuncTemplate>& overloads, GenericFuncTemplate entry) {
    const auto& decl = *entry.astDecl;
    for (const auto& prev : overloads) {
        if (prev.ownerNamespace != entry.ownerNamespace || (prev.ownerFileId != entry.ownerFileId && prev.astDecl->visibility == AstVisibility::Private && decl.visibility == AstVisibility::Private))
            continue;
        if (overloadFingerprint(*prev.astDecl, true) == overloadFingerprint(decl, true)) {
            diagError(entry.sourceFile, decl.loc, "conflicting overloads for generic function '" + decl.name + "'");
            break;
        }
    }
    overloads.push_back(std::move(entry));
}

void TypeChecker::validateSuspendFuncDecl(const AstFuncDecl& decl, const std::string& file) {
    if (!decl.isSuspend) {
        return;
    }
    for (const auto& ann : decl.annotations) {
        if (ann.name == "External") {
            diagError(file, ann.loc, "@External function '" + decl.name + "' cannot be marked 'suspend'");
        }
    }
    if (decl.isTestEntry) {
        diagError(file, decl.loc, "generated entry '" + decl.name + "' cannot be marked 'suspend'");
    }
    if (decl.isMutating && !decl.isInline) {
        diagError(file, decl.loc, "non-inline 'mutating' function '" + decl.name + "' cannot be marked 'suspend'");
    }
    if (decl.isOperator && decl.name != "invoke") {
        diagError(file, decl.loc, "'suspend' operator function is only allowed for 'invoke', got '" + decl.name + "'");
    }
}

TypeId TypeChecker::getOrCreateVarBoxClass(TypeId valueType) {
    auto it = m_varBoxClasses.find(valueType);
    if (it != m_varBoxClasses.end()) {
        return it->second;
    }
    std::string mangle = "__YkBox_" + std::to_string(m_nextBoxClassId++) + "_" + m_types.get(valueType).mangleName;
    TypeId cid = m_types.reserveClass("YkBox<" + m_types.nameOf(valueType) + ">", mangle, false, false, false, false, true);
    std::vector<StructFieldInfo> fields;
    fields.push_back(StructFieldInfo{"value", valueType, 0u, 0u, false, false});
    m_types.finalizeClassLayout(cid, std::move(fields));
    m_types.refreshCompositeLayouts();
    m_varBoxClasses.emplace(valueType, cid);
    return cid;
}

const TypeChecker::SamWrapperInfo* TypeChecker::getOrCreateSamWrapper(TypeId ifaceType) {
    auto it = m_samWrappers.find(ifaceType);
    if (it != m_samWrappers.end()) {
        return &it->second;
    }
    InterfaceMethodSig samSig;
    if (!extractFunInterfaceMethodSig(ifaceType, samSig) || m_hirMod == nullptr) {
        return nullptr;
    }
    TypeId fnType = m_types.internFunction(samSig.paramTypes, samSig.returnType, false, samSig.isSuspend);
    std::string mangle = "__Sam_" + std::to_string(m_nextSamClassId++) + "_" + m_types.get(ifaceType).mangleName;
    TypeId clsId = m_types.reserveClass("<lambda>", mangle, false, false, false, false, true);
    std::vector<StructFieldInfo> fields;
    fields.push_back(StructFieldInfo{"__fn", fnType, 0u, 0u, true, false});
    m_types.finalizeClassLayout(clsId, std::move(fields));

    std::vector<TypeId> ifaces = {ifaceType};
    for (TypeId sup : m_interfaces[ifaceType].allSupers) {
        ifaces.push_back(sup);
    }
    m_types.setTypeInterfaces(clsId, std::move(ifaces));

    auto registerFuncMeta = [&](HirFunction hf) -> uint32_t {
        uint32_t fid = static_cast<uint32_t>(m_hirMod->functions.size());
        hf.id = fid;
        FuncSig sig;
        sig.id = fid;
        sig.name = hf.name;
        sig.sourceFile = hf.sourceFile;
        sig.visibility = AstVisibility::Internal;
        sig.isClassMethod = hf.isClassMethod;
        sig.isCtor = hf.isCtor;
        sig.isSuspend = hf.isSuspend;
        sig.ownerStructType = hf.ownerStructType;
        sig.returnType = hf.returnType;
        sig.returnTypeKnown = true;
        for (const auto& p : hf.params) {
            sig.paramNames.push_back(p.name);
            sig.paramTypes.push_back(p.type);
            sig.paramDefaults.push_back(nullptr);
        }
        m_hirMod->functions.push_back(std::move(hf));
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.push_back(true);
        return fid;
    };

    // 主构造: (fnType) -> clsId
    HirFunction ctorFn;
    ctorFn.loc = samSig.loc;
    ctorFn.sourceFile = m_currentFile;
    ctorFn.name = mangle + ".<ctor>";
    ctorFn.isCtor = true;
    ctorFn.ownerStructType = clsId;
    ctorFn.returnType = clsId;
    ctorFn.localCount = 2;
    ctorFn.params.push_back(HirParam{0u, samSig.loc, "__fn", fnType});
    auto ctorBlk = std::make_unique<HirExpr>();
    ctorBlk->kind = HirExpr::Kind::Block;
    ctorBlk->loc = samSig.loc;
    ctorBlk->type = m_types.unitType();
    {
        auto selfDecl = std::make_unique<HirStmt>();
        selfDecl->kind = HirStmt::Kind::VarDecl;
        selfDecl->loc = samSig.loc;
        selfDecl->varId = 1u;
        selfDecl->isVal = false;
        selfDecl->varType = clsId;
        selfDecl->varName = "__self";
        selfDecl->isCtorSelf = true;
        auto alloc = std::make_unique<HirExpr>();
        alloc->kind = HirExpr::Kind::ClassAlloc;
        alloc->loc = samSig.loc;
        alloc->type = clsId;
        selfDecl->value = std::move(alloc);
        ctorBlk->stmts.push_back(std::move(selfDecl));

        auto assign = std::make_unique<HirStmt>();
        assign->kind = HirStmt::Kind::Assign;
        assign->loc = samSig.loc;
        assign->assignOp = AssignOp::Assign;
        assign->lvalue.rootKind = HirLValue::RootKind::Local;
        assign->lvalue.rootId = 1u;
        assign->lvalue.rootType = clsId;
        HirLValueStep step;
        step.kind = HirLValueStep::Kind::ClassField;
        step.fieldIndex = 0u;
        step.resultType = fnType;
        assign->lvalue.steps.push_back(std::move(step));
        auto pRef = std::make_unique<HirExpr>();
        pRef->kind = HirExpr::Kind::ParamRef;
        pRef->loc = samSig.loc;
        pRef->symbolId = 0u;
        pRef->type = fnType;
        assign->value = std::move(pRef);
        ctorBlk->stmts.push_back(std::move(assign));

        auto ret = std::make_unique<HirExpr>();
        ret->kind = HirExpr::Kind::Return;
        ret->loc = samSig.loc;
        ret->type = m_types.nothingType();
        auto sRef = std::make_unique<HirExpr>();
        sRef->kind = HirExpr::Kind::LocalRef;
        sRef->loc = samSig.loc;
        sRef->symbolId = 1u;
        sRef->type = clsId;
        ret->returnValue = std::move(sRef);
        auto retSt = std::make_unique<HirStmt>();
        retSt->kind = HirStmt::Kind::Expr;
        retSt->expr = std::move(ret);
        ctorBlk->stmts.push_back(std::move(retSt));
    }
    ctorFn.body = std::move(ctorBlk);
    uint32_t ctorId = registerFuncMeta(std::move(ctorFn));

    // 抽象方法实现: override fun m(...) = this.__fn(...)
    HirFunction mFn;
    mFn.loc = samSig.loc;
    mFn.sourceFile = m_currentFile;
    mFn.name = mangle + "." + samSig.name;
    mFn.isClassMethod = true;
    mFn.isExprBody = true;
    mFn.isSuspend = samSig.isSuspend;
    mFn.ownerStructType = clsId;
    mFn.returnType = samSig.returnType;
    mFn.localCount = 1u + static_cast<uint32_t>(samSig.paramTypes.size());
    mFn.params.push_back(HirParam{0u, samSig.loc, "this", clsId});
    for (size_t pi = 0; pi < samSig.paramTypes.size(); ++pi) {
        std::string pn = (pi < samSig.paramNames.size() && !samSig.paramNames[pi].empty()) ? samSig.paramNames[pi] : ("p" + std::to_string(pi));
        mFn.params.push_back(HirParam{static_cast<uint32_t>(1u + pi), samSig.loc, std::move(pn), samSig.paramTypes[pi]});
    }
    auto thisRef = std::make_unique<HirExpr>();
    thisRef->kind = HirExpr::Kind::ThisRef;
    thisRef->loc = samSig.loc;
    thisRef->type = clsId;
    auto fnGet = std::make_unique<HirExpr>();
    fnGet->kind = HirExpr::Kind::ClassFieldAccess;
    fnGet->loc = samSig.loc;
    fnGet->object = std::move(thisRef);
    fnGet->fieldIndex = 0u;
    fnGet->type = fnType;
    auto call = std::make_unique<HirExpr>();
    call->kind = HirExpr::Kind::ClosureCall;
    call->loc = samSig.loc;
    call->type = samSig.returnType;
    call->object = std::move(fnGet);
    for (size_t pi = 0; pi < samSig.paramTypes.size(); ++pi) {
        auto argRef = std::make_unique<HirExpr>();
        argRef->kind = HirExpr::Kind::ParamRef;
        argRef->loc = samSig.loc;
        argRef->symbolId = static_cast<uint32_t>(1u + pi);
        argRef->type = samSig.paramTypes[pi];
        call->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(argRef)});
    }
    mFn.body = std::move(call);
    uint32_t methodId = registerFuncMeta(std::move(mFn));
    samSig.applyVararg(m_funcSigs[methodId]);
    if (m_logical)
        m_dispatchBridges.emplace(methodId, samSig.astDecl);

    // 子接口可能为父槽提供新的默认体，父接口视图也必须调用最终选中的实现
    const auto& slots = m_interfaces.at(ifaceType).slots;
    std::vector<ITableInfo> samITable;
    for (TypeId supIface : m_types.get(clsId).implementedInterfaces) {
        const auto& sim = m_interfaces[supIface];
        ITableInfo iti;
        iti.ifaceTypeHash = m_types.get(supIface).typeHash;
        iti.methodFuncIds.assign(sim.slots.size(), INVALID_LIR_ID);
        for (size_t si = 0; si < sim.slots.size(); ++si) {
            const auto& sl = sim.slots[si];
            const auto selected = std::ranges::find_if(slots, [&](const auto& s) { return s.kind == sl.kind && s.name == sl.name && s.paramTypes == sl.paramTypes; });
            if (selected == slots.end() || (!selected->inheritedDefaults.empty() && !selected->hasDefault)) {
                diagError(m_currentFile, samSig.loc, "no unique implementation of '" + sl.name + "' for SAM conversion to '" + m_types.nameOf(ifaceType) + "'");
                continue;
            }
            iti.methodFuncIds[si] = selected->hasDefault ? selected->defaultFuncId : methodId;
        }
        samITable.push_back(std::move(iti));
    }
    m_types.setTypeBaseVTable(clsId, INVALID_LIR_ID, INVALID_LIR_ID, INVALID_LIR_ID);
    m_types.setTypeITable(clsId, std::move(samITable));
    m_types.refreshCompositeLayouts();

    SamWrapperInfo info{ifaceType, clsId, fnType, ctorId, methodId};
    auto res = m_samWrappers.emplace(ifaceType, info);
    return &res.first->second;
}

namespace {

struct PreScanVar {
    const void* declPtr = nullptr;
    bool isVar = false;
    int barrierDepth = 0;
};

// 块内的最后写入位置。后声明的同名绑定要等到声明通过检查才有局部编号
struct DeferInputs {
    size_t position = 0;
    std::unordered_map<const void*, size_t> laterDecls;
    std::unordered_map<uint32_t, size_t> roots;
};

// 循环和延迟清理沿用捕获分析的遮蔽和解构规则
struct OuterWrites {
    const AstStmt* loop = nullptr;
    std::vector<const std::string*> names;
    uint32_t nestedLoops = 0;
    bool reenters = false;
    DeferInputs* deferred = nullptr;
};

struct PreScanContext {
    std::vector<std::unordered_map<std::string, PreScanVar>> scopes;
    int barrierDepth = 0;
    std::unordered_map<const void*, bool>* boxedDecls = nullptr;
    OuterWrites* writes = nullptr;
    std::vector<const AstTypeDecl*>* localSupertypes = nullptr;
    bool hasLocalDefault = false;

    void pushScope() {
        scopes.emplace_back();
    }
    void popScope() {
        if (!scopes.empty()) {
            scopes.pop_back();
        }
    }
    void declare(const std::string& name, const void* ptr, bool isVar) {
        if (!scopes.empty() && !name.empty() && name != "_" && name != "<invalid>") {
            scopes.back()[name] = PreScanVar{ptr, isVar, barrierDepth};
        }
    }
    void markIfCaptured(const std::string& name, bool write = false) {
        if (writes && !write)
            return;
        for (size_t i = scopes.size(); i > 0; --i) {
            auto it = scopes[i - 1].find(name);
            if (it != scopes[i - 1].end()) {
                if (boxedDecls && it->second.isVar && barrierDepth > it->second.barrierDepth && it->second.declPtr != nullptr) {
                    (*boxedDecls)[it->second.declPtr] |= write;
                }
                if (writes && writes->deferred && i == 1 && it->second.isVar)
                    writes->deferred->laterDecls[it->second.declPtr] = writes->deferred->position;
                return;
            }
        }
        if (writes)
            writes->names.push_back(&name);
    }
};

void preScanExpr(const AstExpr* expr, PreScanContext& ctx);
void preScanStmt(const AstStmt* stmt, PreScanContext& ctx);
void preScanTypeDecl(const AstTypeDecl* st, PreScanContext& ctx, bool includeInit);

void preScanStmt(const AstStmt* stmt, PreScanContext& ctx) {
    if (stmt == nullptr) {
        return;
    }
    const bool loop = ctx.writes && ctx.writes->loop && (stmt->kind == AstStmt::Kind::While || stmt->kind == AstStmt::Kind::DoWhile || stmt->kind == AstStmt::Kind::For);
    if (loop)
        ++ctx.writes->nestedLoops;
    switch (stmt->kind) {
    case AstStmt::Kind::VarDecl:
        preScanExpr(stmt->initExpr.get(), ctx);
        preScanExpr(stmt->delegateExpr.get(), ctx);
        ctx.declare(stmt->varName, stmt, !stmt->isVal);
        break;
    case AstStmt::Kind::DestructureDecl:
        preScanExpr(stmt->initExpr.get(), ctx);
        for (const auto& item : stmt->destructureItems) {
            if (!item.isWildcard) {
                ctx.declare(item.name, &item, !stmt->isVal);
            }
        }
        break;
    case AstStmt::Kind::Assign:
    case AstStmt::Kind::IncDec:
        if (stmt->target && stmt->target->kind == AstExpr::Kind::Ident)
            ctx.markIfCaptured(stmt->target->name, true);
        else {
            if (ctx.writes) {
                const AstExpr* root = stmt->target.get();
                while (root && (root->kind == AstExpr::Kind::MemberAccess || root->kind == AstExpr::Kind::SafeMemberAccess || root->kind == AstExpr::Kind::IndexAccess))
                    root = root->object.get();
                if (root && root->kind == AstExpr::Kind::Ident)
                    ctx.markIfCaptured(root->name, true);
            }
            preScanExpr(stmt->target.get(), ctx);
        }
        preScanExpr(stmt->value.get(), ctx);
        break;
    case AstStmt::Kind::While:
        ctx.pushScope();
        preScanExpr(stmt->cond.get(), ctx);
        preScanExpr(stmt->body.get(), ctx);
        ctx.popScope();
        break;
    case AstStmt::Kind::DoWhile:
        ctx.pushScope();
        if (stmt->body) {
            if (stmt->body->kind == AstExpr::Kind::Block) {
                for (const auto& bs : stmt->body->stmts) {
                    preScanStmt(bs.get(), ctx);
                }
                preScanExpr(stmt->body->tailExpr.get(), ctx);
            } else {
                preScanExpr(stmt->body.get(), ctx);
            }
        }
        preScanExpr(stmt->cond.get(), ctx);
        ctx.popScope();
        break;
    case AstStmt::Kind::For:
        preScanExpr(stmt->iterable.get(), ctx);
        ctx.pushScope();
        if (stmt->forIsDestructure) {
            for (const auto& item : stmt->destructureItems) {
                if (!item.isWildcard) {
                    ctx.declare(item.name, nullptr, false);
                }
            }
        } else {
            ctx.declare(stmt->varName, nullptr, false);
        }
        preScanExpr(stmt->body.get(), ctx);
        ctx.popScope();
        break;
    case AstStmt::Kind::Defer:
        preScanExpr(stmt->body.get(), ctx);
        break;
    case AstStmt::Kind::Expr:
        preScanExpr(stmt->expr.get(), ctx);
        break;
    case AstStmt::Kind::LocalFunc:
        if (stmt->localFunc) {
            ctx.barrierDepth++;
            ctx.pushScope();
            for (const auto& p : stmt->localFunc->params) {
                ctx.hasLocalDefault |= p.defaultValue != nullptr;
                preScanExpr(p.defaultValue.get(), ctx);
                ctx.declare(p.name, nullptr, false);
            }
            preScanExpr(stmt->localFunc->body.get(), ctx);
            ctx.popScope();
            ctx.barrierDepth--;
        }
        break;
    case AstStmt::Kind::LocalType:
        if (stmt->localType) {
            ctx.barrierDepth++;
            preScanTypeDecl(stmt->localType.get(), ctx, true);
            ctx.barrierDepth--;
        }
        break;
    }
    if (loop)
        --ctx.writes->nestedLoops;
}

void preScanExpr(const AstExpr* expr, PreScanContext& ctx) {
    if (expr == nullptr) {
        return;
    }
    switch (expr->kind) {
    case AstExpr::Kind::Continue:
        if (ctx.writes && ctx.writes->loop && !ctx.barrierDepth && (expr->name.empty() ? !ctx.writes->nestedLoops : expr->name == ctx.writes->loop->label))
            ctx.writes->reenters = true;
        break;
    case AstExpr::Kind::Ident:
        ctx.markIfCaptured(expr->name);
        break;
    case AstExpr::Kind::StringTemplate:
        for (const auto& te : expr->templateExprs) {
            preScanExpr(te.get(), ctx);
        }
        break;
    case AstExpr::Kind::MemberAccess:
    case AstExpr::Kind::SafeMemberAccess:
        preScanExpr(expr->object.get(), ctx);
        break;
    case AstExpr::Kind::IndexAccess:
        preScanExpr(expr->object.get(), ctx);
        preScanExpr(expr->indexExpr.get(), ctx);
        for (const auto& ia : expr->indexArgs) {
            preScanExpr(ia.get(), ctx);
        }
        break;
    case AstExpr::Kind::Unary:
    case AstExpr::Kind::NullAssert:
    case AstExpr::Kind::Propagate:
        preScanExpr(expr->operand.get(), ctx);
        break;
    case AstExpr::Kind::TypeCheck:
    case AstExpr::Kind::TypeCast:
        preScanExpr(expr->lhs ? expr->lhs.get() : expr->operand.get(), ctx);
        break;
    case AstExpr::Kind::Binary:
        preScanExpr(expr->lhs.get(), ctx);
        preScanExpr(expr->rhs.get(), ctx);
        break;
    case AstExpr::Kind::Call:
        preScanExpr(expr->callee.get(), ctx);
        for (const auto& ca : expr->callArgs) {
            preScanExpr(ca.value.get(), ctx);
        }
        preScanExpr(expr->trailingLambda.get(), ctx);
        break;
    case AstExpr::Kind::Lambda:
        ctx.barrierDepth++;
        ctx.pushScope();
        for (const auto& lp : expr->lambdaParams) {
            if (lp.isDestructure) {
                for (const auto& item : lp.destructureItems) {
                    if (!item.isWildcard) {
                        ctx.declare(item.name, nullptr, false);
                    }
                }
            } else {
                ctx.declare(lp.name, nullptr, false);
            }
        }
        preScanExpr(expr->lambdaBody.get(), ctx);
        ctx.popScope();
        ctx.barrierDepth--;
        break;
    case AstExpr::Kind::FuncRef:
        if (expr->hasQualifier && expr->object) {
            preScanExpr(expr->object.get(), ctx);
        }
        break;
    case AstExpr::Kind::If:
        preScanExpr(expr->cond.get(), ctx);
        preScanExpr(expr->thenBranch.get(), ctx);
        preScanExpr(expr->elseBranch.get(), ctx);
        break;
    case AstExpr::Kind::When:
        preScanExpr(expr->whenSubject.get(), ctx);
        ctx.pushScope();
        if (expr->hasWhenSubjectVal && !expr->whenSubjectValName.empty()) {
            ctx.declare(expr->whenSubjectValName, nullptr, false);
        }
        for (const auto& e : expr->whenEntries) {
            for (const auto& c : e.conditions) {
                preScanExpr(c.expr.get(), ctx);
            }
            preScanExpr(e.body.get(), ctx);
        }
        ctx.popScope();
        break;
    case AstExpr::Kind::Block:
        ctx.pushScope();
        for (const auto& st : expr->stmts) {
            preScanStmt(st.get(), ctx);
        }
        preScanExpr(expr->tailExpr.get(), ctx);
        ctx.popScope();
        break;
    case AstExpr::Kind::Return:
        preScanExpr(expr->returnValue.get(), ctx);
        break;
    case AstExpr::Kind::ObjectExpr:
        if (expr->objectDecl) {
            ctx.barrierDepth++;
            preScanTypeDecl(expr->objectDecl.get(), ctx, true);
            ctx.barrierDepth--;
        }
        break;
    default:
        break;
    }
}

void preScanTypeDecl(const AstTypeDecl* st, PreScanContext& ctx, bool includeInit) {
    if (st == nullptr) {
        return;
    }
    if (ctx.localSupertypes && !st->superInterfaces.empty())
        ctx.localSupertypes->push_back(st);
    if (includeInit) {
        for (const auto& del : st->superDelegates) {
            preScanExpr(del.get(), ctx);
        }
        ctx.pushScope();
        for (const auto& p : st->primaryParams) {
            if (!p.hasValVar) {
                ctx.declare(p.name, nullptr, false);
            }
            preScanExpr(p.defaultValue.get(), ctx);
        }
        for (const auto& item : st->initOrder) {
            if (item.kind == AstStructMemberItem::Kind::Field) {
                const auto& bf = st->bodyFields[item.index];
                if (bf.initExpr) {
                    preScanExpr(bf.initExpr.get(), ctx);
                }
                if (bf.delegateExpr) {
                    preScanExpr(bf.delegateExpr.get(), ctx);
                }
            } else if (item.index < st->initBlocks.size()) {
                preScanExpr(st->initBlocks[item.index].get(), ctx);
            }
        }
        ctx.popScope();
    }
    for (const auto& bf : st->bodyFields) {
        if (bf.getter.present && bf.getter.body) {
            ctx.pushScope();
            preScanExpr(bf.getter.body.get(), ctx);
            ctx.popScope();
        }
        if (bf.setter.present && bf.setter.body) {
            ctx.pushScope();
            ctx.declare(bf.setter.paramName, nullptr, false);
            preScanExpr(bf.setter.body.get(), ctx);
            ctx.popScope();
        }
    }
    for (const auto& m : st->methods) {
        ctx.pushScope();
        for (const auto& p : m.params) {
            ctx.declare(p.name, nullptr, false);
            preScanExpr(p.defaultValue.get(), ctx);
        }
        preScanExpr(m.body.get(), ctx);
        ctx.popScope();
    }
    for (const auto& sc : st->secondaryCtors) {
        ctx.pushScope();
        for (const auto& p : sc.params) {
            ctx.declare(p.name, nullptr, false);
            preScanExpr(p.defaultValue.get(), ctx);
        }
        for (const auto& da : sc.delegateArgs) {
            preScanExpr(da.value.get(), ctx);
        }
        preScanExpr(sc.body.get(), ctx);
        ctx.popScope();
    }
}

} // namespace

// 局部类和对象表达式没有模块级名字，但仍可能是密封接口的直接实现
std::vector<std::pair<std::string, const AstTypeDecl*>> TypeChecker::localSupertypes() const {
    std::vector<std::pair<std::string, const AstTypeDecl*>> result;
    std::vector<const AstTypeDecl*> nested;
    PreScanContext ctx;
    ctx.localSupertypes = &nested;
    auto append = [&](const std::string& file, const AstTypeDecl* owner = nullptr) {
        for (const auto* decl : nested)
            if (decl != owner)
                result.emplace_back(file, decl);
        nested.clear();
    };
    for (size_t i = 0; i < m_allFuncs.size(); ++i) {
        for (const auto& param : m_allFuncs[i]->params)
            preScanExpr(param.defaultValue.get(), ctx);
        preScanExpr(m_allFuncs[i]->body.get(), ctx);
        append(m_funcFiles[i]);
    }
    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        const auto& global = *m_allGlobals[i];
        preScanExpr(global.initExpr.get(), ctx);
        preScanExpr(global.delegateExpr.get(), ctx);
        preScanExpr(global.getter.body.get(), ctx);
        preScanExpr(global.setter.body.get(), ctx);
        append(m_globalFiles[i]);
    }
    for (const auto& [file, paths] : m_typePaths) {
        for (const auto& entry : paths) {
            preScanTypeDecl(entry.second, ctx, true);
            append(file, entry.second);
            if (entry.second->companion) {
                preScanTypeDecl(entry.second->companion.get(), ctx, true);
                append(file);
            }
        }
    }
    return result;
}

void TypeChecker::invalidateLoopWrites(const AstStmt& loop, bool conditionOnly) {
    if (m_state.smartCasts.entries.empty())
        return;
    OuterWrites writes{&loop, {}};
    PreScanContext ctx{{}, 0, nullptr, &writes};
    if (conditionOnly) {
        // do-while 的条件内若没有回到条件的边，按正常从左到右的写入顺序检查
        preScanExpr(loop.cond.get(), ctx);
        if (!writes.reenters)
            return;
    } else if (loop.kind == AstStmt::Kind::For) {
        // 迭代表达式只在进入循环前执行一次，循环变量已登记
        preScanExpr(loop.body.get(), ctx);
    } else {
        preScanStmt(&loop, ctx);
    }
    for (const auto* name : writes.names) {
        size_t scope = 0;
        const auto* local = lookupLocal(*name, &scope);
        if (local && !local->isVal && !hasCrossedBarrierForScope(scope))
            m_state.smartCasts.invalidateRoot(SmartCastKey::RootKind::Local, local->isBoxed ? local->boxLocalId : local->id);
    }
}

void TypeChecker::checkDeferSuffix(const AstExpr& block, HirExpr& out, const AstExpr* doCondition, size_t first) {
    std::unique_ptr<DeferInputs> inputs;
    auto bind = [&](const std::string& name, size_t position) {
        size_t scope = 0;
        const auto* local = lookupLocal(name, &scope);
        if (local && !local->isVal && !hasCrossedBarrierForScope(scope))
            inputs->roots[local->isBoxed ? local->boxLocalId : local->id] = position;
    };
    auto bindLater = [&](const std::string& name, const void* decl) {
        if (auto it = inputs->laterDecls.find(decl); it != inputs->laterDecls.end())
            bind(name, it->second);
    };
    for (size_t i = first; i < block.stmts.size(); ++i) {
        const auto& stmt = *block.stmts[i];
        if (stmt.kind != AstStmt::Kind::Defer) {
            out.stmts.push_back(checkStmt(stmt));
            if (inputs && !inputs->laterDecls.empty()) {
                if (stmt.kind == AstStmt::Kind::VarDecl)
                    bindLater(stmt.varName, &stmt);
                else if (stmt.kind == AstStmt::Kind::DestructureDecl) {
                    for (const auto& item : stmt.destructureItems)
                        bindLater(item.name, &item);
                }
            }
            continue;
        }
        // 首次需要判断事实时只扫描一次本块余下语句。后登记的清理先执行，do 的条件也先于本层清理
        if (!inputs && !m_state.smartCasts.entries.empty()) {
            inputs = std::make_unique<DeferInputs>();
            OuterWrites writes;
            writes.deferred = inputs.get();
            PreScanContext ctx{{}, 0, nullptr, &writes};
            ctx.pushScope();
            for (size_t pos = i + 1; pos <= block.stmts.size(); ++pos) {
                inputs->position = pos;
                if (pos < block.stmts.size()) {
                    preScanStmt(block.stmts[pos].get(), ctx);
                } else {
                    preScanExpr(block.tailExpr.get(), ctx);
                    preScanExpr(doCondition, ctx);
                }
                for (const auto* name : writes.names)
                    bind(*name, pos);
                writes.names.clear();
            }
        }
        // 登记本身不执行清理，清理内新建或失效的事实都不能影响随后求值
        SmartCastEnv registered = m_state.smartCasts;
        if (inputs) {
            std::erase_if(m_state.smartCasts.entries, [&](const auto& entry) {
                auto last = inputs->roots.find(entry.first.rootId);
                return entry.first.rootKind == SmartCastKey::RootKind::Local && last != inputs->roots.end() && last->second > i;
            });
        }
        out.stmts.push_back(checkStmt(stmt));
        m_state.smartCasts = std::move(registered);
        if (doCondition)
            m_state.loops.back().nestedDeferBase = m_state.deferWrites.size();
    }
}

bool TypeChecker::needsFunctionInspection(const AstFuncDecl& decl) {
    if (hasDefault(decl))
        return true;
    // 未实例化的模板尚未登记局部函数，沿词法预扫描查找嵌套默认值
    PreScanContext ctx;
    preScanExpr(decl.body.get(), ctx);
    return ctx.hasLocalDefault;
}

void TypeChecker::collectBoxedVarDeclsForFunc(const AstFuncDecl& astFunc) {
    m_state.boxedVarDecls.clear();
    PreScanContext ctx{{}, 0, &m_state.boxedVarDecls};
    ctx.pushScope();
    for (const auto& p : astFunc.params) {
        ctx.declare(p.name, nullptr, false);
        preScanExpr(p.defaultValue.get(), ctx);
    }
    preScanExpr(astFunc.body.get(), ctx);
    ctx.popScope();
}

void TypeChecker::collectBoxedVarDeclsForExpr(const AstExpr* expr) {
    m_state.boxedVarDecls.clear();
    PreScanContext ctx{{}, 0, &m_state.boxedVarDecls};
    ctx.pushScope();
    preScanExpr(expr, ctx);
    ctx.popScope();
}

void TypeChecker::collectBoxedVarDeclsForTypeBody(const AstTypeDecl& st, bool includeInit, const AstExpr* extraExpr, const std::vector<AstParam>* extraParams) {
    m_state.boxedVarDecls.clear();
    PreScanContext ctx{{}, 0, &m_state.boxedVarDecls};
    if (includeInit) {
        for (const auto& del : st.superDelegates) {
            preScanExpr(del.get(), ctx);
        }
        ctx.pushScope();
        for (const auto& p : st.primaryParams) {
            if (!p.hasValVar) {
                ctx.declare(p.name, nullptr, false);
            }
            preScanExpr(p.defaultValue.get(), ctx);
        }
        for (const auto& item : st.initOrder) {
            if (item.kind == AstStructMemberItem::Kind::Field) {
                const auto& bf = st.bodyFields[item.index];
                if (bf.initExpr) {
                    preScanExpr(bf.initExpr.get(), ctx);
                }
                if (bf.delegateExpr) {
                    preScanExpr(bf.delegateExpr.get(), ctx);
                }
            } else if (item.index < st.initBlocks.size()) {
                preScanExpr(st.initBlocks[item.index].get(), ctx);
            }
        }
        ctx.popScope();
    }
    if (extraExpr != nullptr || extraParams != nullptr) {
        ctx.pushScope();
        if (extraParams != nullptr) {
            for (const auto& p : *extraParams) {
                ctx.declare(p.name, nullptr, false);
                preScanExpr(p.defaultValue.get(), ctx);
            }
        }
        preScanExpr(extraExpr, ctx);
        ctx.popScope();
    }
}

const std::vector<uint32_t>* TypeChecker::lookupLocalFuncOverloads(const std::string& name) const {
    for (size_t idx = m_state.localFuncScopes.size(); idx > 0; --idx) {
        auto it = m_state.localFuncScopes[idx - 1].find(name);
        if (it != m_state.localFuncScopes[idx - 1].end()) {
            return &it->second;
        }
    }
    return nullptr;
}

const TypeChecker::LocalFuncInfo* TypeChecker::lookupLocalFunc(const std::string& name) const {
    const auto* ov = lookupLocalFuncOverloads(name);
    if (ov == nullptr || ov->empty()) {
        return nullptr;
    }
    return m_localFuncs[ov->front()].get();
}

const TypeChecker::GlobalInfo* TypeChecker::lookupGlobalInFile(const std::string& name, const std::string& file) const {
    const FileScope* cur = file.empty() ? currentFileScope() : fileScopeByPath(file);
    if (cur == nullptr) {
        cur = currentFileScope();
    }
    auto it = m_globals.find(name);
    if (it != m_globals.end()) {
        if (matchSymbolInFileScope(cur, name, it->second.ownerModule, it->second.ownerNamespace, it->second.ownerFileId, it->second.visibility, name) > 0) {
            return &it->second;
        }
    }
    auto cit = m_globalKeysByShortName.find(name);
    if (cit != m_globalKeysByShortName.end()) {
        const GlobalInfo* best = nullptr;
        int bestPrio = 0;
        for (const auto& gkey : cit->second) {
            auto git = m_globals.find(gkey);
            if (git == m_globals.end()) {
                continue;
            }
            std::string shortName = gkey;
            auto dot = shortName.rfind('.');
            if (dot != std::string::npos) {
                shortName = shortName.substr(dot + 1);
            }
            int prio = matchSymbolInFileScope(cur, shortName, git->second.ownerModule, git->second.ownerNamespace, git->second.ownerFileId, git->second.visibility, name);
            if (prio > bestPrio) {
                bestPrio = prio;
                best = &git->second;
            }
        }
        if (best != nullptr) {
            return best;
        }
    }
    // 检查目标文件精确 import 别名（如 `import a.b.foo as bar`）
    if (cur != nullptr) {
        auto exIt = cur->exactImports.find(name);
        if (exIt != cur->exactImports.end()) {
            std::string fq = exIt->second.first + "." + exIt->second.second;
            auto git = m_globals.find(fq);
            if (git != m_globals.end() && matchSymbolInFileScope(cur, exIt->second.second, git->second.ownerModule, git->second.ownerNamespace, git->second.ownerFileId, git->second.visibility, name) > 0) {
                return &git->second;
            }
        }
    }
    return nullptr;
}

TypeChecker::GlobalInfo* TypeChecker::lookupGlobalInFileMut(const std::string& name, const std::string& file) {
    return const_cast<GlobalInfo*>(lookupGlobalInFile(name, file));
}

const TypeChecker::GlobalInfo* TypeChecker::lookupGlobal(const std::string& name) const {
    return lookupGlobalInFile(name, m_currentFile);
}

bool TypeChecker::applyPrecomputedConst(const AstPrecomputedConst& pc, TypeId annotType, ConstVal& out) {
    if (pc.kind == AstPrecomputedConst::Kind::None) {
        return false;
    }
    TypeId targetType = m_types.isValid(annotType) ? annotType : INVALID_TYPE_ID;
    switch (pc.kind) {
    case AstPrecomputedConst::Kind::Int: {
        if (!m_types.isValid(targetType)) {
            targetType = m_types.intType();
        }
        uint32_t w = m_types.isNumeric(targetType) ? m_types.intBitWidth(targetType) : 32u;
        uint64_t mask = (w >= 64u || w == 0u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
        out.kind = ConstVal::Kind::Int;
        out.type = targetType;
        out.intBits = static_cast<uint64_t>(pc.intVal) & mask;
        return true;
    }
    case AstPrecomputedConst::Kind::UInt: {
        if (!m_types.isValid(targetType)) {
            targetType = m_types.ulongType();
        }
        uint32_t w = m_types.isNumeric(targetType) ? m_types.intBitWidth(targetType) : 64u;
        uint64_t mask = (w >= 64u || w == 0u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
        out.kind = ConstVal::Kind::Int;
        out.type = targetType;
        out.intBits = pc.uintVal & mask;
        return true;
    }
    case AstPrecomputedConst::Kind::Float:
        if (!m_types.isValid(targetType)) {
            targetType = m_types.doubleType();
        }
        out.kind = ConstVal::Kind::Float;
        out.type = targetType;
        out.floatVal = pc.floatVal;
        return true;
    case AstPrecomputedConst::Kind::Bool:
        out.kind = ConstVal::Kind::Bool;
        out.type = m_types.booleanType();
        out.boolVal = pc.boolVal;
        return true;
    case AstPrecomputedConst::Kind::Char:
        out.kind = ConstVal::Kind::Char;
        out.type = m_types.charType();
        out.charVal = pc.charVal;
        return true;
    case AstPrecomputedConst::Kind::String:
        out.kind = ConstVal::Kind::String;
        out.type = m_types.stringType();
        out.strVal = pc.strVal;
        return true;
    case AstPrecomputedConst::Kind::None:
        break;
    }
    return false;
}

bool TypeChecker::ensureGlobalConstEvaluated(GlobalInfo& gi) {
    if (!gi.isConst) {
        return false;
    }
    if (gi.hasConstVal) {
        return true;
    }
    if (gi.astDecl != nullptr && gi.astDecl->precomputedConst.kind != AstPrecomputedConst::Kind::None) {
        ConstVal cv;
        if (!applyPrecomputedConst(gi.astDecl->precomputedConst, gi.type, cv)) {
            return false;
        }
        gi.type = cv.type;
        gi.constVal = std::move(cv);
        gi.hasConstVal = true;
        gi.initialized = true;
        return true;
    }
    if (gi.checking || gi.astDecl == nullptr || gi.astDecl->initExpr == nullptr) {
        return false;
    }
    gi.checking = true;
    ConstVal cv;
    bool ok = evalConstExpr(*gi.astDecl->initExpr, gi.type, cv, gi.sourceFile);
    gi.checking = false;
    if (!ok) {
        return false;
    }
    if (m_types.isValid(gi.type) && cv.type != gi.type) {
        diagError(gi.sourceFile, gi.loc, "type mismatch in 'const val': expected '" + m_types.nameOf(gi.type) + "', got '" + m_types.nameOf(cv.type) + "'");
        return false;
    }
    gi.type = cv.type;
    gi.constVal = std::move(cv);
    gi.hasConstVal = true;
    gi.initialized = true;
    return true;
}

bool TypeChecker::ensurePropConstEvaluated(StructMeta& meta, PropMeta& pm) {
    if (!pm.isConst) {
        return false;
    }
    if (pm.hasConstVal) {
        return true;
    }
    if (pm.astField != nullptr && pm.astField->precomputedConst.kind != AstPrecomputedConst::Kind::None) {
        ConstVal cv;
        if (!applyPrecomputedConst(pm.astField->precomputedConst, pm.type, cv)) {
            return false;
        }
        pm.type = cv.type;
        pm.constVal = std::move(cv);
        pm.hasConstVal = true;
        return true;
    }
    if (pm.constChecking || pm.astField == nullptr || pm.astField->initExpr == nullptr) {
        return false;
    }
    pm.constChecking = true;
    TypeId savedStructType = m_state.currentStructType;
    m_state.currentStructType = meta.typeId;
    ConstVal cv;
    bool ok = evalConstExpr(*pm.astField->initExpr, pm.type, cv, meta.sourceFile);
    m_state.currentStructType = savedStructType;
    pm.constChecking = false;
    if (!ok) {
        return false;
    }
    if (m_types.isValid(pm.type) && cv.type != pm.type) {
        diagError(meta.sourceFile, pm.loc, "type mismatch in 'const val': expected '" + m_types.nameOf(pm.type) + "', got '" + m_types.nameOf(cv.type) + "'");
        return false;
    }
    pm.type = cv.type;
    pm.constVal = std::move(cv);
    pm.hasConstVal = true;
    return true;
}

std::unique_ptr<HirFunction> TypeChecker::makeNestedFunction(uint32_t id, const SourceLoc& loc) const {
    auto fn = std::make_unique<HirFunction>();
    fn->id = id;
    fn->loc = loc;
    fn->sourceFile = m_currentFile;
    if (const auto* scope = currentFileScope())
        fn->declarationModule = scope->moduleName;
    return fn;
}

std::unique_ptr<HirExpr> TypeChecker::makeConstValExpr(const ConstVal& cv, const SourceLoc& loc, const std::string& owner, const std::string& contractKey) {
    auto out = std::make_unique<HirExpr>();
    out->embeddedModules = cv.embeddedModules;
    recordDepConstContract(owner, contractKey, cv, m_currentFile, out->embeddedModules);
    out->loc = loc;
    out->type = cv.type;
    switch (cv.kind) {
    case ConstVal::Kind::Int:
        out->kind = HirExpr::Kind::IntLit;
        out->rawIntBits = cv.intBits;
        break;
    case ConstVal::Kind::Float:
        out->kind = HirExpr::Kind::FloatLit;
        out->floatValue = cv.floatVal;
        out->isFloat32 = (cv.type == m_types.floatType());
        break;
    case ConstVal::Kind::Bool:
        out->kind = HirExpr::Kind::BoolLit;
        out->boolValue = cv.boolVal;
        break;
    case ConstVal::Kind::Char:
        out->kind = HirExpr::Kind::CharLit;
        out->charValue = cv.charVal;
        break;
    case ConstVal::Kind::String:
        out->kind = HirExpr::Kind::StringLit;
        out->stringValue = cv.strVal;
        break;
    default:
        out->kind = HirExpr::Kind::UnitLit;
        out->type = m_types.invalidType();
        break;
    }
    return out;
}

uint32_t TypeChecker::parseAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file) {
    uint32_t alignVal = 0;
    bool seenAlign = false;
    for (const auto& ann : anns) {
        if (ann.name != "Align") {
            continue;
        }
        if (seenAlign) {
            diagError(file, ann.loc, "duplicate @Align annotation");
            continue;
        }
        seenAlign = true;
        if (ann.args.size() != 1 || !ann.args[0].name.empty() || !ann.args[0].value) {
            diagError(file, ann.loc, "@Align expects exactly 1 integer argument");
            continue;
        }
        ConstVal cv;
        if (!evalConstExpr(*ann.args[0].value, m_types.intType(), cv, file) || cv.kind != ConstVal::Kind::Int) {
            diagError(file, ann.loc, "@Align argument must be a compile-time integer constant");
            continue;
        }
        int64_t n = static_cast<int64_t>(cv.intBits);
        if (n <= 0 || (n & (n - 1)) != 0 || n > 4096) {
            diagError(file, ann.loc, "@Align alignment must be a positive power of 2 (<= 4096)");
            continue;
        }
        alignVal = static_cast<uint32_t>(n);
    }
    return alignVal;
}

void TypeChecker::rejectAlignAnnotation(const std::vector<AstAnnotation>& anns, const std::string& file) {
    for (const auto& ann : anns) {
        if (ann.name == "Align") {
            diagError(file, ann.loc, "@Align is only allowed on 'struct' declarations, storage fields, or top-level variables");
        }
    }
}

void TypeChecker::rejectInteropAnnotations(const std::vector<AstAnnotation>& anns, const std::string& file, bool allowNative, bool allowExternal, bool allowParamModes) {
    for (const auto& ann : anns) {
        if (ann.name == "Native" && !allowNative) {
            diagError(file, ann.loc, "@Native is only allowed on top-level functions and top-level 'val' declarations");
        } else if (ann.name == "External" && !allowExternal) {
            diagError(file, ann.loc, "@External is only allowed on top-level functions");
        } else if ((ann.name == "Pointer" || ann.name == "MutablePointer" || ann.name == "WideString" || ann.name == "CString") && !allowParamModes) {
            diagError(file, ann.loc, "@" + ann.name + " is only allowed on @External function parameters");
        }
    }
}

bool TypeChecker::isExternalCompatibleValueType(TypeId tid, bool allowInlineArray) const {
    if (!m_types.isValid(tid)) {
        return true;
    }
    const TypeInfo& ti = m_types.get(tid);
    switch (ti.kind) {
    case TypeKind::Boolean:
    case TypeKind::I8:
    case TypeKind::I16:
    case TypeKind::I32:
    case TypeKind::I64:
    case TypeKind::U8:
    case TypeKind::U16:
    case TypeKind::U32:
    case TypeKind::U64:
    case TypeKind::NInt:
    case TypeKind::NUInt:
    case TypeKind::F32:
    case TypeKind::F64:
    case TypeKind::Char:
        return true;
    case TypeKind::InlineArray:
        if (!allowInlineArray) {
            return false;
        }
        return isExternalCompatibleValueType(ti.elemType, true);
    case TypeKind::Struct:
        if (ti.fields.empty() || ti.hasRefs || ti.hasConditionalRefs) {
            return false;
        }
        for (const auto& f : ti.fields) {
            if (!isExternalCompatibleValueType(f.type, true)) {
                return false;
            }
        }
        return true;
    default:
        return false;
    }
}

bool TypeChecker::isZeroInitializableType(TypeId tid, const std::string& callerFile, std::string* outReason, std::unordered_set<TypeId>* visiting) const {
    auto fail = [&](const std::string& msg) -> bool {
        if (outReason != nullptr && outReason->empty()) {
            *outReason = msg;
        }
        return false;
    };
    if (!m_types.isValid(tid)) {
        return fail("invalid type");
    }
    const TypeInfo& ti = m_types.get(tid);
    switch (ti.kind) {
    case TypeKind::Boolean:
    case TypeKind::I8:
    case TypeKind::I16:
    case TypeKind::I32:
    case TypeKind::I64:
    case TypeKind::U8:
    case TypeKind::U16:
    case TypeKind::U32:
    case TypeKind::U64:
    case TypeKind::NInt:
    case TypeKind::NUInt:
    case TypeKind::F32:
    case TypeKind::F64:
    case TypeKind::Char:
    case TypeKind::Unit:
    case TypeKind::Nullable:
        return true;
    case TypeKind::InlineArray:
        return isZeroInitializableType(ti.elemType, callerFile, outReason, visiting);
    case TypeKind::Struct: {
        std::unordered_set<TypeId> localVisiting;
        std::unordered_set<TypeId>* guard = (visiting != nullptr) ? visiting : &localVisiting;
        if (!guard->insert(tid).second) {
            return fail("recursive struct '" + m_types.nameOf(tid) + "' is not zero-initializable");
        }
        struct VisitGuardPop {
            std::unordered_set<TypeId>* s;
            TypeId id;
            ~VisitGuardPop() {
                s->erase(id);
            }
        } popGuard{guard, tid};

        auto sit = m_structs.find(tid);
        if (sit == m_structs.end() || sit->second.astDecl == nullptr || sit->second.isNoParentAnonymous) {
            return fail("struct '" + m_types.nameOf(tid) + "' is not zero-initializable");
        }
        const auto& meta = sit->second;
        const auto& st = *meta.astDecl;
        if (!st.initBlocks.empty() || st.hasStrippedInitBlock) {
            return fail("struct '" + m_types.nameOf(tid) + "' has an 'init' block");
        }
        for (const auto& pp : st.primaryParams) {
            if (!pp.hasValVar) {
                return fail("struct '" + m_types.nameOf(tid) + "' has non-field primary constructor parameter '" + pp.name + "'");
            }
            if (pp.defaultValue != nullptr) {
                return fail("struct '" + m_types.nameOf(tid) + "' has a default value on field '" + pp.name + "'");
            }
        }
        for (const auto& bf : st.bodyFields) {
            if (!bf.hasReceiver && (bf.initExpr != nullptr || bf.delegateExpr != nullptr || bf.hasStrippedDefault)) {
                return fail("struct '" + m_types.nameOf(tid) + "' has a default value on field '" + bf.name + "'");
            }
        }

        const std::string& useFile = callerFile.empty() ? m_currentFile : callerFile;
        const FileScope* useFs = fileScopeByPath(useFile);
        std::string useMod = (useFs != nullptr) ? useFs->moduleName : m_moduleName;
        uint32_t useFid = (useFs != nullptr) ? useFs->fileId : 0u;
        std::string ownerMod = meta.ownerModule.empty() ? m_moduleName : meta.ownerModule;
        bool isInsideType = isSameOrNestedTypeAccess(tid);

        // 构造器访问权限校验：若无主构造器（如仅声明了私有机次构造器）或主构造器对调用处不可见，则禁止绕过构造器零值化
        if (meta.primaryCtorFuncId == INVALID_LIR_ID) {
            return fail("struct '" + m_types.nameOf(tid) + "' has no accessible primary constructor");
        }
        auto checkVis = [&](AstVisibility vis, bool pubApi, bool isFieldVis) -> bool {
            if (vis == AstVisibility::Private) {
                if (isFieldVis) {
                    return isInsideType;
                }
                if (m_types.isValid(meta.outerTypeId)) {
                    return isSameOrNestedTypeAccess(meta.outerTypeId);
                }
                return ownerMod == useMod && meta.ownerFileId == useFid;
            }
            if (vis == AstVisibility::Internal) {
                if (ownerMod == useMod) {
                    return true;
                }
                if (pubApi && (m_state.inPublicInline || m_inGenericInstantiation)) {
                    const FileScope* curFs = fileScopeByPath(m_currentFile);
                    std::string curMod = (curFs != nullptr) ? curFs->moduleName : m_moduleName;
                    return curMod == ownerMod;
                }
                return false;
            }
            return true;
        };

        if (!checkVis(meta.visibility, meta.isPublishedApi, false)) {
            return fail("primary constructor of struct '" + m_types.nameOf(tid) + "' is not accessible at call site");
        }
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end() || !pit->second.hasBackingField) {
                continue;
            }
            const auto& pm = pit->second;
            if (!checkVis(pm.visibility, pm.isPublishedApi || meta.isPublishedApi, true)) {
                return fail("stored field '" + pm.name + "' of struct '" + m_types.nameOf(tid) + "' is not visible at call site");
            }
            TypeId ft = meta.logicalFieldType(pm.name, pm.type);
            if (!isZeroInitializableType(ft, useFile, outReason, guard)) {
                return false;
            }
        }
        return true;
    }
    default:
        return fail("type '" + m_types.nameOf(tid) + "' is not zero-initializable");
    }
}

bool TypeChecker::isPureZeroInitExpr(const HirExpr* expr) {
    while (expr != nullptr && expr->kind == HirExpr::Kind::Block && expr->stmts.empty() && expr->tailExpr != nullptr) {
        expr = expr->tailExpr.get();
    }
    if (expr == nullptr) {
        return false;
    }
    switch (expr->kind) {
    case HirExpr::Kind::IntLit:
        return expr->rawIntBits == 0ULL;
    case HirExpr::Kind::FloatLit: {
        if (expr->isFloat32) {
            float fv = static_cast<float>(expr->floatValue);
            uint32_t bits = 0;
            std::memcpy(&bits, &fv, sizeof(bits));
            return bits == 0u;
        }
        uint64_t bits = 0;
        std::memcpy(&bits, &expr->floatValue, sizeof(bits));
        return bits == 0ULL;
    }
    case HirExpr::Kind::BoolLit:
        return !expr->boolValue;
    case HirExpr::Kind::CharLit:
        return expr->charValue == 0u;
    case HirExpr::Kind::NullLit:
    case HirExpr::Kind::UnitLit:
    case HirExpr::Kind::ZeroInit:
        return true;
    default:
        return false;
    }
}

bool TypeChecker::evalConstExpr(const AstExpr& expr, TypeId expectedType, ConstVal& out, const std::string& file) {
    switch (expr.kind) {
    case AstExpr::Kind::IntLit: {
        uint64_t bits = 0;
        std::string err;
        TypeId target = m_types.isInteger(expectedType) ? expectedType : INVALID_TYPE_ID;
        if (target == INVALID_TYPE_ID) {
            if (expr.intSuffix == IntSuffix::Long) {
                target = m_types.longType();
            } else if (expr.intSuffix == IntSuffix::UnsignedLong) {
                target = m_types.ulongType();
            } else if (expr.intSuffix == IntSuffix::Unsigned) {
                target = (expr.intMagnitude <= 4294967295ULL) ? m_types.uintType() : m_types.ulongType();
            } else if (!expr.hasNegSign) {
                target = (expr.intMagnitude <= 2147483647ULL) ? m_types.intType() : m_types.longType();
            } else {
                target = (expr.intMagnitude <= 2147483648ULL) ? m_types.intType() : m_types.longType();
            }
        }
        if (!checkLiteralFitsType(expr, target, bits, err)) {
            return false;
        }
        out.kind = ConstVal::Kind::Int;
        out.type = target;
        out.intBits = bits;
        return true;
    }
    case AstExpr::Kind::FloatLit: {
        if (expr.floatOverflow) {
            return false;
        }
        TypeId target = expr.isFloat32 ? m_types.floatType() : m_types.doubleType();
        if (m_types.isValid(expectedType) && expectedType != target) {
            return false;
        }
        out.kind = ConstVal::Kind::Float;
        out.type = target;
        out.floatVal = expr.floatValue;
        return true;
    }
    case AstExpr::Kind::BoolLit:
        out.kind = ConstVal::Kind::Bool;
        out.type = m_types.booleanType();
        out.boolVal = expr.boolValue;
        return true;
    case AstExpr::Kind::CharLit:
        out.kind = ConstVal::Kind::Char;
        out.type = m_types.charType();
        out.charVal = expr.charValue;
        return true;
    case AstExpr::Kind::StringLit:
        out.kind = ConstVal::Kind::String;
        out.type = m_types.stringType();
        out.strVal = expr.stringValue;
        return true;
    case AstExpr::Kind::Ident: {
        // 1. 若当前处于 object/companion 或带 companion 的类型体内，先查本类型及伴生对象上的 const val
        if (m_types.isValid(m_state.currentStructType)) {
            auto tryEvalTypeConst = [&](TypeId targetTid) -> bool {
                auto tsit = m_structs.find(targetTid);
                if (tsit == m_structs.end()) {
                    return false;
                }
                auto& tmeta = tsit->second;
                auto pit = tmeta.props.find(expr.name);
                if (pit != tmeta.props.end() && pit->second.isConst && ensurePropConstEvaluated(tmeta, pit->second)) {
                    out = pit->second.constVal;
                    if (tmeta.isDep)
                        recordDepConstContract(tmeta.ownerModule, pit->second.constContractKey, out, file, out.embeddedModules);
                    return true;
                }
                if (pit == tmeta.props.end() && tmeta.astDecl != nullptr && (tmeta.astDecl->kind == AstTypeDeclKind::Object || tmeta.astDecl->kind == AstTypeDeclKind::Companion)) {
                    for (const auto& bf : tmeta.astDecl->bodyFields) {
                        if (!bf.isConst || bf.name != expr.name || bf.initExpr == nullptr) {
                            continue;
                        }
                        if (!m_constFieldEvalStack.insert(&bf).second) {
                            break;
                        }
                        TypeId annotT = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, tmeta.sourceFile) : INVALID_TYPE_ID;
                        TypeId savedSt = m_state.currentStructType;
                        m_state.currentStructType = targetTid;
                        ConstVal cv;
                        bool ok = evalConstExpr(*bf.initExpr, annotT, cv, tmeta.sourceFile);
                        m_state.currentStructType = savedSt;
                        m_constFieldEvalStack.erase(&bf);
                        if (ok && (!m_types.isValid(annotT) || cv.type == annotT)) {
                            if (tmeta.isDep) {
                                std::string ckey = "const:" + m_types.get(targetTid).mangleName + "." + bf.name;
                                recordDepConstContract(tmeta.ownerModule, ckey, cv, file, cv.embeddedModules);
                            }
                            out = std::move(cv);
                            return true;
                        }
                        break;
                    }
                }
                return false;
            };
            TypeId walkTid = m_state.currentStructType;
            while (m_types.isValid(walkTid)) {
                auto sit = m_structs.find(walkTid);
                if (sit == m_structs.end()) {
                    break;
                }
                if (tryEvalTypeConst(walkTid)) {
                    return true;
                }
                TypeId compTid = sit->second.companionTypeId;
                TypeId nextWalk = sit->second.outerTypeId;
                if (m_types.isValid(compTid) && tryEvalTypeConst(compTid)) {
                    return true;
                }
                walkTid = nextWalk;
            }
        }
        // 2. 按文件作用域解析可见的顶层 const val（尊重命名空间、import、as 别名与可见性）
        if (GlobalInfo* gb = lookupGlobalInFileMut(expr.name, file)) {
            if (gb->isConst && ensureGlobalConstEvaluated(*gb)) {
                out = gb->constVal;
                if (gb->isDep)
                    recordDepConstContract(gb->ownerModule, gb->constContractKey, out, file, out.embeddedModules);
                return true;
            }
        }
        return false;
    }
    case AstExpr::Kind::MemberAccess: {
        if (expr.object && expr.object->kind == AstExpr::Kind::Ident) {
            if (lookupBoundaryConstant(expr.object->name, expr.name, out)) {
                return true;
            }
        }
        // 解析 Obj.CONST / Foo.CONST（companion）/ Outer.Inner.CONST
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
                TypeId ownerTid = lookupNamedType(prefixPath, file);
                if (ownerTid != INVALID_TYPE_ID) {
                    TypeId targetObjTid = INVALID_TYPE_ID;
                    if (m_types.get(ownerTid).kind == TypeKind::Interface) {
                        const auto& im = m_interfaces[ownerTid];
                        if (m_types.isValid(im.companionTypeId)) {
                            targetObjTid = im.companionTypeId;
                        }
                    } else {
                        auto sit = m_structs.find(ownerTid);
                        if (sit != m_structs.end()) {
                            if (sit->second.isSingleton) {
                                targetObjTid = ownerTid;
                            } else if (m_types.isValid(sit->second.companionTypeId)) {
                                targetObjTid = sit->second.companionTypeId;
                            }
                        }
                    }
                    if (targetObjTid != INVALID_TYPE_ID) {
                        auto& tmeta = m_structs[targetObjTid];
                        const FileScope* useFs = file.empty() ? currentFileScope() : fileScopeByPath(file);
                        auto isFieldVisible = [&](AstVisibility vis) { return canAccessProperty(vis, targetObjTid, tmeta.ownerModule, useFs); };
                        auto pit = tmeta.props.find(expr.name);
                        if (pit != tmeta.props.end() && pit->second.isConst) {
                            if (isFieldVisible(pit->second.visibility) && ensurePropConstEvaluated(tmeta, pit->second)) {
                                out = pit->second.constVal;
                                if (tmeta.isDep)
                                    recordDepConstContract(tmeta.ownerModule, pit->second.constContractKey, out, file, out.embeddedModules);
                                return true;
                            }
                        } else if (tmeta.astDecl != nullptr) {
                            // 支持在 registerTypeMembers 尚未运行到 targetObjTid 前（如 @Align(Obj.ALIGN) 或顶层 const val 引用）按需直接从 AST 求值
                            for (const auto& bf : tmeta.astDecl->bodyFields) {
                                if (!bf.isConst || bf.name != expr.name || (bf.initExpr == nullptr && bf.precomputedConst.kind == AstPrecomputedConst::Kind::None)) {
                                    continue;
                                }
                                if (!isFieldVisible(bf.visibility)) {
                                    break;
                                }
                                if (!m_constFieldEvalStack.insert(&bf).second) {
                                    break;
                                }
                                TypeId annotT = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, tmeta.sourceFile) : INVALID_TYPE_ID;
                                ConstVal cv;
                                bool ok = false;
                                if (bf.precomputedConst.kind != AstPrecomputedConst::Kind::None) {
                                    ok = applyPrecomputedConst(bf.precomputedConst, annotT, cv);
                                } else {
                                    TypeId savedStructType = m_state.currentStructType;
                                    m_state.currentStructType = targetObjTid;
                                    ok = evalConstExpr(*bf.initExpr, annotT, cv, tmeta.sourceFile);
                                    m_state.currentStructType = savedStructType;
                                }
                                m_constFieldEvalStack.erase(&bf);
                                if (ok && (!m_types.isValid(annotT) || cv.type == annotT)) {
                                    if (tmeta.isDep) {
                                        std::string ckey = "const:" + m_types.get(targetObjTid).mangleName + "." + bf.name;
                                        recordDepConstContract(tmeta.ownerModule, ckey, cv, file, cv.embeddedModules);
                                    }
                                    out = std::move(cv);
                                    return true;
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
        return false;
    }
    case AstExpr::Kind::Unary: {
        ConstVal inner;
        if (!evalConstExpr(*expr.operand, expectedType, inner, file)) {
            return false;
        }
        if (expr.unaryOp == UnaryOp::Not && inner.kind == ConstVal::Kind::Bool) {
            out = inner;
            out.boolVal = !inner.boolVal;
            return true;
        }
        if (expr.unaryOp == UnaryOp::Plus && (inner.kind == ConstVal::Kind::Int || inner.kind == ConstVal::Kind::Float)) {
            if (inner.kind == ConstVal::Kind::Int && m_types.isUnsignedInt(inner.type)) {
                return false;
            }
            out = inner;
            return true;
        }
        if (expr.unaryOp == UnaryOp::Minus) {
            if (inner.kind == ConstVal::Kind::Float) {
                out = inner;
                out.floatVal = -inner.floatVal;
                return true;
            }
            if (inner.kind == ConstVal::Kind::Int && m_types.isSignedInt(inner.type)) {
                out = inner;
                uint32_t w = m_types.intBitWidth(inner.type);
                uint64_t mask = (w == 64u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
                out.intBits = (0ULL - inner.intBits) & mask;
                return true;
            }
        }
        return false;
    }
    case AstExpr::Kind::Binary: {
        ConstVal lv;
        ConstVal rv;
        if (!evalConstExpr(*expr.lhs, expectedType, lv, file) || !evalConstExpr(*expr.rhs, lv.type, rv, file)) {
            return false;
        }
        out.embeddedModules = std::move(lv.embeddedModules);
        for (auto& origin : rv.embeddedModules)
            if (std::ranges::find(out.embeddedModules, origin) == out.embeddedModules.end())
                out.embeddedModules.push_back(std::move(origin));
        if (lv.kind == ConstVal::Kind::String && rv.kind == ConstVal::Kind::String && expr.binaryOp == BinaryOp::Add) {
            out.kind = ConstVal::Kind::String;
            out.type = m_types.stringType();
            out.strVal = lv.strVal + rv.strVal;
            return true;
        }
        if (lv.kind == ConstVal::Kind::Int && rv.kind == ConstVal::Kind::Int && lv.type == rv.type) {
            uint32_t w = m_types.intBitWidth(lv.type);
            uint64_t mask = (w == 64u) ? UINT64_MAX : ((1ULL << w) - 1ULL);
            out.kind = ConstVal::Kind::Int;
            out.type = lv.type;
            if (expr.binaryOp == BinaryOp::Add) {
                out.intBits = (lv.intBits + rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Sub) {
                out.intBits = (lv.intBits - rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Mul) {
                out.intBits = (lv.intBits * rv.intBits) & mask;
                return true;
            }
            if (expr.binaryOp == BinaryOp::Div || expr.binaryOp == BinaryOp::Rem) {
                if ((rv.intBits & mask) == 0) {
                    return false;
                }
                if (m_types.isSignedInt(lv.type)) {
                    auto signExt = [&](uint64_t raw) -> int64_t {
                        if (w == 8u) {
                            return static_cast<int8_t>(raw);
                        }
                        if (w == 16u) {
                            return static_cast<int16_t>(raw);
                        }
                        if (w == 32u) {
                            return static_cast<int32_t>(raw);
                        }
                        return static_cast<int64_t>(raw);
                    };
                    int64_t a = signExt(lv.intBits);
                    int64_t b = signExt(rv.intBits);
                    int64_t minV = (w == 8u) ? -128LL : ((w == 16u) ? -32768LL : ((w == 32u) ? INT32_MIN : INT64_MIN));
                    if (a == minV && b == -1) {
                        out.intBits = (expr.binaryOp == BinaryOp::Div) ? (static_cast<uint64_t>(minV) & mask) : 0ULL;
                    } else {
                        int64_t r = (expr.binaryOp == BinaryOp::Div) ? (a / b) : (a % b);
                        out.intBits = static_cast<uint64_t>(r) & mask;
                    }
                } else {
                    uint64_t a = lv.intBits & mask;
                    uint64_t b = rv.intBits & mask;
                    out.intBits = ((expr.binaryOp == BinaryOp::Div) ? (a / b) : (a % b)) & mask;
                }
                return true;
            }
        }
        return false;
    }
    default:
        return false;
    }
}

TypeId TypeChecker::lookupNamedType(const std::string& name, const std::string& file) const {
    for (size_t idx = m_state.localTypeScopes.size(); idx > 0; --idx) {
        auto it = m_state.localTypeScopes[idx - 1].find(name);
        if (it != m_state.localTypeScopes[idx - 1].end()) {
            return it->second;
        }
    }
    TypeId cur = m_state.currentStructType;
    while (m_types.isValid(cur)) {
        auto sit = m_structs.find(cur);
        if (sit != m_structs.end()) {
            auto nit = sit->second.nestedTypes.find(name);
            if (nit != sit->second.nestedTypes.end()) {
                return nit->second;
            }
            cur = sit->second.outerTypeId;
        } else {
            auto iit = m_interfaces.find(cur);
            if (iit != m_interfaces.end()) {
                auto nit = iit->second.nestedTypes.find(name);
                if (nit != iit->second.nestedTypes.end()) {
                    return nit->second;
                }
            }
            break;
        }
    }
    auto it = m_typeByName.find(name);
    if (it != m_typeByName.end()) {
        return it->second;
    }
    const FileScope* curFs = file.empty() ? currentFileScope() : fileScopeByPath(file);
    if (curFs == nullptr) {
        curFs = currentFileScope();
    }
    {
        TypeId bestTid = INVALID_TYPE_ID;
        int bestPrio = 0;
        auto scanShortKey = [&](const std::string& key) {
            auto sitList = m_typesByShortName.find(key);
            if (sitList == m_typesByShortName.end()) {
                return;
            }
            for (TypeId cand : sitList->second) {
                const TypeInfo& ti = m_types.get(cand);
                std::string ownerMod;
                std::string ownerNs;
                uint32_t ownerFid = 0;
                AstVisibility vis = AstVisibility::Public;
                auto sm = m_structs.find(cand);
                if (auto a = m_annotationClasses.find(cand); a != m_annotationClasses.end()) {
                    auto* scope = fileScopeByPath(a->second.sourceFile);
                    if (!scope)
                        continue;
                    ownerMod = scope->moduleName;
                    ownerNs = scope->namespaceName;
                    ownerFid = scope->fileId;
                    vis = a->second.astDecl->visibility;
                } else if (sm != m_structs.end()) {
                    ownerMod = sm->second.ownerModule;
                    ownerNs = sm->second.ownerNamespace;
                    ownerFid = sm->second.ownerFileId;
                    vis = sm->second.visibility;
                } else {
                    auto im = m_interfaces.find(cand);
                    if (im != m_interfaces.end()) {
                        ownerMod = im->second.ownerModule;
                        ownerNs = im->second.ownerNamespace;
                        ownerFid = im->second.ownerFileId;
                        vis = im->second.visibility;
                    }
                }
                int prio = key.find('.') == std::string::npos ? matchSymbolInFileScope(curFs, ti.name, ownerMod, ownerNs, ownerFid, vis, name)
                                                              : matchTypePath(curFs, key, sm != m_structs.end() ? sm->second.sourceFile : m_interfaces.at(cand).sourceFile, name);
                if (prio > bestPrio) {
                    bestPrio = prio;
                    bestTid = cand;
                }
            }
        };
        scanShortKey(name);
        if (curFs != nullptr) {
            auto root = name.substr(0, name.find('.'));
            auto exIt = curFs->exactImports.find(root);
            if (exIt != curFs->exactImports.end() && exIt->second.second != root) {
                scanShortKey(exIt->second.second + name.substr(root.size()));
            }
        }
        if (m_types.isValid(bestTid)) {
            return bestTid;
        }
    }
    size_t dotPos = name.rfind('.');
    if (dotPos != std::string::npos) {
        std::string outerName = name.substr(0, dotPos);
        std::string innerName = name.substr(dotPos + 1);
        TypeId outerTid = lookupNamedType(outerName, file);
        if (m_types.isValid(outerTid)) {
            if (m_types.get(outerTid).kind == TypeKind::Interface) {
                auto iit = m_interfaces.find(outerTid);
                if (iit != m_interfaces.end()) {
                    auto nit = iit->second.nestedTypes.find(innerName);
                    if (nit != iit->second.nestedTypes.end()) {
                        return nit->second;
                    }
                }
            } else {
                auto sit = m_structs.find(outerTid);
                if (sit != m_structs.end()) {
                    auto nit = sit->second.nestedTypes.find(innerName);
                    if (nit != sit->second.nestedTypes.end()) {
                        return nit->second;
                    }
                }
            }
        }
    }
    const TypeAliasInfo* tai = lookupTypeAliasInfo(name, file);
    if (tai != nullptr && tai->resolved) {
        return tai->resolvedType;
    }
    return INVALID_TYPE_ID;
}

TypeId TypeChecker::resolveTypeAlias(const std::string& name, const SourceLoc& useLoc, const std::string& file) {
    TypeAliasInfo* tai = lookupTypeAliasInfo(name, file);
    if (tai == nullptr || tai->decl == nullptr) {
        return INVALID_TYPE_ID;
    }
    auto& info = *tai;
    checkPrivateDepLeak(info.ownerModule, info.decl->name, useLoc, file);
    if (info.resolved) {
        return info.resolvedType;
    }
    if (info.resolving) {
        diagError(file, useLoc, "cyclic typealias involving '" + name + "'");
        return m_types.invalidType();
    }
    info.resolving = true;
    TypeId target = resolveTypeName(info.decl->targetType, info.sourceFile);
    info.resolving = false;
    info.resolved = true;
    info.resolvedType = target;
    if (m_types.isValid(target)) {
        isTypeVisibleAndDegradeAnon(info.resolvedType, info.decl->visibility, info.decl->loc, info.sourceFile);
    }
    return info.resolvedType;
}

void TypeChecker::validateOperatorFunc(const FuncSig& sig, const std::string& file) {
    if (!sig.isOperator) {
        return;
    }
    bool hasRecv = (sig.isStructMethod || sig.isClassMethod || sig.isExtension);
    size_t recvCount = sig.isMemberExtension ? 2u : (hasRecv ? 1u : 0u);
    size_t userParams = (sig.paramTypes.size() >= recvCount) ? (sig.paramTypes.size() - recvCount) : 0u;
    // 成员扩展及泛型实例的内部名带有编码，按原始声明核验协议
    const std::string shortName = sig.astDecl ? sig.astDecl->name : sig.name.substr(sig.name.rfind('.') + 1);

    if (!hasRecv) {
        diagError(file, sig.loc, "'operator fun " + shortName + "' must be a member or extension function");
        return;
    }

    bool isComp = false;
    if (shortName.rfind("component", 0) == 0 && shortName.size() > 9) {
        isComp = true;
        for (size_t i = 9; i < shortName.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(shortName[i]))) {
                isComp = false;
                break;
            }
        }
        if (isComp && shortName[9] == '0') {
            isComp = false;
        }
    }

    if (shortName == "plus" || shortName == "minus" || shortName == "times" || shortName == "div" || shortName == "rem") {
        if (userParams != 1) {
            diagError(file, sig.loc, "'operator fun " + shortName + "' must have exactly 1 parameter");
        }
    } else if (shortName == "unaryPlus" || shortName == "unaryMinus" || shortName == "not") {
        if (userParams != 0) {
            diagError(file, sig.loc, "'operator fun " + shortName + "' must have 0 parameters");
        }
    } else if (shortName == "inc" || shortName == "dec") {
        if (userParams != 0) {
            diagError(file, sig.loc, "'operator fun " + shortName + "' must have 0 parameters");
        }
    } else if (shortName == "compareTo") {
        if (userParams != 1) {
            diagError(file, sig.loc, "'operator fun compareTo' must have exactly 1 parameter");
        }
        if (sig.returnTypeKnown && m_types.isValid(sig.returnType) && sig.returnType != m_types.intType()) {
            diagError(file, sig.loc, "'operator fun compareTo' must return 'Int'");
        }
    } else if (shortName == "equals") {
        if (userParams != 1) {
            diagError(file, sig.loc, "'operator fun equals' must have exactly 1 parameter");
        }
    } else if (shortName == "get") {
        if (userParams < 1) {
            diagError(file, sig.loc, "'operator fun get' must have at least 1 parameter");
        }
    } else if (shortName == "set") {
        if (userParams < 2) {
            diagError(file, sig.loc, "'operator fun set' must have at least 2 parameters");
        }
        if (sig.returnTypeKnown && m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType()) {
            diagError(file, sig.loc, "'operator fun set' must return 'Unit'");
        }
    } else if (shortName == "contains") {
        if (userParams != 1) {
            diagError(file, sig.loc, "'operator fun contains' must have exactly 1 parameter");
        }
        if (sig.returnTypeKnown && m_types.isValid(sig.returnType) && sig.returnType != m_types.booleanType()) {
            diagError(file, sig.loc, "'operator fun contains' must return 'Boolean'");
        }
    } else if (shortName == "iterator" || shortName == "next" || isComp || shortName == "getValue") {
        if (userParams != 0) {
            diagError(file, sig.loc, "'operator fun " + shortName + "' must have 0 parameters");
        }
    } else if (shortName == "hasNext") {
        if (userParams != 0) {
            diagError(file, sig.loc, "'operator fun hasNext' must have 0 parameters");
        }
        if (sig.returnTypeKnown && m_types.isValid(sig.returnType) && sig.returnType != m_types.booleanType()) {
            diagError(file, sig.loc, "'operator fun hasNext' must return 'Boolean'");
        }
    } else if (shortName == "setValue") {
        if (userParams != 1) {
            diagError(file, sig.loc, "'operator fun setValue' must have exactly 1 parameter");
        }
    } else if (shortName == "invoke") {
        // 任意参数个数均合法
    } else {
        diagError(file, sig.loc, "function '" + shortName + "' is not a supported operator name");
    }
}

void TypeChecker::validateInfixFunc(const FuncSig& sig, const std::string& file) {
    if (!sig.isInfix) {
        return;
    }
    bool hasRecv = (sig.isStructMethod || sig.isClassMethod || sig.isExtension);
    size_t recvCount = sig.isMemberExtension ? 2u : (hasRecv ? 1u : 0u);
    size_t userParams = (sig.paramTypes.size() >= recvCount) ? (sig.paramTypes.size() - recvCount) : 0u;
    if (!hasRecv) {
        diagError(file, sig.loc, "'infix' modifier is only allowed on member or extension functions");
        return;
    }
    if (userParams != 1) {
        diagError(file, sig.loc, "'infix' function must have exactly 1 parameter");
        return;
    }
    if (sig.paramDefaults.size() > recvCount && sig.paramDefaults[recvCount] != nullptr) {
        diagError(file, sig.loc, "'infix' function parameter cannot have a default value");
    }
}

std::vector<HirAnnotation> TypeChecker::checkAnnotations(const std::vector<AstAnnotation>& anns, const std::string& file, std::vector<TypeId>* outDslMarkers) {
    std::vector<HirAnnotation> result;
    auto isBuiltinAttr = [](const std::string& name) {
        return name == "Native" || name == "External" || name == "Pointer" || name == "MutablePointer" || name == "WideString" || name == "CString" || name == "Align" || name == "DslMarker" || name == "PublishedApi";
    };
    for (const auto& ann : anns) {
        if (isBuiltinAttr(ann.name)) {
            continue;
        }
        auto ait = m_annotationClasses.find(lookupNamedType(ann.name, file));
        if (ait == m_annotationClasses.end()) {
            diagError(file, ann.loc, "unknown annotation '@" + ann.name + "'");
            continue;
        }
        const auto& am = ait->second;
        if (am.isDslMarker && outDslMarkers != nullptr) {
            bool seen = false;
            for (TypeId existing : *outDslMarkers) {
                if (existing == am.typeId) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                outDslMarkers->push_back(am.typeId);
            }
        }
        HirAnnotation ha;
        ha.loc = ann.loc;
        ha.annotationType = am.typeId;
        ha.name = am.name;
        if (auto* scope = fileScopeByPath(am.sourceFile)) {
            ha.moduleName = scope->moduleName;
            ha.namespaceName = scope->namespaceName;
        }

        size_t pCount = am.paramTypes.size();
        std::vector<bool> provided(pCount, false);
        std::vector<const AstExpr*> orderedExprs(pCount, nullptr);
        bool sawNamed = false;
        for (size_t ai = 0; ai < ann.args.size(); ++ai) {
            const auto& ca = ann.args[ai];
            size_t pi = pCount;
            if (ca.name.empty()) {
                if (sawNamed) {
                    diagError(file, ca.loc, "positional argument must appear before named arguments in '@" + ann.name + "'");
                    continue;
                }
                if (ai < pCount) {
                    pi = ai;
                } else {
                    diagError(file, ca.loc, "too many arguments for annotation '@" + ann.name + "'");
                    continue;
                }
            } else {
                sawNamed = true;
                for (size_t j = 0; j < pCount; ++j) {
                    if (am.paramNames[j] == ca.name) {
                        pi = j;
                        break;
                    }
                }
                if (pi >= pCount) {
                    diagError(file, ca.loc, "unknown parameter '" + ca.name + "' on annotation '@" + ann.name + "'");
                    continue;
                }
            }
            if (provided[pi]) {
                diagError(file, ca.loc, "duplicate argument for parameter '" + am.paramNames[pi] + "' on annotation '@" + ann.name + "'");
                continue;
            }
            provided[pi] = true;
            orderedExprs[pi] = ca.value.get();
        }
        for (size_t pi = 0; pi < pCount; ++pi) {
            const AstExpr* valAst = provided[pi] ? orderedExprs[pi] : am.paramDefaults[pi];
            if (valAst == nullptr) {
                diagError(file, ann.loc, "missing required argument '" + am.paramNames[pi] + "' for annotation '@" + ann.name + "'");
                continue;
            }
            TypeId pt = am.paramTypes[pi];
            HirAnnotationArg arg;
            arg.name = am.paramNames[pi];
            arg.type = pt;
            if (m_types.isValid(pt) && m_types.get(pt).kind == TypeKind::Enum) {
                std::string varName;
                if (valAst->kind == AstExpr::Kind::Ident) {
                    varName = valAst->name;
                } else if (valAst->kind == AstExpr::Kind::MemberAccess && valAst->object && valAst->object->kind == AstExpr::Kind::Ident && valAst->object->name == m_types.nameOf(pt)) {
                    varName = valAst->name;
                }
                auto sit = m_structs.find(pt);
                if (sit != m_structs.end()) {
                    auto vit = sit->second.enumVariantByName.find(varName);
                    if (vit != sit->second.enumVariantByName.end() && !sit->second.enumVariants[vit->second].hasPayload) {
                        arg.enumOrdinal = static_cast<int32_t>(vit->second);
                    } else {
                        diagError(file, valAst->loc, "annotation argument for '" + am.paramNames[pi] + "' must be a constant of enum '" + m_types.nameOf(pt) + "'");
                    }
                }
            } else {
                ConstVal cv;
                if (!evalConstExpr(*valAst, pt, cv, file)) {
                    diagError(file, valAst->loc, "annotation argument for '" + am.paramNames[pi] + "' must be a compile-time constant");
                } else {
                    if (m_types.isValid(pt) && m_types.isValid(cv.type) && cv.type != pt) {
                        diagError(file, valAst->loc, "annotation argument type mismatch for '" + am.paramNames[pi] + "': expected '" + m_types.nameOf(pt) + "', got '" + m_types.nameOf(cv.type) + "'");
                    }
                    arg.intBits = cv.intBits;
                    arg.floatVal = cv.floatVal;
                    arg.boolVal = cv.boolVal;
                    arg.charVal = cv.charVal;
                    arg.strVal = cv.strVal;
                }
            }
            ha.args.push_back(std::move(arg));
        }
        result.push_back(std::move(ha));
    }
    return result;
}

std::vector<TypeId> TypeChecker::collectDslMarkersForType(TypeId tid) const {
    std::vector<TypeId> markers;
    auto addUnique = [&](TypeId m) {
        for (TypeId existing : markers) {
            if (existing == m) {
                return;
            }
        }
        markers.push_back(m);
    };
    if (!m_types.isValid(tid)) {
        return markers;
    }
    TypeId base = m_types.unwrapNullable(tid);
    const TypeInfo& ti = m_types.get(base);
    if (ti.kind == TypeKind::Interface) {
        auto iit = m_interfaces.find(base);
        if (iit != m_interfaces.end()) {
            for (TypeId m : iit->second.dslMarkers) {
                addUnique(m);
            }
            for (TypeId sup : iit->second.allSupers) {
                auto sit = m_interfaces.find(sup);
                if (sit != m_interfaces.end()) {
                    for (TypeId m : sit->second.dslMarkers) {
                        addUnique(m);
                    }
                }
            }
        }
    } else if (ti.kind == TypeKind::Class || ti.kind == TypeKind::Struct || ti.kind == TypeKind::Enum) {
        auto sit = m_structs.find(base);
        if (sit != m_structs.end()) {
            for (TypeId m : sit->second.dslMarkers) {
                addUnique(m);
            }
        }
        for (TypeId iid : ti.implementedInterfaces) {
            auto iit = m_interfaces.find(iid);
            if (iit != m_interfaces.end()) {
                for (TypeId m : iit->second.dslMarkers) {
                    addUnique(m);
                }
            }
        }
    }
    return markers;
}

bool TypeChecker::isReceiverBlockedByDslMarker(size_t targetThisIdx) const {
    if (targetThisIdx >= m_state.enclosingThisStack.size()) {
        return false;
    }
    const auto& outerMarkers = m_state.enclosingThisStack[targetThisIdx].dslMarkers;
    if (outerMarkers.empty()) {
        return false;
    }
    for (size_t j = targetThisIdx + 1; j < m_state.enclosingThisStack.size(); ++j) {
        const auto& innerMarkers = m_state.enclosingThisStack[j].dslMarkers;
        for (TypeId om : outerMarkers) {
            for (TypeId im : innerMarkers) {
                if (om == im) {
                    return true;
                }
            }
        }
    }
    return false;
}

TypeChecker::OperatorMatch TypeChecker::lookupOperatorMethod(TypeId recvType, const std::string& opName, const std::vector<TypeId>& argTypes, bool allowMutating) {
    OperatorMatch res;
    if (!m_types.isValid(recvType)) {
        return res;
    }
    TypeKind k = m_types.get(recvType).kind;
    if (k == TypeKind::Struct || k == TypeKind::Class || k == TypeKind::Enum) {
        auto sit = m_structs.find(recvType);
        if (sit != m_structs.end()) {
            auto oit = sit->second.methodOverloads.find(opName);
            if (oit != sit->second.methodOverloads.end()) {
                for (uint32_t mid : oit->second) {
                    const auto& sig = m_funcSigs[mid];
                    if (!sit->second.isOperatorMethod(mid, sig)) {
                        continue;
                    }
                    if (sig.isMutating && !allowMutating) {
                        continue;
                    }
                    std::vector<TypeId> effParams = sig.paramTypes;
                    if (auto lpit = sit->second.logicalMethodParamTypes.find(mid); lpit != sit->second.logicalMethodParamTypes.end()) {
                        effParams = lpit->second;
                    }
                    if (effParams.size() != 1u + argTypes.size()) {
                        continue;
                    }
                    bool ok = true;
                    for (size_t ai = 0; ai < argTypes.size(); ++ai) {
                        if (m_types.isValid(argTypes[ai]) && !m_types.isSubtype(argTypes[ai], effParams[1u + ai])) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        if (!m_funcChecked[mid] && sig.astDecl != nullptr) {
                            checkFunction(mid, *m_hirMod);
                        }
                        const auto& csig = m_funcSigs[mid];
                        TypeId effRet = csig.returnType;
                        if (auto lrit = sit->second.logicalMethodRetTypes.find(mid); lrit != sit->second.logicalMethodRetTypes.end() && m_types.isValid(lrit->second)) {
                            effRet = lrit->second;
                        }
                        res.found = true;
                        res.isVirtual = false;
                        res.funcId = mid;
                        res.returnType = effRet;
                        res.isMutating = csig.isMutating;
                        res.paramTypes = std::move(effParams);
                        res.paramNames = csig.paramNames;
                        res.paramDefaults = csig.paramDefaults;
                        return res;
                    }
                }
            }
        }
    } else if (k == TypeKind::Interface) {
        std::vector<const InterfaceSlotSpec*> cands;
        collectInterfaceMethods(recvType, opName, cands);
        const FileScope* caller = currentFileScope();
        for (const auto* sl : cands) {
            if (!sl->isOperator || sl->paramTypes.size() != argTypes.size()) {
                continue;
            }
            if (!canAccessContract(sl->access, caller, m_state.inPublicInline)) {
                continue;
            }
            bool ok = true;
            for (size_t ai = 0; ai < argTypes.size(); ++ai) {
                if (m_types.isValid(argTypes[ai]) && !m_types.isSubtype(argTypes[ai], sl->paramTypes[ai])) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                const auto* ms = slotMethod(*sl);
                res.found = true;
                res.isVirtual = true;
                res.ifaceHash = m_types.get(sl->declaringInterface).typeHash;
                res.slotIdx = sl->declarationSlot;
                res.returnType = sl->returnType;
                res.paramTypes = sl->paramTypes;
                if (ms) {
                    res.paramNames = ms->paramNames;
                    res.paramDefaults = ms->paramDefaults;
                }
                return res;
            }
        }
    }
    // 查找顶层扩展 operator fun（按当前文件命名空间 / import 过滤并择优）
    auto extIt = m_extFuncs.find(opName);
    if (extIt != m_extFuncs.end()) {
        uint32_t bestMid = INVALID_LIR_ID;
        int bestPrio = 0;
        for (uint32_t mid : extIt->second) {
            const auto& sig = m_funcSigs[mid];
            if (!sig.isOperator || (sig.isMutating && !allowMutating)) {
                continue;
            }
            std::string shortName = (sig.astDecl != nullptr) ? sig.astDecl->name : opName;
            int prio = matchSymbolInCurrentFile(shortName, sig.ownerModule, sig.ownerNamespace, sig.ownerFileId, sig.visibility, opName);
            if (prio <= 0) {
                continue;
            }
            if (sig.paramTypes.size() != 1u + argTypes.size()) {
                continue;
            }
            if (!m_types.isSubtype(recvType, sig.receiverType)) {
                continue;
            }
            bool ok = true;
            for (size_t ai = 0; ai < argTypes.size(); ++ai) {
                if (m_types.isValid(argTypes[ai]) && !m_types.isSubtype(argTypes[ai], sig.paramTypes[1u + ai])) {
                    ok = false;
                    break;
                }
            }
            if (ok && prio > bestPrio) {
                bestPrio = prio;
                bestMid = mid;
            }
        }
        if (bestMid != INVALID_LIR_ID) {
            const auto& sig = m_funcSigs[bestMid];
            checkPrivateDepLeak(sig.ownerModule, opName, sig.loc, m_currentFile);
            if (!m_funcChecked[bestMid] && sig.astDecl != nullptr) {
                checkFunction(bestMid, *m_hirMod);
            }
            const auto& csig = m_funcSigs[bestMid];
            res.found = true;
            res.isVirtual = false;
            res.funcId = bestMid;
            res.returnType = csig.returnType;
            res.isMutating = csig.isMutating;
            res.paramTypes = csig.paramTypes;
            res.paramNames = csig.paramNames;
            res.paramDefaults = csig.paramDefaults;
            return res;
        }
    }
    return res;
}

TypeChecker::OperatorMatch TypeChecker::lookupInfixMethod(TypeId recvType, const std::string& infixName, TypeId rhsType) {
    OperatorMatch res;
    if (!m_types.isValid(recvType)) {
        return res;
    }
    TypeKind k = m_types.get(recvType).kind;
    if (k == TypeKind::Struct || k == TypeKind::Class || k == TypeKind::Enum) {
        auto sit = m_structs.find(recvType);
        if (sit != m_structs.end()) {
            auto oit = sit->second.methodOverloads.find(infixName);
            if (oit != sit->second.methodOverloads.end()) {
                for (uint32_t mid : oit->second) {
                    const auto& sig = m_funcSigs[mid];
                    if (!sig.isInfix || sig.paramTypes.size() != 2u) {
                        continue;
                    }
                    std::vector<TypeId> effParams = sig.paramTypes;
                    if (auto lpit = sit->second.logicalMethodParamTypes.find(mid); lpit != sit->second.logicalMethodParamTypes.end() && lpit->second.size() == 2u) {
                        effParams = lpit->second;
                    }
                    if (m_types.isValid(rhsType) && !m_types.isSubtype(rhsType, effParams[1])) {
                        continue;
                    }
                    if (!m_funcChecked[mid] && sig.astDecl != nullptr) {
                        checkFunction(mid, *m_hirMod);
                    }
                    const auto& csig = m_funcSigs[mid];
                    TypeId effRet = csig.returnType;
                    if (auto lrit = sit->second.logicalMethodRetTypes.find(mid); lrit != sit->second.logicalMethodRetTypes.end() && m_types.isValid(lrit->second)) {
                        effRet = lrit->second;
                    }
                    res.found = true;
                    res.isVirtual = false;
                    res.funcId = mid;
                    res.returnType = effRet;
                    res.isMutating = csig.isMutating;
                    res.paramTypes = std::move(effParams);
                    res.paramNames = csig.paramNames;
                    res.paramDefaults = csig.paramDefaults;
                    return res;
                }
            }
        }
    } else if (k == TypeKind::Interface) {
        std::vector<const InterfaceSlotSpec*> cands;
        collectInterfaceMethods(recvType, infixName, cands);
        const FileScope* caller = currentFileScope();
        for (const auto* sl : cands) {
            const auto* ms = slotMethod(*sl);
            if (!ms || !ms->isInfix || sl->paramTypes.size() != 1u) {
                continue;
            }
            if (!canAccessContract(sl->access, caller, m_state.inPublicInline)) {
                continue;
            }
            if (m_types.isValid(rhsType) && !m_types.isSubtype(rhsType, sl->paramTypes[0])) {
                continue;
            }
            res.found = true;
            res.isVirtual = true;
            res.ifaceHash = m_types.get(sl->declaringInterface).typeHash;
            res.slotIdx = sl->declarationSlot;
            res.returnType = sl->returnType;
            res.paramTypes = sl->paramTypes;
            res.paramNames = ms->paramNames;
            res.paramDefaults = ms->paramDefaults;
            return res;
        }
    }
    // 查找外围接收者的成员扩展 infix fun（由内向外）
    for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
        size_t ti = idx - 1;
        const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti];
        if (!m_types.isValid(tctx.structType) || m_types.isNullable(tctx.structType)) {
            continue;
        }
        auto sit = m_structs.find(tctx.structType);
        if (sit == m_structs.end()) {
            continue;
        }
        auto fit = sit->second.memberExtFuncs.find(infixName);
        if (fit == sit->second.memberExtFuncs.end()) {
            continue;
        }
        for (uint32_t mid : fit->second) {
            const auto& sig = m_funcSigs[mid];
            if (!sig.isInfix || sig.paramTypes.size() != 3u) {
                continue;
            }
            if (!m_types.isSubtype(recvType, sig.receiverType)) {
                continue;
            }
            if (m_types.isValid(rhsType) && !m_types.isSubtype(rhsType, sig.paramTypes[2])) {
                continue;
            }
            if (!m_funcChecked[mid] && sig.astDecl != nullptr) {
                checkFunction(mid, *m_hirMod);
            }
            const auto& csig = m_funcSigs[mid];
            res.found = true;
            res.isVirtual = false;
            res.isMemberExt = true;
            res.dispatchThisIdx = ti;
            res.funcId = mid;
            res.returnType = csig.returnType;
            res.isMutating = csig.isMutating;
            res.paramTypes = csig.paramTypes;
            res.paramNames = csig.paramNames;
            res.paramDefaults = csig.paramDefaults;
            return res;
        }
    }
    // 查找顶层扩展 infix fun（按当前文件命名空间 / import 过滤并择优）
    {
        const FileScope* curFs = currentFileScope();
        std::string lookupName = infixName;
        if (curFs != nullptr) {
            auto exIt = curFs->exactImports.find(infixName);
            if (exIt != curFs->exactImports.end()) {
                lookupName = exIt->second.second;
            }
        }
        uint32_t bestMid = INVALID_LIR_ID;
        int bestPrio = 0;
        auto scanKey = [&](const std::string& key) {
            auto extIt = m_extFuncs.find(key);
            if (extIt == m_extFuncs.end()) {
                return;
            }
            for (uint32_t mid : extIt->second) {
                const auto& sig = m_funcSigs[mid];
                if (!sig.isInfix || sig.paramTypes.size() != 2u) {
                    continue;
                }
                std::string shortName = (sig.astDecl != nullptr) ? sig.astDecl->name : key;
                int prio = matchSymbolInCurrentFile(shortName, sig.ownerModule, sig.ownerNamespace, sig.ownerFileId, sig.visibility, infixName);
                if (prio <= 0) {
                    continue;
                }
                if (!m_types.isSubtype(recvType, sig.receiverType)) {
                    continue;
                }
                if (m_types.isValid(rhsType) && !m_types.isSubtype(rhsType, sig.paramTypes[1])) {
                    continue;
                }
                if (prio > bestPrio) {
                    bestPrio = prio;
                    bestMid = mid;
                }
            }
        };
        scanKey(lookupName);
        if (lookupName != infixName) {
            scanKey(infixName);
        }
        if (bestMid != INVALID_LIR_ID) {
            const auto& sig = m_funcSigs[bestMid];
            checkPrivateDepLeak(sig.ownerModule, infixName, sig.loc, m_currentFile);
            if (!m_funcChecked[bestMid] && sig.astDecl != nullptr) {
                checkFunction(bestMid, *m_hirMod);
            }
            const auto& csig = m_funcSigs[bestMid];
            res.found = true;
            res.isVirtual = false;
            res.funcId = bestMid;
            res.returnType = csig.returnType;
            res.isMutating = csig.isMutating;
            res.paramTypes = csig.paramTypes;
            res.paramNames = csig.paramNames;
            res.paramDefaults = csig.paramDefaults;
            return res;
        }
    }
    return res;
}

TypeId TypeChecker::resolveTypeName(const AstTypeName& tn, const std::string& file) {
    auto result = resolveTypeImpl(tn, file);
    if (m_types.isValid(result) && (m_collectTemplate || (!m_proof && m_typeParamStack.empty())))
        m_typeFacts[&tn] = logicalSignature(result);
    return result;
}

TypeId TypeChecker::resolveTypeImpl(const AstTypeName& tn, const std::string& file) {
    auto wrapNullableIfNeeded = [&](TypeId base) -> TypeId {
        if (!tn.isNullable || !m_types.isValid(base)) {
            return base;
        }
        if (m_types.isNullable(base)) {
            return base;
        }
        if (base == m_types.nothingType()) {
            return m_types.nullableNothingType();
        }
        return m_types.internNullable(base);
    };

    if (!tn.precomputedLogicalSig.empty()) {
        TypeId preTid = resolveLogicalTypeSignature(tn.precomputedLogicalSig, file);
        if (m_types.isValid(preTid)) {
            return wrapNullableIfNeeded(preTid);
        }
    }

    if (tn.isReceiverFuncType) {
        TypeId recvType = tn.receiverType ? resolveTypeName(*tn.receiverType, file) : m_types.invalidType();
        if (!m_types.isValid(recvType)) {
            return m_types.invalidType();
        }
        std::vector<TypeId> pTypes;
        pTypes.reserve(1u + tn.funcParamTypes.size());
        pTypes.push_back(recvType);
        for (const auto& ptn : tn.funcParamTypes) {
            TypeId pt = resolveTypeName(ptn, file);
            if (!m_types.isValid(pt)) {
                return m_types.invalidType();
            }
            pTypes.push_back(pt);
        }
        TypeId retType = tn.funcReturnType ? resolveTypeName(*tn.funcReturnType, file) : m_types.unitType();
        if (!m_types.isValid(retType)) {
            return m_types.invalidType();
        }
        return wrapNullableIfNeeded(m_types.internFunction(pTypes, retType, true, tn.isSuspend));
    }

    if (tn.isFuncType) {
        std::vector<TypeId> pTypes;
        pTypes.reserve(tn.funcParamTypes.size());
        for (const auto& ptn : tn.funcParamTypes) {
            TypeId pt = resolveTypeName(ptn, file);
            if (!m_types.isValid(pt)) {
                return m_types.invalidType();
            }
            pTypes.push_back(pt);
        }
        TypeId retType = tn.funcReturnType ? resolveTypeName(*tn.funcReturnType, file) : m_types.unitType();
        if (!m_types.isValid(retType)) {
            return m_types.invalidType();
        }
        return wrapNullableIfNeeded(m_types.internFunction(pTypes, retType, false, tn.isSuspend));
    }

    if (tn.name == "InlineArray") {
        if (tn.typeArgs.size() != 1 || !tn.arrayLenExpr) {
            diagError(file, tn.loc, "InlineArray expects 1 element type and 1 integer length: InlineArray<T, N>");
            return m_types.invalidType();
        }
        TypeId elemType = resolveTypeName(tn.typeArgs[0], file);
        if (!m_types.isValid(elemType)) {
            return m_types.invalidType();
        }
        if (elemType == m_types.unitType() || elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
            diagError(file, tn.loc, "InlineArray element type cannot be '" + m_types.nameOf(elemType) + "'");
            return m_types.invalidType();
        }
        ConstVal lenVal;
        if (!evalConstExpr(*tn.arrayLenExpr, m_types.intType(), lenVal, file) || lenVal.kind != ConstVal::Kind::Int) {
            diagError(file, tn.loc, "InlineArray length N must be a compile-time Int constant");
            return m_types.invalidType();
        }
        int32_t n = static_cast<int32_t>(static_cast<uint32_t>(lenVal.intBits));
        if (n < 1) {
            diagError(file, tn.loc, "InlineArray length N must be >= 1");
            return m_types.invalidType();
        }
        return wrapNullableIfNeeded(m_types.internArray(elemType, static_cast<uint32_t>(n)));
    }

    if (tn.name == "RawArray") {
        const FileScope* rawFs = fileScopeByPath(file);
        bool isStdOrigin = (m_moduleName == "std") || (rawFs != nullptr && rawFs->moduleName == "std");
        if (!isStdOrigin) {
            diagError(file, tn.loc, "'RawArray' is an internal primitive only accessible inside module 'std'");
            return m_types.invalidType();
        }
        if (tn.typeArgs.size() != 1 || tn.arrayLenExpr != nullptr) {
            diagError(file, tn.loc, "RawArray expects exactly 1 type argument: RawArray<T>");
            return m_types.invalidType();
        }
        TypeId elemType = resolveTypeName(tn.typeArgs[0], file);
        if (!m_types.isValid(elemType)) {
            return m_types.invalidType();
        }
        if (elemType == m_types.nothingType() || elemType == m_types.nullableNothingType()) {
            diagError(file, tn.loc, "RawArray element type cannot be '" + m_types.nameOf(elemType) + "'");
            return m_types.invalidType();
        }
        return wrapNullableIfNeeded(m_types.internRawArray(elemType));
    }

    if (tn.name == "AnyValue") {
        diagError(file, tn.loc, "'AnyValue' can only be used as a generic type constraint");
        return m_types.invalidType();
    }
    if (tn.name == "Nothing" && tn.isNullable) {
        diagError(file, tn.loc, "'Nothing?' cannot be materialized as a type; specify a concrete nullable type");
        return m_types.invalidType();
    }

    // 优先在当前活跃泛型类型参数栈中查找（由内向外）
    if (tn.typeArgs.empty() && tn.arrayLenExpr == nullptr) {
        for (size_t si = m_typeParamStack.size(); si > 0; --si) {
            const auto& bindings = m_typeParamStack[si - 1].bindings;
            auto bit = bindings.find(tn.name);
            if (bit != bindings.end()) {
                return wrapNullableIfNeeded(bit->second);
            }
        }
    }

    if (!tn.typeArgs.empty()) {
        // 1. 泛型 typealias
        if (const auto* tai = lookupTypeAliasInfo(tn.name, file); tai != nullptr && tai->decl != nullptr && !tai->decl->typeParams.empty()) {
            TypeId aliased = resolveGenericTypeAlias(tn.name, tn.typeArgs, tn.loc, file);
            if (m_types.isValid(aliased)) {
                return wrapNullableIfNeeded(aliased);
            }
            return m_types.invalidType();
        }
        // 2. 泛型类型实例化（class / struct / interface / enum）
        if (lookupGenericTypeTemplate(tn.name, file) != nullptr) {
            std::vector<TypeId> resolvedArgs;
            resolvedArgs.reserve(tn.typeArgs.size());
            for (const auto& ta : tn.typeArgs) {
                TypeId at = resolveTypeName(ta, file);
                if (!m_types.isValid(at)) {
                    return m_types.invalidType();
                }
                resolvedArgs.push_back(at);
            }
            TypeId inst = instantiateGenericType(tn.name, resolvedArgs, tn.loc, file);
            if (m_types.isValid(inst)) {
                return wrapNullableIfNeeded(inst);
            }
            return m_types.invalidType();
        }
        // 3. 内建自动合成 Boxed<T : AnyValue>（二期独立测试未显式声明 Boxed 时）
        if (tn.name == "Boxed" && tn.typeArgs.size() == 1) {
            TypeId vt = resolveTypeName(tn.typeArgs[0], file);
            if (!m_types.isValid(vt)) {
                return m_types.invalidType();
            }
            if (!checkNotMaterializedNullableNothing(vt, tn.typeArgs[0].loc, file, "a generic type argument")) {
                return m_types.invalidType();
            }
            if (m_types.isReference(vt)) {
                diagError(file, tn.loc, "type argument '" + m_types.nameOf(vt) + "' does not satisfy 'AnyValue' constraint for 'Boxed'");
                return m_types.invalidType();
            }
            return wrapNullableIfNeeded(ensureBoxedClass(vt, tn.loc));
        }
        diagError(file, tn.loc, "type '" + tn.name + "' does not take type arguments");
        return m_types.invalidType();
    }

    if (lookupGenericTypeTemplate(tn.name, file) != nullptr) {
        diagError(file, tn.loc, "generic type '" + tn.name + "' requires type arguments");
        return m_types.invalidType();
    }

    TypeId builtin = m_types.lookupBuiltin(tn.name);
    if (builtin == INVALID_TYPE_ID && tn.name.size() > 4u && tn.name.compare(0, 4, "std.") == 0) {
        builtin = m_types.lookupBuiltin(tn.name.substr(4));
    }
    if (builtin == INVALID_TYPE_ID) {
        const FileScope* curFs = file.empty() ? currentFileScope() : fileScopeByPath(file);
        if (curFs != nullptr) {
            auto exIt = curFs->exactImports.find(tn.name);
            if (exIt != curFs->exactImports.end() && exIt->second.first == "std") {
                builtin = m_types.lookupBuiltin(exIt->second.second);
            }
        }
    }
    if (builtin != INVALID_TYPE_ID) {
        return wrapNullableIfNeeded(builtin);
    }
    if (const auto* tai = lookupTypeAliasInfo(tn.name, file); tai != nullptr && tai->decl != nullptr && tai->decl->typeParams.empty()) {
        TypeId aliased = resolveTypeAlias(tn.name, tn.loc, file);
        if (aliased != INVALID_TYPE_ID) {
            return wrapNullableIfNeeded(aliased);
        }
    }
    TypeId found = lookupNamedType(tn.name, file);
    if (found != INVALID_TYPE_ID) {
        return wrapNullableIfNeeded(found);
    }
    if (tn.name != "<invalid>") {
        diagError(file, tn.loc, "unknown type '" + tn.name + "'");
    }
    return m_types.invalidType();
}

bool TypeChecker::lookupBoundaryConstant(const std::string& typeName, const std::string& memberName, ConstVal& outVal) const {
    TypeId tid = m_types.lookupBuiltin(typeName);
    if (tid == INVALID_TYPE_ID) {
        return false;
    }
    TypeKind k = m_types.get(tid).kind;
    auto setInt = [&](uint64_t bits) {
        outVal.kind = ConstVal::Kind::Int;
        outVal.type = tid;
        outVal.intBits = bits;
        return true;
    };
    auto setF32Bits = [&](uint32_t bits) {
        float fv = 0.0f;
        std::memcpy(&fv, &bits, sizeof(fv));
        outVal.kind = ConstVal::Kind::Float;
        outVal.type = tid;
        outVal.floatVal = static_cast<double>(fv);
        return true;
    };
    auto setF64Bits = [&](uint64_t bits) {
        double dv = 0.0;
        std::memcpy(&dv, &bits, sizeof(dv));
        outVal.kind = ConstVal::Kind::Float;
        outVal.type = tid;
        outVal.floatVal = dv;
        return true;
    };

    switch (k) {
    case TypeKind::I8:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint8_t>(-128)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(127ULL);
        }
        break;
    case TypeKind::I16:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint16_t>(-32768)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(32767ULL);
        }
        break;
    case TypeKind::I32:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint32_t>(INT32_MIN)));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(static_cast<uint64_t>(static_cast<uint32_t>(INT32_MAX)));
        }
        break;
    case TypeKind::I64:
    case TypeKind::NInt:
        if (memberName == "MIN_VALUE") {
            return setInt(static_cast<uint64_t>(INT64_MIN));
        }
        if (memberName == "MAX_VALUE") {
            return setInt(static_cast<uint64_t>(INT64_MAX));
        }
        break;
    case TypeKind::U8:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(255ULL);
        }
        break;
    case TypeKind::U16:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(65535ULL);
        }
        break;
    case TypeKind::U32:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(UINT32_MAX);
        }
        break;
    case TypeKind::U64:
    case TypeKind::NUInt:
        if (memberName == "MIN_VALUE") {
            return setInt(0ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setInt(UINT64_MAX);
        }
        break;
    case TypeKind::F32:
        if (memberName == "MIN_VALUE") {
            return setF32Bits(0x00000001u);
        }
        if (memberName == "MAX_VALUE") {
            return setF32Bits(0x7F7FFFFFu);
        }
        if (memberName == "NaN") {
            return setF32Bits(0x7FC00000u);
        }
        if (memberName == "POSITIVE_INFINITY") {
            return setF32Bits(0x7F800000u);
        }
        if (memberName == "NEGATIVE_INFINITY") {
            return setF32Bits(0xFF800000u);
        }
        break;
    case TypeKind::F64:
        if (memberName == "MIN_VALUE") {
            return setF64Bits(0x0000000000000001ULL);
        }
        if (memberName == "MAX_VALUE") {
            return setF64Bits(0x7FEFFFFFFFFFFFFFULL);
        }
        if (memberName == "NaN") {
            return setF64Bits(0x7FF8000000000000ULL);
        }
        if (memberName == "POSITIVE_INFINITY") {
            return setF64Bits(0x7FF0000000000000ULL);
        }
        if (memberName == "NEGATIVE_INFINITY") {
            return setF64Bits(0xFFF0000000000000ULL);
        }
        break;
    default:
        break;
    }
    return false;
}

bool TypeChecker::checkLiteralFitsType(const AstExpr& litExpr, TypeId targetType, uint64_t& outBits, std::string& outErr) {
    if (m_types.isNullable(targetType)) {
        if (targetType == m_types.nullableNothingType()) {
            return false;
        }
        targetType = m_types.unwrapNullable(targetType);
    }
    if (litExpr.kind == AstExpr::Kind::BoolLit) {
        if (targetType == m_types.booleanType()) {
            outBits = litExpr.boolValue ? 1ULL : 0ULL;
            return true;
        }
        return false;
    }
    if (litExpr.kind == AstExpr::Kind::CharLit) {
        if (targetType == m_types.charType()) {
            outBits = litExpr.charValue;
            return true;
        }
        return false;
    }
    if (litExpr.kind == AstExpr::Kind::FloatLit) {
        if (litExpr.floatOverflow) {
            outErr = "floating-point literal out of range";
            return false;
        }
        if (litExpr.isFloat32 && targetType == m_types.floatType()) {
            return true;
        }
        if (!litExpr.isFloat32 && targetType == m_types.doubleType()) {
            return true;
        }
        return false;
    }
    if (litExpr.kind != AstExpr::Kind::IntLit) {
        return false;
    }
    if (litExpr.intOverflow) {
        outErr = "integer literal out of range";
        return false;
    }

    TypeKind tk = m_types.get(targetType).kind;
    bool isSignedTarget = m_types.isSignedInt(targetType);
    bool isUnsignedTarget = m_types.isUnsignedInt(targetType);
    if (!isSignedTarget && !isUnsignedTarget) {
        return false;
    }

    if (litExpr.intSuffix == IntSuffix::Long && tk != TypeKind::I64) {
        outErr = "Long literal cannot be assigned to '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::UnsignedLong && tk != TypeKind::U64) {
        outErr = "ULong literal cannot be assigned to '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::Unsigned && !isUnsignedTarget) {
        outErr = "unsigned literal cannot be assigned to signed type '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    if (litExpr.intSuffix == IntSuffix::None && isUnsignedTarget) {
        outErr = "unsuffixed integer literal cannot be assigned to unsigned type '" + m_types.nameOf(targetType) + "' (use 'u' suffix)";
        return false;
    }
    if (litExpr.hasNegSign && isUnsignedTarget) {
        outErr = "negative literal cannot be unsigned";
        return false;
    }

    uint32_t width = m_types.intBitWidth(targetType);
    uint64_t mask = (width == 64u) ? UINT64_MAX : ((1ULL << width) - 1ULL);
    if (isUnsignedTarget) {
        if (litExpr.intMagnitude > mask) {
            outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
            return false;
        }
        outBits = litExpr.intMagnitude & mask;
        return true;
    }

    uint64_t maxPos = (width == 64u) ? static_cast<uint64_t>(INT64_MAX) : ((1ULL << (width - 1u)) - 1ULL);
    uint64_t maxNegAbs = (width == 64u) ? (static_cast<uint64_t>(INT64_MAX) + 1ULL) : (1ULL << (width - 1u));
    if (litExpr.hasNegSign) {
        if (litExpr.intMagnitude > maxNegAbs) {
            outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
            return false;
        }
        outBits = (0ULL - litExpr.intMagnitude) & mask;
        return true;
    }
    if (litExpr.intMagnitude > maxPos) {
        outErr = "integer literal out of range for '" + m_types.nameOf(targetType) + "'";
        return false;
    }
    outBits = litExpr.intMagnitude & mask;
    return true;
}

int TypeChecker::scoreLiteralSpecificity(const AstExpr& expr, TypeId candidateParamType) const {
    int nullPenalty = m_types.isNullable(candidateParamType) ? 1 : 0;
    TypeId baseParamType = m_types.unwrapNullable(candidateParamType);
    if (expr.kind == AstExpr::Kind::IntLit) {
        if (expr.intSuffix == IntSuffix::None) {
            TypeKind k = m_types.get(baseParamType).kind;
            if (k == TypeKind::I32) {
                return 8 - nullPenalty;
            }
            if (k == TypeKind::I64) {
                return 6 - nullPenalty;
            }
            if (k == TypeKind::I8 || k == TypeKind::I16 || k == TypeKind::NInt) {
                return 4 - nullPenalty;
            }
            return 0;
        }
        if (expr.intSuffix == IntSuffix::Unsigned) {
            TypeKind k = m_types.get(baseParamType).kind;
            if (k == TypeKind::U32) {
                return 8 - nullPenalty;
            }
            if (k == TypeKind::U64) {
                return 6;
            }
            if (k == TypeKind::U8 || k == TypeKind::U16 || k == TypeKind::NUInt) {
                return 4;
            }
            return 0;
        }
        return 10;
    }
    return 10;
}

bool TypeChecker::exprUsesFieldKeyword(const AstExpr* expr) const {
    if (expr == nullptr) {
        return false;
    }
    switch (expr->kind) {
    case AstExpr::Kind::Ident:
        return expr->name == "field";
    case AstExpr::Kind::MemberAccess:
        return exprUsesFieldKeyword(expr->object.get());
    case AstExpr::Kind::IndexAccess:
        return exprUsesFieldKeyword(expr->object.get()) || exprUsesFieldKeyword(expr->indexExpr.get());
    case AstExpr::Kind::Unary:
        return exprUsesFieldKeyword(expr->operand.get());
    case AstExpr::Kind::Binary:
        return exprUsesFieldKeyword(expr->lhs.get()) || exprUsesFieldKeyword(expr->rhs.get());
    case AstExpr::Kind::Call:
        if (exprUsesFieldKeyword(expr->callee.get())) {
            return true;
        }
        for (const auto& ca : expr->callArgs) {
            if (exprUsesFieldKeyword(ca.value.get())) {
                return true;
            }
        }
        return expr->trailingLambda && exprUsesFieldKeyword(expr->trailingLambda->lambdaBody.get());
    case AstExpr::Kind::Lambda:
        return exprUsesFieldKeyword(expr->lambdaBody.get());
    case AstExpr::Kind::If:
        return exprUsesFieldKeyword(expr->cond.get()) || exprUsesFieldKeyword(expr->thenBranch.get()) || exprUsesFieldKeyword(expr->elseBranch.get());
    case AstExpr::Kind::When:
        if (exprUsesFieldKeyword(expr->whenSubject.get())) {
            return true;
        }
        for (const auto& e : expr->whenEntries) {
            for (const auto& c : e.conditions) {
                if (exprUsesFieldKeyword(c.expr.get())) {
                    return true;
                }
            }
            if (exprUsesFieldKeyword(e.body.get())) {
                return true;
            }
        }
        return false;
    case AstExpr::Kind::Block: {
        auto stmtUsesField = [&](auto& self, const AstStmt* st) -> bool {
            if (st == nullptr) {
                return false;
            }
            if (exprUsesFieldKeyword(st->initExpr.get()) || exprUsesFieldKeyword(st->target.get()) || exprUsesFieldKeyword(st->value.get()) || exprUsesFieldKeyword(st->cond.get()) || exprUsesFieldKeyword(st->body.get()) ||
                exprUsesFieldKeyword(st->iterable.get()) || exprUsesFieldKeyword(st->expr.get())) {
                return true;
            }
            (void)self;
            return false;
        };
        for (const auto& st : expr->stmts) {
            if (stmtUsesField(stmtUsesField, st.get())) {
                return true;
            }
        }
        return exprUsesFieldKeyword(expr->tailExpr.get());
    }
    case AstExpr::Kind::Return:
        return exprUsesFieldKeyword(expr->returnValue.get());
    case AstExpr::Kind::StringTemplate:
        for (const auto& te : expr->templateExprs) {
            if (exprUsesFieldKeyword(te.get())) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

bool TypeChecker::isWhenHirExhaustive(const HirExpr& expr) {
    for (const auto& entry : expr.whenEntries) {
        if (entry.isElse) {
            return true;
        }
    }
    if (!expr.hasWhenSubject || !expr.whenSubject || !m_types.isValid(expr.whenSubject->type)) {
        return false;
    }
    TypeId subjType = expr.whenSubject->type;
    bool isNullSubj = m_types.isNullable(subjType);
    TypeId baseSubj = m_types.unwrapNullable(subjType);
    bool coveredNull = !isNullSubj;
    bool coveredTrue = false;
    bool coveredFalse = false;
    std::unordered_set<uint32_t> coveredEnumOrds;
    std::unordered_map<TypeId, bool> matchedTypes;
    for (const auto& entry : expr.whenEntries) {
        for (const auto& cond : entry.conditions) {
            if (cond.kind == HirWhenCondition::Kind::Expr && cond.expr) {
                if (cond.expr->kind == HirExpr::Kind::NullLit) {
                    coveredNull = true;
                } else if (cond.expr->kind == HirExpr::Kind::BoolLit) {
                    if (cond.expr->boolValue) {
                        coveredTrue = true;
                    } else {
                        coveredFalse = true;
                    }
                } else if (cond.expr->kind == HirExpr::Kind::EnumConstruct) {
                    coveredEnumOrds.insert(cond.expr->enumVariantIndex);
                }
            } else if (cond.kind == HirWhenCondition::Kind::IsType) {
                if (cond.enumVariantOrdinal >= 0) {
                    coveredEnumOrds.insert(static_cast<uint32_t>(cond.enumVariantOrdinal));
                } else if (m_types.isValid(cond.targetType)) {
                    matchedTypes[cond.targetType] = true;
                    if (m_types.isNullable(cond.targetType)) {
                        coveredNull = true;
                    }
                }
            }
        }
    }
    if (!coveredNull) {
        return false;
    }
    if (baseSubj == m_types.booleanType()) {
        return coveredTrue && coveredFalse;
    }
    if (m_types.get(baseSubj).kind == TypeKind::Enum) {
        auto sit = m_structs.find(baseSubj);
        return sit != m_structs.end() && coveredEnumOrds.size() >= sit->second.enumVariants.size();
    }
    if (m_types.get(baseSubj).kind == TypeKind::Interface) {
        auto iit = m_interfaces.find(baseSubj);
        if (iit != m_interfaces.end() && iit->second.isSealed) {
            return isSealedSubtreeCovered(baseSubj, matchedTypes);
        }
    }
    return false;
}

void TypeChecker::analyzeHirFieldAssignments(const HirExpr& expr, uint32_t selfLocalId, TypeId ownerType, const std::string& file, FieldAssignState& state, bool inLoop) {
    if (state.diverges) {
        return;
    }
    auto sit = m_structs.find(ownerType);
    if (sit == m_structs.end()) {
        return;
    }
    const auto& meta = sit->second;
    auto findPropByFieldIdx = [&](uint32_t fidx) -> const PropMeta* {
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit != meta.props.end() && pit->second.hasBackingField && pit->second.physicalFieldIndex == fidx) {
                return &pit->second;
            }
        }
        return nullptr;
    };
    auto intersectSets = [](const std::unordered_set<uint32_t>& a, const std::unordered_set<uint32_t>& b) {
        std::unordered_set<uint32_t> out;
        for (uint32_t x : a) {
            if (b.count(x) > 0) {
                out.insert(x);
            }
        }
        return out;
    };

    switch (expr.kind) {
    case HirExpr::Kind::Block:
    case HirExpr::Kind::InlineBlock:
        for (const auto& s : expr.stmts) {
            if (!s || state.diverges) {
                break;
            }
            switch (s->kind) {
            case HirStmt::Kind::VarDecl:
            case HirStmt::Kind::DestructureDecl:
                if (s->value) {
                    analyzeHirFieldAssignments(*s->value, selfLocalId, ownerType, file, state, inLoop);
                }
                break;
            case HirStmt::Kind::Assign: {
                if (s->value) {
                    analyzeHirFieldAssignments(*s->value, selfLocalId, ownerType, file, state, inLoop);
                }
                if (state.diverges) {
                    break;
                }
                const auto& lv = s->lvalue;
                bool isSelfRoot = (lv.rootKind == HirLValue::RootKind::Local && lv.rootId == selfLocalId) || (lv.rootKind == HirLValue::RootKind::This);
                if (isSelfRoot && lv.steps.size() == 1 && (lv.steps[0].kind == HirLValueStep::Kind::ClassField || lv.steps[0].kind == HirLValueStep::Kind::Field)) {
                    uint32_t fidx = lv.steps[0].fieldIndex;
                    const PropMeta* pm = findPropByFieldIdx(fidx);
                    if (pm != nullptr && pm->isVal) {
                        if (s->assignOp != AssignOp::Assign || inLoop || state.maybe.count(fidx) > 0) {
                            diagError(file, s->loc, "'val' property '" + pm->name + "' cannot be reassigned");
                        }
                    }
                    state.def.insert(fidx);
                    state.maybe.insert(fidx);
                }
                break;
            }
            case HirStmt::Kind::IncDec: {
                const auto& lv = s->lvalue;
                bool isSelfRoot = (lv.rootKind == HirLValue::RootKind::Local && lv.rootId == selfLocalId) || (lv.rootKind == HirLValue::RootKind::This);
                if (isSelfRoot && lv.steps.size() == 1 && (lv.steps[0].kind == HirLValueStep::Kind::ClassField || lv.steps[0].kind == HirLValueStep::Kind::Field)) {
                    const PropMeta* pm = findPropByFieldIdx(lv.steps[0].fieldIndex);
                    if (pm != nullptr && pm->isVal) {
                        diagError(file, s->loc, "'val' property '" + pm->name + "' cannot be reassigned");
                    }
                }
                break;
            }
            case HirStmt::Kind::Expr:
                if (s->expr) {
                    analyzeHirFieldAssignments(*s->expr, selfLocalId, ownerType, file, state, inLoop);
                }
                break;
            case HirStmt::Kind::While: {
                if (s->cond) {
                    analyzeHirFieldAssignments(*s->cond, selfLocalId, ownerType, file, state, inLoop);
                }
                if (!state.diverges && s->body) {
                    FieldAssignState bodyState = state;
                    analyzeHirFieldAssignments(*s->body, selfLocalId, ownerType, file, bodyState, true);
                    state.maybe.insert(bodyState.maybe.begin(), bodyState.maybe.end());
                }
                break;
            }
            case HirStmt::Kind::DoWhile: {
                if (s->body) {
                    analyzeHirFieldAssignments(*s->body, selfLocalId, ownerType, file, state, true);
                }
                if (!state.diverges && s->cond) {
                    analyzeHirFieldAssignments(*s->cond, selfLocalId, ownerType, file, state, true);
                }
                break;
            }
            case HirStmt::Kind::For: {
                if (s->iterable) {
                    analyzeHirFieldAssignments(*s->iterable, selfLocalId, ownerType, file, state, inLoop);
                }
                if (!state.diverges && s->body) {
                    FieldAssignState bodyState = state;
                    analyzeHirFieldAssignments(*s->body, selfLocalId, ownerType, file, bodyState, true);
                    state.maybe.insert(bodyState.maybe.begin(), bodyState.maybe.end());
                }
                break;
            }
            case HirStmt::Kind::Defer:
                if (s->body) {
                    FieldAssignState deferState = state;
                    analyzeHirFieldAssignments(*s->body, selfLocalId, ownerType, file, deferState, inLoop);
                    state.maybe.insert(deferState.maybe.begin(), deferState.maybe.end());
                }
                break;
            case HirStmt::Kind::LocalFunc:
                break;
            }
        }
        if (!state.diverges && expr.tailExpr) {
            analyzeHirFieldAssignments(*expr.tailExpr, selfLocalId, ownerType, file, state, inLoop);
        }
        break;
    case HirExpr::Kind::If: {
        if (expr.cond) {
            analyzeHirFieldAssignments(*expr.cond, selfLocalId, ownerType, file, state, inLoop);
        }
        if (state.diverges) {
            break;
        }
        FieldAssignState thenSt = state;
        FieldAssignState elseSt = state;
        if (expr.thenBranch) {
            analyzeHirFieldAssignments(*expr.thenBranch, selfLocalId, ownerType, file, thenSt, inLoop);
        }
        if (expr.elseBranch) {
            analyzeHirFieldAssignments(*expr.elseBranch, selfLocalId, ownerType, file, elseSt, inLoop);
        }
        state.maybe.insert(thenSt.maybe.begin(), thenSt.maybe.end());
        state.maybe.insert(elseSt.maybe.begin(), elseSt.maybe.end());
        if (thenSt.diverges && elseSt.diverges) {
            state.diverges = true;
        } else if (thenSt.diverges) {
            state.def = std::move(elseSt.def);
        } else if (elseSt.diverges) {
            state.def = std::move(thenSt.def);
        } else {
            state.def = intersectSets(thenSt.def, elseSt.def);
        }
        break;
    }
    case HirExpr::Kind::When: {
        if (expr.whenSubject) {
            analyzeHirFieldAssignments(*expr.whenSubject, selfLocalId, ownerType, file, state, inLoop);
        }
        if (state.diverges) {
            break;
        }
        bool exhaustive = isWhenHirExhaustive(expr);
        bool hasNonDiv = false;
        std::unordered_set<uint32_t> mergedDef;
        FieldAssignState baseSt = state;
        for (const auto& entry : expr.whenEntries) {
            FieldAssignState brSt = baseSt;
            for (const auto& c : entry.conditions) {
                if (c.expr) {
                    analyzeHirFieldAssignments(*c.expr, selfLocalId, ownerType, file, brSt, inLoop);
                }
            }
            if (!brSt.diverges && entry.body) {
                analyzeHirFieldAssignments(*entry.body, selfLocalId, ownerType, file, brSt, inLoop);
            }
            state.maybe.insert(brSt.maybe.begin(), brSt.maybe.end());
            if (!brSt.diverges) {
                if (!hasNonDiv) {
                    mergedDef = std::move(brSt.def);
                    hasNonDiv = true;
                } else {
                    mergedDef = intersectSets(mergedDef, brSt.def);
                }
            }
        }
        if (exhaustive) {
            if (!hasNonDiv) {
                state.diverges = true;
            } else {
                state.def = std::move(mergedDef);
            }
        }
        break;
    }
    case HirExpr::Kind::Return:
    case HirExpr::Kind::InlineReturn:
    case HirExpr::Kind::Break:
    case HirExpr::Kind::Continue:
        if (expr.returnValue) {
            analyzeHirFieldAssignments(*expr.returnValue, selfLocalId, ownerType, file, state, inLoop);
        }
        state.diverges = true;
        break;
    default:
        if (expr.type == m_types.nothingType()) {
            state.diverges = true;
        }
        break;
    }
}

bool TypeChecker::canAccessProperty(AstVisibility visibility, TypeId owner, const std::string& module, const FileScope* caller, uint32_t fileId) const {
    if (visibility == AstVisibility::Public)
        return true;
    if (visibility == AstVisibility::Private && m_types.isValid(owner))
        return isSameOrNestedTypeAccess(owner);
    const auto& callerModule = caller ? caller->moduleName : m_moduleName;
    return (module.empty() ? m_moduleName : module) == callerModule && (visibility != AstVisibility::Private || (caller && caller->fileId == fileId));
}

bool TypeChecker::canAccessGrant(const AccessGrant& grant, const FileScope* caller) const {
    return canAccessProperty(grant.visibility, grant.ownerType, accessGrantModule(grant), caller, grant.ownerFileId);
}

bool TypeChecker::canAccessContract(const AccessContract& contract, const FileScope* caller, bool requirePublicInline) const {
    return std::ranges::any_of(contract.grants, [&](const AccessGrant& g) { return canAccessGrant(g, caller) && (!requirePublicInline || visibleInPublicInline(g.visibility, g.isPublishedApi)); });
}

void TypeChecker::checkAccessContract(const AccessContract& contract, const SourceLoc& loc, const std::string& diagTarget, const std::string& name, bool isSetter) {
    const auto* caller = currentFileScope();
    const AstVisibility widest = contract.widestVisibility();
    if (!canAccessContract(contract, caller, false)) {
        if (isSetter) {
            diagError(m_currentFile, loc, "cannot assign to property '" + name + "': setter is " + visibilityName(widest));
        } else {
            diagError(m_currentFile, loc, "cannot access " + std::string(visibilityName(widest)) + " " + diagTarget);
        }
        return;
    }
    if (m_state.inPublicInline && !canAccessContract(contract, caller, true)) {
        checkPublicInlineAccess(widest, false, name, loc);
    }
}

void TypeChecker::checkPropertyAccess(const PropertyAccess& prop, TypeId owner, const std::string& module, const SourceLoc& loc, bool write, uint32_t fileId) {
    auto resolveContract = [&](const AccessContract& explicitContract, AstVisibility vis, TypeId iface, bool published) -> AccessContract {
        if (!explicitContract.empty()) {
            return explicitContract;
        }
        if (m_types.isValid(iface)) {
            return makeAccessContract(vis, iface, m_interfaces.at(iface).ownerModule, published);
        }
        return makeAccessContract(vis, owner, module, published, fileId);
    };
    const AccessContract getter = resolveContract(prop.getterAccess, prop.visibility, prop.declaringInterface, prop.isPublishedApi);
    const auto* caller = currentFileScope();
    if (!canAccessContract(getter, caller, false)) {
        diagError(m_currentFile, loc, "cannot access " + std::string(visibilityName(getter.widestVisibility())) + " property '" + prop.name + "'");
        return;
    }
    const bool setter = write && !prop.isVal;
    if (setter) {
        const bool setPub = prop.setterPublishedApi || (prop.setterInterface == prop.declaringInterface && prop.isPublishedApi);
        const AccessContract setContract = resolveContract(prop.setterAccess, prop.setterVisibility, prop.setterInterface, setPub);
        checkAccessContract(setContract, loc, "property '" + prop.name + "'", prop.name, true);
        return;
    }
    if (m_state.inPublicInline && !canAccessContract(getter, caller, true)) {
        checkPublicInlineAccess(getter.widestVisibility(), false, prop.name, loc);
    }
}

bool TypeChecker::canAccessInterfaceSlot(const InterfaceSlotSpec& slot, const FileScope* caller) const {
    return canAccessContract(slot.access, caller, false);
}

void TypeChecker::checkInterfaceSlotAccess(const InterfaceSlotSpec& slot, const SourceLoc& loc, std::string_view kindLabel) {
    checkAccessContract(slot.access, loc, std::string(kindLabel) + " '" + slot.name + "'", slot.name, false);
}

bool TypeChecker::isSameOrNestedTypeAccess(TypeId ownerType) const {
    if (!m_types.isValid(ownerType)) {
        return false;
    }
    const AstTypeDecl* ownerDecl = nullptr;
    if (auto sit = m_structs.find(ownerType); sit != m_structs.end()) {
        ownerDecl = sit->second.astDecl;
    } else if (auto iit = m_interfaces.find(ownerType); iit != m_interfaces.end()) {
        ownerDecl = iit->second.astDecl;
    }
    TypeId cur = m_state.currentStructType;
    while (m_types.isValid(cur)) {
        if (cur == ownerType) {
            return true;
        }
        if (auto sit = m_structs.find(cur); sit != m_structs.end()) {
            // 同一泛型声明的不同实参共享词法访问资格
            if (ownerDecl && sit->second.astDecl == ownerDecl)
                return true;
            if (sit->second.companionTypeId == ownerType || sit->second.outerTypeId == ownerType) {
                return true;
            }
            cur = sit->second.outerTypeId;
            continue;
        }
        if (auto iit = m_interfaces.find(cur); iit != m_interfaces.end()) {
            if (ownerDecl && iit->second.astDecl == ownerDecl)
                return true;
            if (iit->second.companionTypeId == ownerType || iit->second.outerTypeId == ownerType) {
                return true;
            }
            cur = iit->second.outerTypeId;
            continue;
        }
        break;
    }
    return false;
}

bool TypeChecker::isTypeVisibleAndDegradeAnon(TypeId& ioType, AstVisibility vis, const SourceLoc& loc, const std::string& file) {
    if (!m_types.isValid(ioType)) {
        return true;
    }
    if (m_types.get(ioType).kind == TypeKind::Class) {
        auto sit = m_structs.find(ioType);
        if (sit != m_structs.end() && sit->second.isNoParentAnonymous && vis != AstVisibility::Private) {
            ioType = m_types.anyRefType();
            return true;
        }
    }
    const FileScope* fs = fileScopeByPath(file);
    if (fs == nullptr || !fs->isDep) {
        checkSignatureVisibility(ioType, vis, false, loc, file);
    }
    return true;
}

bool TypeChecker::hasPublishedApiAnnotation(const std::vector<AstAnnotation>& anns, AstVisibility vis, const std::string& file) {
    bool found = false;
    for (const auto& ann : anns) {
        if (ann.name == "PublishedApi") {
            if (!ann.args.empty()) {
                diagError(file, ann.loc, "@PublishedApi does not accept arguments");
            }
            if (vis != AstVisibility::Internal) {
                diagError(file, ann.loc, "@PublishedApi can only be applied to 'internal' declarations");
            }
            found = true;
        }
    }
    return found;
}

void TypeChecker::checkPublicInlineAccess(AstVisibility targetVis, bool targetPublishedApi, const std::string& targetName, const SourceLoc& loc) {
    if (!m_state.inPublicInline) {
        return;
    }
    if (m_inGenericInstantiation) {
        const FileScope* curFs = fileScopeByPath(m_currentFile);
        if (curFs != nullptr && curFs->isDep) {
            return;
        }
    }
    if (visibleInPublicInline(targetVis, targetPublishedApi)) {
        return;
    }
    diagError(m_currentFile, loc, "public inline function cannot access non-public declaration '" + targetName + "' (mark it 'public' or '@PublishedApi internal')");
}

TypeId TypeChecker::commonReferenceType(TypeId a, TypeId b) {
    if (a == b) {
        return a;
    }
    if (a == m_types.nothingType()) {
        return b;
    }
    if (b == m_types.nothingType()) {
        return a;
    }
    if (!m_types.isReference(a) || !m_types.isReference(b)) {
        return INVALID_TYPE_ID;
    }
    if (m_types.isSubtype(a, b)) {
        return b;
    }
    if (m_types.isSubtype(b, a)) {
        return a;
    }
    TypeId ua = m_types.unwrapNullable(a);
    TypeId ub = m_types.unwrapNullable(b);
    if (ua == m_types.nothingType()) {
        return m_types.isNullable(b) ? b : m_types.internNullable(b);
    }
    if (ub == m_types.nothingType()) {
        return m_types.isNullable(a) ? a : m_types.internNullable(a);
    }
    const auto& ia = m_types.get(ua).implementedInterfaces;
    const auto& ib = m_types.get(ub).implementedInterfaces;
    std::vector<TypeId> shared;
    for (TypeId i1 : ia) {
        for (TypeId i2 : ib) {
            if (i1 == i2) {
                shared.push_back(i1);
                break;
            }
        }
    }
    TypeId base = (shared.size() == 1) ? shared[0] : m_types.anyRefType();
    return (m_types.isNullable(a) || m_types.isNullable(b)) ? m_types.internNullable(base) : base;
}

TypeId TypeChecker::commonBranchType(TypeId a, TypeId b) {
    if (!m_types.isValid(a) || !m_types.isValid(b)) {
        return INVALID_TYPE_ID;
    }
    if (a == b) {
        return a;
    }
    if (a == m_types.nothingType()) {
        return b;
    }
    if (b == m_types.nothingType()) {
        return a;
    }
    if (a == m_types.nullableNothingType()) {
        return m_types.isNullable(b) ? b : m_types.internNullable(b);
    }
    if (b == m_types.nullableNothingType()) {
        return m_types.isNullable(a) ? a : m_types.internNullable(a);
    }
    if (m_types.isSubtype(a, b)) {
        return b;
    }
    if (m_types.isSubtype(b, a)) {
        return a;
    }
    if (m_types.isNullable(a) || m_types.isNullable(b)) {
        TypeId ua = m_types.unwrapNullable(a);
        TypeId ub = m_types.unwrapNullable(b);
        TypeId common = commonBranchType(ua, ub);
        if (!m_types.isValid(common)) {
            return INVALID_TYPE_ID;
        }
        return m_types.isNullable(common) ? common : m_types.internNullable(common);
    }
    return commonReferenceType(a, b);
}

bool TypeChecker::isTypeSubtypeOfOrEqual(TypeId sub, TypeId sup) const {
    return m_types.isValid(sub) && m_types.isValid(sup) && (sub == sup || m_types.isSubtype(sub, sup));
}

bool TypeChecker::isNullableSafeOpTarget(TypeId t) const {
    return m_types.isValid(t) && m_types.isNullable(t) && t != m_types.nullableNothingType();
}

void TypeChecker::resolveSealedHierarchy() {
    for (TypeId iid : m_ifaceOrder) {
        auto& im = m_interfaces[iid];
        im.hasOpenSubInterface = false;
        im.sealedImplementors.clear();
        im.transitiveSealedImplementors.clear();
    }
    for (TypeId iid : m_ifaceOrder) {
        auto& root = m_interfaces[iid];
        if (!root.isSealed) {
            continue;
        }
        std::vector<TypeId> stack = {iid};
        std::unordered_map<TypeId, bool> visitedIfaces;
        std::unordered_map<TypeId, bool> visitedConcrete;
        visitedIfaces[iid] = true;
        while (!stack.empty()) {
            TypeId cur = stack.back();
            stack.pop_back();
            const auto& cim = m_interfaces[cur];
            // 未物化的泛型分支不能作为两个接口不相交的证据
            if (auto children = m_sealedChildren.find(cim.astDecl); children != m_sealedChildren.end() && std::ranges::any_of(children->second, [](const auto& edge) { return !edge.child->typeParams.empty(); }))
                root.hasOpenSubInterface = true;
            if (cim.hasHiddenSealedSubtype)
                root.hasOpenSubInterface = true;
            for (TypeId subIface : cim.directSubInterfaces) {
                if (!m_interfaces[subIface].isSealed) {
                    root.hasOpenSubInterface = true;
                }
                if (!visitedIfaces[subIface]) {
                    visitedIfaces[subIface] = true;
                    stack.push_back(subIface);
                }
            }
            for (TypeId implId : cim.directImplementors) {
                if (!visitedConcrete[implId]) {
                    visitedConcrete[implId] = true;
                    root.transitiveSealedImplementors.push_back(implId);
                    root.sealedImplementors.push_back(implId);
                }
            }
        }
    }
}

bool TypeChecker::checkStaticTypeRelation(TypeId lhs, TypeId rhs, int32_t enumVariantOrdinal) const {
    if (!m_types.isValid(lhs) || !m_types.isValid(rhs)) {
        return true;
    }
    if (lhs == m_types.nothingType() || rhs == m_types.nothingType() || lhs == m_types.nullableNothingType() || rhs == m_types.nullableNothingType()) {
        return true;
    }
    TypeId ul = m_types.unwrapNullable(lhs);
    TypeId ur = m_types.unwrapNullable(rhs);
    if (enumVariantOrdinal >= 0) {
        return m_types.get(ul).kind == TypeKind::Enum && ul == ur;
    }
    if (ul == ur || m_types.isSubtype(ul, ur) || m_types.isSubtype(ur, ul)) {
        return true;
    }
    TypeKind lk = m_types.get(ul).kind;
    TypeKind rk = m_types.get(ur).kind;
    if (lk != TypeKind::Interface && rk != TypeKind::Interface) {
        return false;
    }
    if (lk != TypeKind::Interface && rk == TypeKind::Interface) {
        return m_types.isSubtype(ul, ur);
    }
    if (rk != TypeKind::Interface && lk == TypeKind::Interface) {
        return m_types.isSubtype(ur, ul);
    }
    // 两端均为 Interface：若任一端是无开放子接口的 sealed interface，检查其闭集是否存在同时实现另一端接口的类型
    auto ifaceItL = m_interfaces.find(ul);
    auto ifaceItR = m_interfaces.find(ur);
    if (ifaceItL != m_interfaces.end() && ifaceItL->second.isSealed && !ifaceItL->second.hasOpenSubInterface && !ifaceItL->second.hasHiddenSealedSubtype) {
        for (TypeId c : ifaceItL->second.transitiveSealedImplementors) {
            if (m_types.isSubtype(c, ur)) {
                return true;
            }
        }
        return false;
    }
    if (ifaceItR != m_interfaces.end() && ifaceItR->second.isSealed && !ifaceItR->second.hasOpenSubInterface && !ifaceItR->second.hasHiddenSealedSubtype) {
        for (TypeId c : ifaceItR->second.transitiveSealedImplementors) {
            if (m_types.isSubtype(c, ul)) {
                return true;
            }
        }
        return false;
    }
    return true;
}

std::unique_ptr<HirExpr> TypeChecker::coerceExprToType(std::unique_ptr<HirExpr> expr, TypeId targetType, SourceLoc loc, const char* contextMsg) {
    if (!expr || !m_types.isValid(targetType) || !m_types.isValid(expr->type)) {
        return expr;
    }
    if (expr->type == targetType || expr->type == m_types.nothingType()) {
        return expr;
    }
    if (!m_types.isSubtype(expr->type, targetType)) {
        if (contextMsg != nullptr) {
            diagError(m_currentFile, loc, std::string(contextMsg) + ": expected '" + m_types.nameOf(targetType) + "', got '" + m_types.nameOf(expr->type) + "'");
        }
        return expr;
    }
    if (m_types.isNullable(targetType)) {
        if (expr->type == m_types.nullableNothingType() && expr->kind == HirExpr::Kind::NullLit) {
            expr->type = targetType;
            return expr;
        }
        SymTypeId innerSym = expr->symType;
        auto wrap = std::make_unique<HirExpr>();
        wrap->kind = HirExpr::Kind::NullableWrap;
        wrap->loc = expr->loc;
        wrap->type = targetType;
        if (m_symTypeActive) {
            wrap->symType = m_symTypes.isValid(innerSym) ? m_symTypes.internNullable(innerSym) : m_symTypes.unknown();
        }
        wrap->object = std::move(expr);
        return wrap;
    }
    return expr;
}

bool TypeChecker::checkNoValueCycles(TypeId startId, SourceLoc errLoc, std::vector<TypeId>& stack) {
    (void)stack;
    std::unordered_map<TypeId, int> state;
    return dfsStructCycle(startId, state, m_currentFile, errLoc);
}

bool TypeChecker::dfsStructCycle(TypeId cur, std::unordered_map<TypeId, int>& state, const std::string& file, const SourceLoc& loc) {
    state[cur] = 1;
    const TypeInfo& info = m_types.get(cur);
    auto checkChildType = [&](TypeId ft) -> bool {
        while (m_types.isValid(ft)) {
            const TypeInfo& fi = m_types.get(ft);
            if (fi.kind == TypeKind::InlineArray) {
                ft = fi.elemType;
                continue;
            }
            if (fi.kind == TypeKind::Nullable && !m_types.isReference(fi.elemType)) {
                ft = fi.elemType;
                continue;
            }
            break;
        }
        if (!m_types.isValid(ft)) {
            return true;
        }
        TypeKind tk = m_types.get(ft).kind;
        if (tk == TypeKind::Struct || tk == TypeKind::Enum) {
            int st = state[ft];
            if (st == 1) {
                diagError(file, loc, "recursive value type '" + info.name + "' is not allowed");
                return false;
            }
            if (st == 0 && !dfsStructCycle(ft, state, file, loc)) {
                return false;
            }
        }
        return true;
    };
    if (info.kind == TypeKind::Struct) {
        for (const auto& f : info.fields) {
            if (!checkChildType(f.type)) {
                return false;
            }
        }
    } else if (info.kind == TypeKind::Enum) {
        for (const auto& v : info.enumVariants) {
            for (const auto& f : v.fields) {
                if (!checkChildType(f.type)) {
                    return false;
                }
            }
        }
    }
    state[cur] = 2;
    return true;
}

bool TypeChecker::checkNoStructCycles() {
    std::unordered_map<TypeId, int> state;
    bool ok = true;
    for (TypeId sid : m_typeOrder) {
        TypeKind k = m_types.get(sid).kind;
        if ((k == TypeKind::Struct || k == TypeKind::Enum) && state[sid] == 0) {
            const auto& meta = m_structs[sid];
            if (!dfsStructCycle(sid, state, meta.sourceFile, meta.astDecl->loc)) {
                ok = false;
            }
        }
    }
    return ok;
}

void TypeChecker::reserveAllTypes(const AstTypeDecl& decl, const std::string& file, TypeId outerTypeId, bool isLocal, std::string ownerPath) {
    if (decl.name == "<invalid>") {
        return;
    }
    // 与类型代换无关的成员约束在登记声明时即成立，包括尚无实例的泛型容器
    for (const auto& method : decl.methods) {
        validateSuspendFuncDecl(method, file);
        if (method.isSuspend && !method.hasReceiver && method.typeParams.empty() && method.params.empty() && (method.name == "hashCode" || method.name == "toString"))
            diagError(file, method.loc, "object protocol method '" + method.name + "' cannot be marked 'suspend'");
    }
    std::string outerDisplay;
    std::string outerMangle;
    if (m_types.isValid(outerTypeId)) {
        outerDisplay = m_types.get(outerTypeId).name;
        outerMangle = m_types.get(outerTypeId).mangleName;
    }

    const FileScope* fs = fileScopeByPath(file);
    const std::string ownerMod = (fs != nullptr) ? fs->moduleName : m_moduleName;
    const std::string ownerNs = (fs != nullptr) ? fs->namespaceName : m_moduleName;
    const uint32_t ownerFid = (fs != nullptr) ? fs->fileId : 0u;
    const bool isDepType = (fs != nullptr && fs->isDep);

    // 嵌套声明共享命名路径，不捕获外层实例或类型参数。泛型外层尚无 TypeId。
    auto path = ownerPath.empty() ? decl.name : ownerPath + "." + decl.name;
    if (!isLocal && !decl.isAnonymous && decl.kind != AstTypeDeclKind::Companion && !m_typePaths[file].emplace(path, &decl).second && !ownerPath.empty()) {
        diagError(file, decl.loc, "redeclaration of nested type '" + path + "'");
        return;
    }
    if (!isLocal && !decl.typeParams.empty()) {
        auto& group = m_genericTypes[path];
        auto duplicate = [&](const auto& prev) { return prev.ownerNamespace == ownerNs && !(prev.astDecl->visibility == AstVisibility::Private && decl.visibility == AstVisibility::Private && prev.ownerFileId != ownerFid); };
        if ((ownerPath.empty() && m_types.lookupBuiltin(path) != INVALID_TYPE_ID) || m_typeByName.contains(ownerNs + "." + path) || std::ranges::any_of(group, duplicate)) {
            diagError(file, decl.loc, "duplicate type declaration '" + path + "'");
            return;
        }
        group.push_back({path, file, &decl, {}, hasPublishedApiAnnotation(decl.annotations, decl.visibility, file), ownerMod, ownerNs, ownerFid, isDepType});
        for (auto& nested : decl.nestedTypes)
            reserveAllTypes(*nested, file, INVALID_TYPE_ID, false, path);
        return;
    }
    std::string displayName = decl.name;
    std::string mangleName;
    if (decl.kind == AstTypeDeclKind::Companion) {
        displayName = outerDisplay + ".Companion";
        mangleName = outerMangle + ".Companion";
    } else if (decl.isAnonymous) {
        displayName = "<anonymous>";
        mangleName = "anon$" + std::to_string(m_nextLocalTypeUniqueId++);
    } else if (isLocal) {
        displayName = decl.name;
        mangleName = decl.name + "$" + std::to_string(m_nextLocalTypeUniqueId++);
    } else if (m_types.isValid(outerTypeId)) {
        displayName = decl.name;
        mangleName = outerMangle + "." + decl.name;
    } else {
        displayName = decl.name;
        mangleName = ownerNs + "." + path;
        if (decl.visibility == AstVisibility::Private) {
            mangleName += "$f" + std::to_string(ownerFid);
        }
    }

    if (!isLocal && !decl.isAnonymous && decl.kind != AstTypeDeclKind::Companion) {
        if (!m_types.isValid(outerTypeId)) {
            bool dup = (m_types.lookupBuiltin(decl.name) != INVALID_TYPE_ID || m_typeByName.find(mangleName) != m_typeByName.end());
            if (!dup) {
                auto sitList = m_typesByShortName.find(path);
                if (sitList != m_typesByShortName.end()) {
                    for (TypeId prevTid : sitList->second) {
                        std::string prevNs;
                        uint32_t prevFid = 0;
                        AstVisibility prevVis = AstVisibility::Public;
                        if (auto sm = m_structs.find(prevTid); sm != m_structs.end()) {
                            prevNs = sm->second.ownerNamespace;
                            prevFid = sm->second.ownerFileId;
                            prevVis = sm->second.visibility;
                        } else if (auto im = m_interfaces.find(prevTid); im != m_interfaces.end()) {
                            prevNs = im->second.ownerNamespace;
                            prevFid = im->second.ownerFileId;
                            prevVis = im->second.visibility;
                        }
                        if (auto a = m_annotationClasses.find(prevTid); a != m_annotationClasses.end()) {
                            auto* scope = fileScopeByPath(a->second.sourceFile);
                            if (scope) {
                                prevNs = scope->namespaceName;
                                prevFid = scope->fileId;
                                prevVis = a->second.astDecl->visibility;
                            }
                        }
                        if (prevNs == ownerNs && !(prevVis == AstVisibility::Private && decl.visibility == AstVisibility::Private && prevFid != ownerFid)) {
                            dup = true;
                            break;
                        }
                    }
                }
                if (!dup) {
                    auto gtit = m_genericTypes.find(path);
                    if (gtit != m_genericTypes.end()) {
                        for (const auto& prevGt : gtit->second) {
                            if (prevGt.ownerNamespace == ownerNs && !(prevGt.astDecl->visibility == AstVisibility::Private && decl.visibility == AstVisibility::Private && prevGt.ownerFileId != ownerFid)) {
                                dup = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (dup) {
                diagError(file, decl.loc, "redeclaration of type '" + decl.name + "'");
                return;
            }
        } else {
            if (m_typeByName.find(mangleName) != m_typeByName.end()) {
                diagError(file, decl.loc, "redeclaration of nested type '" + mangleName + "'");
                return;
            }
        }
    }
    if (decl.isAnnotation) {
        if (!decl.superInterfaces.empty()) {
            diagError(file, decl.loc, "'annotation class' '" + decl.name + "' cannot implement interfaces");
        }
        if (!decl.bodyFields.empty() || !decl.methods.empty() || !decl.initBlocks.empty() || !decl.secondaryCtors.empty() || decl.companion != nullptr) {
            diagError(file, decl.loc, "'annotation class' '" + decl.name + "' cannot have a body");
        }
        AnnotationClassMeta am;
        am.typeId = m_types.reserveClass(displayName, mangleName, false, false, false, false, isLocal);
        am.name = decl.name;
        am.sourceFile = file;
        am.astDecl = &decl;
        for (const auto& ann : decl.annotations) {
            if (ann.name == "DslMarker") {
                am.isDslMarker = true;
            }
        }
        m_typeByName.emplace(mangleName, am.typeId);
        m_typesByShortName[decl.name].push_back(am.typeId);
        m_annotationClasses.emplace(am.typeId, std::move(am));
        return;
    }

    TypeId tid = INVALID_TYPE_ID;
    rejectInteropAnnotations(decl.annotations, file);
    if (decl.kind == AstTypeDeclKind::Interface) {
        rejectAlignAnnotation(decl.annotations, file);
        tid = m_types.reserveInterface(displayName, mangleName, decl.isSealed, decl.isFunInterface, isLocal);
        InterfaceMeta im;
        im.typeId = tid;
        im.astDecl = &decl;
        im.sourceFile = file;
        im.visibility = decl.visibility;
        im.isPublishedApi = hasPublishedApiAnnotation(decl.annotations, decl.visibility, file);
        im.isSealed = decl.isSealed;
        im.hasHiddenSealedSubtype = decl.hasHiddenSealedSubtype;
        im.isFunInterface = decl.isFunInterface;
        im.outerTypeId = outerTypeId;
        m_types.setDeclarationModule(tid, ownerMod);
        im.ownerModule = ownerMod;
        im.ownerNamespace = ownerNs;
        im.ownerFileId = ownerFid;
        im.isDep = isDepType;
        m_interfaces.emplace(tid, std::move(im));
        m_ifaceOrder.push_back(tid);
    } else {
        bool isObj = (decl.kind == AstTypeDeclKind::Object || decl.kind == AstTypeDeclKind::Companion) && !decl.isAnonymous;
        bool isComp = (decl.kind == AstTypeDeclKind::Companion);
        bool isEnum = (decl.kind == AstTypeDeclKind::Enum);
        if (decl.kind == AstTypeDeclKind::Struct) {
            uint32_t explicitAlign = parseAlignAnnotation(decl.annotations, file);
            tid = m_types.reserveStruct(displayName, decl.isData, explicitAlign, mangleName);
        } else if (isEnum) {
            rejectAlignAnnotation(decl.annotations, file);
            if (decl.isData || decl.isSealed || decl.isFunInterface) {
                diagError(file, decl.loc, "'enum' cannot have modifier 'data', 'sealed', or 'fun'");
            }
            bool hasPayloadEnum = false;
            for (const auto& av : decl.enumVariants) {
                if (!av.params.empty()) {
                    hasPayloadEnum = true;
                    break;
                }
            }
            tid = m_types.reserveEnum(displayName, mangleName, hasPayloadEnum, isLocal);
        } else {
            rejectAlignAnnotation(decl.annotations, file);
            tid = m_types.reserveClass(displayName, mangleName, decl.isData, isObj, isComp, decl.isAnonymous, isLocal);
        }
        StructMeta meta;
        meta.typeId = tid;
        meta.astDecl = &decl;
        meta.sourceFile = file;
        meta.declKind = decl.kind;
        meta.visibility = decl.visibility;
        meta.isPublishedApi = hasPublishedApiAnnotation(decl.annotations, decl.visibility, file);
        meta.isData = decl.isData;
        meta.hasPrimaryCtor = decl.hasPrimaryCtor;
        meta.isSingleton = isObj;
        meta.isEnum = isEnum;
        meta.isNoParentAnonymous = (decl.isAnonymous && decl.superInterfaces.empty());
        meta.outerTypeId = outerTypeId;
        m_types.setDeclarationModule(tid, ownerMod);
        meta.ownerModule = ownerMod;
        meta.ownerNamespace = ownerNs;
        meta.ownerFileId = ownerFid;
        meta.isDep = isDepType;
        if (isObj && !isDepType) {
            uint32_t sid = static_cast<uint32_t>(m_hirMod->singletons.size());
            meta.singletonId = sid;
            HirSingleton hs;
            hs.id = sid;
            hs.type = tid;
            hs.name = displayName;
            m_hirMod->singletons.push_back(std::move(hs));
        }
        m_structs.emplace(tid, std::move(meta));
        m_typeOrder.push_back(tid);
    }

    if (isLocal && !decl.isAnonymous) {
        if (!m_state.localTypeScopes.empty()) {
            auto& top = m_state.localTypeScopes.back();
            if (top.find(decl.name) != top.end()) {
                diagError(file, decl.loc, "redeclaration of local type '" + decl.name + "' in the same scope");
            } else {
                top.emplace(decl.name, tid);
            }
        }
    } else if (!decl.isAnonymous && decl.kind != AstTypeDeclKind::Companion) {
        m_typeByName.emplace(mangleName, tid);
        if (!m_types.isValid(outerTypeId)) {
            m_typesByShortName[path].push_back(tid);
        }
        if (m_types.isValid(outerTypeId)) {
            if (m_structs.find(outerTypeId) != m_structs.end()) {
                m_structs[outerTypeId].nestedTypes.emplace(decl.name, tid);
            } else if (m_interfaces.find(outerTypeId) != m_interfaces.end()) {
                m_interfaces[outerTypeId].nestedTypes.emplace(decl.name, tid);
            }
        }
    }

    if (decl.companion != nullptr) {
        if (isLocal || decl.isAnonymous) {
            diagError(file, decl.companion->loc, "'companion' is not allowed inside local or anonymous types");
        } else {
            reserveAllTypes(*decl.companion, file, tid, false);
            // 记录宿主类型的 companionTypeId
            for (const auto& [kt, km] : m_structs) {
                if (km.outerTypeId == tid && km.declKind == AstTypeDeclKind::Companion) {
                    if (m_structs.find(tid) != m_structs.end()) {
                        m_structs[tid].companionTypeId = kt;
                    } else if (m_interfaces.find(tid) != m_interfaces.end()) {
                        m_interfaces[tid].companionTypeId = kt;
                    }
                    break;
                }
            }
        }
    }

    for (const auto& nt : decl.nestedTypes) {
        reserveAllTypes(*nt, file, tid, isLocal, path);
    }
}

void TypeChecker::resolveSupertypesAndCheckInterfaces(HirModule& mod) {
    (void)mod;
    // 密封限制只检查直接父接口，泛型特化仍按原声明所在模块判断
    auto checkSealedParent = [&](TypeId parent, const std::string& ownerModule, const std::string& file, const SourceLoc& loc) {
        const auto& iface = m_interfaces.at(parent);
        if (iface.isSealed && iface.ownerModule != ownerModule) {
            diagError(file, loc, "cannot inherit from sealed interface '" + m_types.nameOf(parent) + "' from another module");
        }
    };
    for (size_t idx = 0; idx < m_ifaceOrder.size(); ++idx) {
        TypeId iid = m_ifaceOrder[idx];
        if (m_interfaces[iid].resolved || m_interfaces[iid].supersResolved || m_interfaces[iid].resolving) {
            continue;
        }
        const AstTypeDecl* astDecl = m_interfaces[iid].astDecl;
        std::string srcFile = m_interfaces[iid].sourceFile;
        std::vector<TypeId> resolvedSupers;
        std::vector<SymTypeId> resolvedSuperSyms;
        // 解析嵌套实参会重新进入本阶段，不可借用触发实例化的类型形参
        m_interfaces[iid].resolving = true;
        DeclarationScope scope(*this, m_types.get(iid).isLocal, !astDecl->typeParams.empty(), false);
        m_typeParamStack.push_back(interfaceTypeScope(iid));
        const SymEnvironment symEnv = enterOwnerSymEnvironment(astDecl, srcFile, iid);
        for (const auto& supTn : astDecl->superInterfaces) {
            TypeId supId = resolveTypeName(supTn, srcFile);
            if (!m_types.isValid(supId)) {
                continue;
            }
            if (m_types.get(supId).kind != TypeKind::Interface) {
                diagError(srcFile, supTn.loc, "interface '" + m_types.nameOf(iid) + "' can only extend interfaces, not '" + m_types.nameOf(supId) + "'");
                continue;
            }
            checkSealedParent(supId, m_interfaces.at(iid).ownerModule, srcFile, supTn.loc);
            resolvedSupers.push_back(supId);
            resolvedSuperSyms.push_back(m_symTypeActive ? resolveSymTypeName(supTn, srcFile) : concreteSym(supId));
        }
        auto& im2 = m_interfaces[iid];
        im2.resolving = false;
        im2.supersResolved = true;
        im2.superIfaceSymTypes = std::move(resolvedSuperSyms);
        for (TypeId supId : resolvedSupers) {
            im2.directSupers.push_back(supId);
            auto& supSubList = m_interfaces[supId].directSubInterfaces;
            bool seenSub = false;
            for (TypeId prev : supSubList) {
                if (prev == iid) {
                    seenSub = true;
                    break;
                }
            }
            if (!seenSub) {
                supSubList.push_back(iid);
            }
            // 局部密封接口不在模块类型路径表中，登记直接子接口时补充声明边
            if (const auto& supIm = m_interfaces[supId]; supIm.isSealed && supIm.astDecl && im2.astDecl && !m_sealedHashes.contains(supIm.astDecl)) {
                auto& edges = m_sealedChildren[supIm.astDecl];
                if (std::ranges::none_of(edges, [&](const SealedEdge& e) { return e.child == im2.astDecl; }))
                    edges.push_back(SealedEdge{im2.astDecl, {}, {}});
            }
        }
    }

    // 检查接口继承环并计算传递父接口集合
    std::unordered_map<TypeId, int> ifaceState;
    for (size_t idx = 0; idx < m_ifaceOrder.size(); ++idx) {
        TypeId iid = m_ifaceOrder[idx];
        if (m_interfaces[iid].resolved || m_interfaces[iid].resolving || !m_interfaces[iid].supersResolved) {
            ifaceState[iid] = 2;
        }
    }
    std::vector<TypeId> topoIfaces;
    auto dfsIface = [&](auto& self, TypeId cur) -> void {
        ifaceState[cur] = 1;
        auto& im = m_interfaces[cur];
        std::vector<TypeId> all;
        for (TypeId sup : im.directSupers) {
            if (ifaceState[sup] == 1) {
                diagError(im.sourceFile, im.astDecl->loc, "cyclic interface inheritance involving '" + m_types.nameOf(cur) + "'");
                continue;
            }
            if (ifaceState[sup] == 0) {
                self(self, sup);
            }
            auto addUnique = [&](TypeId x) {
                for (TypeId existing : all) {
                    if (existing == x) {
                        return;
                    }
                }
                all.push_back(x);
            };
            addUnique(sup);
            for (TypeId ts : m_interfaces[sup].allSupers) {
                addUnique(ts);
            }
        }
        im.allSupers = all;
        m_types.setTypeInterfaces(cur, all);
        ifaceState[cur] = 2;
        topoIfaces.push_back(cur);
    };
    for (TypeId iid : m_ifaceOrder) {
        if (ifaceState[iid] == 0) {
            dfsIface(dfsIface, iid);
        }
    }

    // 按拓扑序收集接口成员、分配编译期槽位下标并校验 fun interface
    for (TypeId iid : topoIfaces) {
        auto& im = m_interfaces[iid];
        if (im.resolved || im.resolving) {
            continue;
        }
        bool supersReady = true;
        for (TypeId sup : im.directSupers) {
            if (!m_interfaces[sup].resolved) {
                supersReady = false;
                break;
            }
        }
        if (!supersReady) {
            continue;
        }
        im.resolving = true;
        const auto& ast = *im.astDecl;
        DeclarationScope scope(*this, m_types.get(iid).isLocal, !ast.typeParams.empty(), false);
        m_typeParamStack.push_back(interfaceTypeScope(iid));
        const SymEnvironment symEnv = enterOwnerSymEnvironment(&ast, im.sourceFile, iid);
        std::vector<SymTypeId> allSuperSyms;
        auto addSuperSym = [&](SymTypeId s) {
            if (!m_symTypes.isValid(s)) {
                return;
            }
            for (SymTypeId ex : allSuperSyms) {
                if (ex == s) {
                    return;
                }
            }
            allSuperSyms.push_back(s);
        };
        // 展平后 superIfaceSymTypes 不再与 directSupers 逐项对应，各直接父接口的替换须在展平前取好
        std::vector<SymTypeSubst> directSubsts;
        directSubsts.reserve(im.directSupers.size());
        for (size_t sidx = 0; sidx < im.directSupers.size(); ++sidx) {
            TypeId sup = im.directSupers[sidx];
            SymTypeId supSym = (sidx < im.superIfaceSymTypes.size() && m_symTypes.isValid(im.superIfaceSymTypes[sidx])) ? im.superIfaceSymTypes[sidx] : independentConcreteSym(sup);
            addSuperSym(supSym);
            // 非泛型父接口没有所属声明可登记，其父接口链本身已完全具体
            directSubsts.emplace_back(symDeclOfType(sup), m_symTypes.get(supSym).args);
            for (SymTypeId outerSup : m_interfaces[sup].superIfaceSymTypes) {
                addSuperSym(m_symTypes.substitute(outerSup, directSubsts.back()));
            }
        }
        im.superIfaceSymTypes = std::move(allSuperSyms);

        auto findSlotIn = [](const std::vector<InterfaceSlotSpec>& slots, InterfaceSlotSpec::Kind kind, const std::string& name, const std::vector<TypeId>& paramTypes) -> int32_t {
            for (size_t si = 0; si < slots.size(); ++si) {
                if (slots[si].kind == kind && slots[si].name == name && slots[si].paramTypes == paramTypes) {
                    return static_cast<int32_t>(si);
                }
            }
            return -1;
        };

        // 父接口按声明序去重展平在前（保留每个槽位来自所有父接口的去重默认实现集合）
        auto addUniqueFnId = [](std::vector<uint32_t>& vec, uint32_t fid) {
            if (fid == INVALID_LIR_ID) {
                return;
            }
            for (uint32_t existing : vec) {
                if (existing == fid) {
                    return;
                }
            }
            vec.push_back(fid);
        };
        for (size_t sidx = 0; sidx < im.directSupers.size(); ++sidx) {
            TypeId sup = im.directSupers[sidx];
            const auto& supIm = m_interfaces[sup];
            const SymTypeSubst& supSubst = directSubsts[sidx];
            for (size_t slIdx = 0; slIdx < supIm.slots.size(); ++slIdx) {
                const auto& s = supIm.slots[slIdx];
                int32_t exIdx = findSlotIn(im.slots, s.kind, s.name, s.paramTypes);
                if (exIdx < 0) {
                    InterfaceSlotSpec copy = s;
                    copy.slotIdx = static_cast<uint32_t>(im.slots.size());
                    im.slots.push_back(std::move(copy));
                    std::vector<SymTypeId> pSyms;
                    if (slIdx < supIm.slotParamSymTypes.size() && supIm.slotParamSymTypes[slIdx].size() == s.paramTypes.size()) {
                        for (SymTypeId ps : supIm.slotParamSymTypes[slIdx]) {
                            pSyms.push_back(m_symTypes.substitute(ps, supSubst));
                        }
                    } else {
                        for (TypeId pt : s.paramTypes) {
                            pSyms.push_back(independentConcreteSym(pt));
                        }
                    }
                    SymTypeId rSym = (slIdx < supIm.slotRetSymTypes.size() && m_symTypes.isValid(supIm.slotRetSymTypes[slIdx])) ? m_symTypes.substitute(supIm.slotRetSymTypes[slIdx], supSubst) : independentConcreteSym(s.returnType);
                    im.slotParamSymTypes.push_back(std::move(pSyms));
                    im.slotRetSymTypes.push_back(rSym);
                } else {
                    auto& dstSlot = im.slots[static_cast<size_t>(exIdx)];
                    dstSlot.isOperator |= s.isOperator;
                    mergeAccessContracts(dstSlot.access, s.access);
                    if (dstSlot.isSuspend != s.isSuspend)
                        diagError(im.sourceFile, ast.loc, "incompatible inherited suspend contracts for '" + s.name + "'");
                    if (s.kind == InterfaceSlotSpec::Kind::PropGet && m_types.isValid(dstSlot.returnType) && m_types.isValid(s.returnType) && dstSlot.returnType != s.returnType) {
                        interfaceContractError(iid, im.sourceFile, ast.loc, "incompatible inherited property types for '" + s.name + "': '" + m_types.nameOf(dstSlot.returnType) + "' and '" + m_types.nameOf(s.returnType) + "'");
                    }
                    if (s.kind == InterfaceSlotSpec::Kind::Method) {
                        mergeInterfaceContract(iid, im.sourceFile, ast.loc, dstSlot.returnType, dstSlot.argumentDefaults, s);
                        const auto* prior = slotMethod(dstSlot);
                        const auto* incoming = slotMethod(s);
                        if (prior && incoming && !prior->matchesVararg(*incoming))
                            diagError(im.sourceFile, ast.loc, "incompatible inherited vararg contracts for '" + s.name + "'");
                    }
                    for (uint32_t dfid : s.inheritedDefaults) {
                        addUniqueFnId(dstSlot.inheritedDefaults, dfid);
                    }
                    if (dstSlot.inheritedDefaults.size() == 1) {
                        dstSlot.hasDefault = true;
                        dstSlot.defaultFuncId = dstSlot.inheritedDefaults[0];
                    } else if (dstSlot.inheritedDefaults.size() > 1) {
                        dstSlot.hasDefault = false;
                        dstSlot.defaultFuncId = INVALID_LIR_ID;
                    }
                }
            }
        }

        // 默认成员以接口自身的形参书写，其符号签名供调用点替换，也供检查默认体时使用
        const SymTypeId ifaceSelfSym = m_symTypeActive ? makeOwnerSelfSymType(iid, ast) : INVALID_SYM_TYPE_ID;
        auto declareDefaultSyms = [&](FuncSig& sig, const std::vector<SymTypeId>& paramSyms, SymTypeId retSym) {
            if (m_symTypeActive) {
                sig.ownerSymType = ifaceSelfSym;
                sig.paramSymTypes = {ifaceSelfSym};
                sig.paramSymTypes.insert(sig.paramSymTypes.end(), paramSyms.begin(), paramSyms.end());
                sig.returnSymType = retSym;
            }
        };
        auto registerIfaceDefaultFunc = [&](FuncSig sig, HirFunction hf) -> uint32_t {
            if (m_symTypeActive) {
                fillFuncLogicalKeysFromSym(hf, sig.paramSymTypes, sig.returnSymType, false);
            }
            uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
            sig.id = id;
            sig.ownerModule = im.ownerModule;
            sig.ownerNamespace = im.ownerNamespace;
            sig.ownerFileId = im.ownerFileId;
            sig.isDep = im.isDep;
            hf.id = id;
            hf.ownerNamespace = im.ownerNamespace;
            m_funcSigs.push_back(std::move(sig));
            mod.functions.push_back(std::move(hf));
            return id;
        };

        for (const auto& f : ast.bodyFields) {
            rejectAlignAnnotation(f.annotations, im.sourceFile);
            rejectInteropAnnotations(f.annotations, im.sourceFile);
            if (f.initExpr != nullptr) {
                diagError(im.sourceFile, f.loc, "interface property '" + f.name + "' cannot have an initializer");
            }
            if (f.delegateExpr != nullptr) {
                diagError(im.sourceFile, f.loc, "interface property '" + f.name + "' cannot use delegation 'by'");
            }
            if (!f.hasTypeAnnot) {
                diagError(im.sourceFile, f.loc, "interface property '" + f.name + "' must declare an explicit type");
            }
            TypeId pt = f.hasTypeAnnot ? resolveTypeName(f.typeAnnot, im.sourceFile) : m_types.invalidType();
            SymTypeId ptSym = (f.hasTypeAnnot && m_symTypeActive) ? resolveSymTypeName(f.typeAnnot, im.sourceFile) : concreteSym(pt);
            PropMeta pm;
            pm.name = f.name;
            pm.loc = f.loc;
            pm.visibility = f.visibility;
            pm.isPublishedApi = hasPublishedApiAnnotation(f.annotations, f.visibility, im.sourceFile);
            pm.setterVisibility = f.setter.present ? f.setter.visibility : f.visibility;
            pm.setterPublishedApi = (pm.setterVisibility == AstVisibility::Internal && pm.isPublishedApi);
            pm.isVal = f.isVal;
            pm.isOverride = f.isOverride;
            pm.type = pt;
            pm.symType = ptSym;
            pm.hasBackingField = false;
            pm.astField = &f;
            pm.declaringInterface = iid;
            pm.setterInterface = iid;
            const AccessContract ownGetAccess = makeAccessContract(pm.visibility, iid, im.ownerModule, pm.isPublishedApi);
            int32_t getIdx = findSlotIn(im.slots, InterfaceSlotSpec::Kind::PropGet, f.name, {});
            if (getIdx < 0) {
                getIdx = static_cast<int32_t>(im.slots.size());
                InterfaceSlotSpec spec{InterfaceSlotSpec::Kind::PropGet, f.name, iid, {}, pt, static_cast<uint32_t>(getIdx)};
                spec.access = ownGetAccess;
                im.slots.push_back(std::move(spec));
                im.slotParamSymTypes.push_back({});
                im.slotRetSymTypes.push_back(ptSym);
            } else {
                auto& existing = im.slots[static_cast<size_t>(getIdx)];
                if (existing.declaringInterface != iid) {
                    if (m_types.isValid(pt) && m_types.isValid(existing.returnType) && pt != existing.returnType) {
                        interfaceContractError(iid, im.sourceFile, f.loc, "type of overriding property '" + f.name + "' does not match interface '" + m_types.nameOf(existing.declaringInterface) + "'");
                    }
                    checkOverrideAccess(iid, im.sourceFile, f.loc, "property", f.name, existing.access, ownGetAccess);
                    if (accessContractCovers(ownGetAccess, existing.access)) {
                        existing.access = ownGetAccess;
                    } else {
                        mergeAccessContracts(existing.access, ownGetAccess);
                    }
                }
            }
            if (f.isVal && std::ranges::any_of(im.slots, [&](const InterfaceSlotSpec& s) { return s.kind == InterfaceSlotSpec::Kind::PropSet && s.name == f.name && s.declaringInterface != iid; })) {
                interfaceContractError(iid, im.sourceFile, f.loc, "interface 'var' property '" + f.name + "' cannot be overridden by 'val'");
            }
            pm.slotIdxGet = static_cast<uint32_t>(getIdx);
            im.slots[getIdx].declaringInterface = iid;
            im.slots[getIdx].declarationSlot = pm.slotIdxGet;
            im.slotRetSymTypes[getIdx] = ptSym;
            if (f.getter.present && (f.getter.body != nullptr || (im.isDep && f.getter.hasStrippedBody))) {
                FuncSig gsig;
                gsig.name = m_types.get(iid).mangleName + ".<get-" + f.name + ">$default";
                gsig.sourceFile = im.sourceFile;
                gsig.visibility = pm.visibility;
                gsig.isPublishedApi = pm.isPublishedApi;
                gsig.isClassMethod = true;
                gsig.ownerStructType = iid;
                gsig.loc = f.getter.loc;
                gsig.paramNames = {"this"};
                gsig.paramTypes = {iid};
                gsig.paramDefaults = {nullptr};
                gsig.returnType = pt;
                gsig.returnTypeKnown = m_types.isValid(pt);
                declareDefaultSyms(gsig, {}, ptSym);
                HirFunction ghf;
                ghf.loc = f.getter.loc;
                ghf.sourceFile = im.sourceFile;
                ghf.name = gsig.name;
                ghf.isExprBody = f.getter.isExprBody;
                ghf.isClassMethod = true;
                ghf.ownerStructType = iid;
                ghf.params = {HirParam{0u, f.getter.loc, "this", iid}};
                ghf.returnType = pt;
                uint32_t gid = registerIfaceDefaultFunc(std::move(gsig), std::move(ghf));
                pm.hasDefaultGetter = true;
                pm.defaultGetterFuncId = gid;
                auto& gSlot = im.slots[static_cast<size_t>(getIdx)];
                gSlot.hasDefault = true;
                gSlot.defaultFuncId = gid;
                gSlot.inheritedDefaults = {gid};
            }
            if (!f.isVal) {
                std::vector<TypeId> setParams = {pt};
                int32_t setIdx = -1;
                for (size_t si = 0; si < im.slots.size(); ++si) {
                    if (im.slots[si].kind == InterfaceSlotSpec::Kind::PropSet && im.slots[si].name == f.name) {
                        setIdx = static_cast<int32_t>(si);
                        break;
                    }
                }
                const AccessContract ownSetAccess = makeAccessContract(pm.setterVisibility, iid, im.ownerModule, pm.setterPublishedApi);
                if (setIdx < 0) {
                    setIdx = static_cast<int32_t>(im.slots.size());
                    InterfaceSlotSpec spec{InterfaceSlotSpec::Kind::PropSet, f.name, iid, setParams, m_types.unitType(), static_cast<uint32_t>(setIdx)};
                    spec.access = ownSetAccess;
                    im.slots.push_back(std::move(spec));
                    im.slotParamSymTypes.push_back({ptSym});
                    im.slotRetSymTypes.push_back(concreteSym(m_types.unitType()));
                } else {
                    auto& existing = im.slots[static_cast<size_t>(setIdx)];
                    if (existing.declaringInterface != iid) {
                        const SourceLoc setLoc = f.setter.present ? f.setter.loc : f.loc;
                        checkOverrideAccess(iid, im.sourceFile, setLoc, "property setter", f.name, existing.access, ownSetAccess);
                        if (accessContractCovers(ownSetAccess, existing.access)) {
                            existing.access = ownSetAccess;
                        } else {
                            mergeAccessContracts(existing.access, ownSetAccess);
                        }
                    }
                }
                pm.slotIdxSet = static_cast<uint32_t>(setIdx);
                im.slots[setIdx].declaringInterface = iid;
                im.slots[setIdx].declarationSlot = pm.slotIdxSet;
                im.slotParamSymTypes[setIdx] = {ptSym};
                if (f.setter.present && (f.setter.body != nullptr || (im.isDep && f.setter.hasStrippedBody))) {
                    std::string pName = f.setter.paramName.empty() ? "value" : f.setter.paramName;
                    FuncSig ssig;
                    ssig.name = m_types.get(iid).mangleName + ".<set-" + f.name + ">$default";
                    ssig.sourceFile = im.sourceFile;
                    ssig.visibility = pm.setterVisibility;
                    ssig.isPublishedApi = (pm.setterVisibility == AstVisibility::Internal && pm.isPublishedApi);
                    ssig.isClassMethod = true;
                    ssig.ownerStructType = iid;
                    ssig.loc = f.setter.loc;
                    ssig.paramNames = {"this", pName};
                    ssig.paramTypes = {iid, pt};
                    ssig.paramDefaults = {nullptr, nullptr};
                    ssig.returnType = m_types.unitType();
                    ssig.returnTypeKnown = true;
                    declareDefaultSyms(ssig, {ptSym}, concreteSym(m_types.unitType()));
                    HirFunction shf;
                    shf.loc = f.setter.loc;
                    shf.sourceFile = im.sourceFile;
                    shf.name = ssig.name;
                    shf.isClassMethod = true;
                    shf.ownerStructType = iid;
                    shf.params = {HirParam{0u, f.setter.loc, "this", iid}, HirParam{1u, f.setter.loc, pName, pt}};
                    shf.returnType = m_types.unitType();
                    uint32_t sid = registerIfaceDefaultFunc(std::move(ssig), std::move(shf));
                    pm.hasDefaultSetter = true;
                    pm.defaultSetterFuncId = sid;
                    auto& sSlot = im.slots[static_cast<size_t>(setIdx)];
                    sSlot.hasDefault = true;
                    sSlot.defaultFuncId = sid;
                    sSlot.inheritedDefaults = {sid};
                }
            }
            im.abstractProps[f.name] = pm;
            im.propOrder.push_back(f.name);
        }

        for (const auto& m : ast.methods) {
            rejectAlignAnnotation(m.annotations, im.sourceFile);
            rejectInteropAnnotations(m.annotations, im.sourceFile);
            InterfaceMethodSig ms;
            ms.name = m.name;
            ms.loc = m.loc;
            ms.declaringInterface = iid;
            ms.isOverride = m.isOverride;
            ms.isInfix = m.isInfix;
            ms.isSuspend = m.isSuspend;
            ms.astDecl = &m;
            std::vector<SymTypeId> msParamSyms;
            for (size_t pi = 0; pi < m.params.size(); ++pi) {
                const auto& p = m.params[pi];
                rejectAlignAnnotation(p.annotations, im.sourceFile);
                ms.paramNames.push_back(p.name);
                TypeId pTid = resolveTypeName(p.type, im.sourceFile);
                SymTypeId pSym = m_symTypeActive ? resolveSymTypeName(p.type, im.sourceFile) : concreteSym(pTid);
                if (p.isVararg)
                    pTid = bindVararg(m, pi, im.sourceFile, pTid, 0u, ms.varargParamIndex, ms.varargElemType, &pSym);
                ms.paramTypes.push_back(pTid);
                msParamSyms.push_back(pSym);
                ms.paramDefaults.push_back(p.defaultValue.get());
            }
            if (m.isSuspend && m.name == "equals" && ms.paramTypes.size() == 1 && ms.paramTypes[0] == iid) {
                const char* message = "object protocol method 'equals' cannot be marked 'suspend'";
                if (m_defaultDiagnostics && !im.isDep && ((m_inspectingType && m_inspectingType == im.astDecl) || m_inspectingOwner == iid))
                    m_defaultDiagnostics->error(im.sourceFile, m.loc, message, DiagnosticKind::SuspendBoundary);
                else
                    diagError(im.sourceFile, m.loc, message);
            }
            ms.returnType = m.hasReturnType ? resolveTypeName(m.returnType, im.sourceFile) : (!m.strippedInferredReturnSig.empty() ? resolveLogicalTypeSignature(m.strippedInferredReturnSig, im.sourceFile) : m_types.unitType());
            SymTypeId msRetSym = (m.hasReturnType && m_symTypeActive) ? resolveSymTypeName(m.returnType, im.sourceFile) : independentConcreteSym(ms.returnType);
            int32_t mIdx = findSlotIn(im.slots, InterfaceSlotSpec::Kind::Method, m.name, ms.paramTypes);
            const bool inferOverride = mIdx >= 0 && m.isExprBody && !m.hasReturnType && m.strippedInferredReturnSig.empty();
            const bool methodPublished = hasPublishedApiAnnotation(m.annotations, m.visibility, im.sourceFile);
            const AccessContract ownMethodAccess = makeAccessContract(m.visibility, iid, im.ownerModule, methodPublished);
            if (mIdx >= 0) {
                const auto& slot = im.slots[static_cast<size_t>(mIdx)];
                const auto* inherited = slotMethod(slot);
                if (slot.declaringInterface == iid) {
                    interfaceContractError(iid, im.sourceFile, m.loc, "conflicting overloads for interface method '" + m.name + "'");
                    continue;
                }
                if (inferOverride) {
                    // 先沿用父槽供后续声明解析，默认体推断完成后再按同一判据核对
                    ms.returnType = slot.returnType;
                    msRetSym = im.slotRetSymTypes[mIdx];
                } else {
                    checkOverrideReturn(iid, im.sourceFile, m, slot.returnType, ms.returnType);
                }
                checkOverrideDefaults(iid, im.sourceFile, m);
                checkOverrideAccess(iid, im.sourceFile, m.loc, "method", m.name, slot.access, ownMethodAccess);
                if (inherited && !inherited->matchesVararg(ms))
                    diagError(im.sourceFile, m.loc, "method '" + m.name + "' must preserve the vararg position and element type of the interface method");
            } else if (m.isOverride && (ms.varargParamIndex >= 0 || std::ranges::any_of(im.slots, [&](const auto& slot) {
                                            if (slot.kind != InterfaceSlotSpec::Kind::Method || slot.name != m.name)
                                                return false;
                                            const auto* inherited = slotMethod(slot);
                                            return inherited && inherited->varargParamIndex >= 0;
                                        }))) {
                diagError(im.sourceFile, m.loc, "method '" + m.name + "' overrides nothing; check the vararg position and element type");
            } else if (m.isOverride) {
                interfaceContractError(iid, im.sourceFile, m.loc, "method '" + m.name + "' overrides nothing");
            }
            if (mIdx >= 0 && im.slots[static_cast<size_t>(mIdx)].isSuspend != m.isSuspend) {
                diagError(im.sourceFile, m.loc,
                          std::string(m.isSuspend ? "suspend method '" : "non-suspend method '") + m.name + "' conflicts with inherited " + (im.slots[static_cast<size_t>(mIdx)].isSuspend ? "suspend" : "non-suspend") + " interface slot");
            }
            if (mIdx < 0) {
                mIdx = static_cast<int32_t>(im.slots.size());
                InterfaceSlotSpec spec;
                spec.kind = InterfaceSlotSpec::Kind::Method;
                spec.name = m.name;
                spec.declaringInterface = iid;
                spec.paramTypes = ms.paramTypes;
                spec.returnType = ms.returnType;
                spec.slotIdx = static_cast<uint32_t>(mIdx);
                spec.isSuspend = m.isSuspend;
                spec.access = ownMethodAccess;
                if (hasDefault(m)) {
                    spec.argumentDefaults.resize(m.params.size());
                    for (size_t pi = 0; pi < m.params.size(); ++pi)
                        if (m.params[pi].defaultValue)
                            spec.argumentDefaults[pi] = {iid, spec.slotIdx};
                }
                im.slots.push_back(std::move(spec));
                im.slotParamSymTypes.push_back(msParamSyms);
                im.slotRetSymTypes.push_back(msRetSym);
            } else if (accessContractCovers(ownMethodAccess, im.slots[mIdx].access)) {
                im.slots[mIdx].access = ownMethodAccess;
            } else {
                mergeAccessContracts(im.slots[mIdx].access, ownMethodAccess);
            }
            ms.slotIdx = static_cast<uint32_t>(mIdx);
            im.slots[mIdx].declaringInterface = iid;
            im.slots[mIdx].declarationSlot = ms.slotIdx;
            im.slots[mIdx].isSuspend = m.isSuspend;
            im.slots[mIdx].isOperator |= m.isOperator;
            ms.isOperator = im.slots[mIdx].isOperator;
            im.slotParamSymTypes[mIdx] = msParamSyms;
            im.slotRetSymTypes[mIdx] = msRetSym;
            if (m.body != nullptr || (im.isDep && m.hasStrippedDefaultBody)) {
                FuncSig dsig;
                dsig.name = m_types.get(iid).mangleName + "." + m.name + "$default";
                dsig.sourceFile = im.sourceFile;
                dsig.visibility = m.visibility;
                dsig.isPublishedApi = (m.visibility == AstVisibility::Internal && methodPublished);
                dsig.isOperator = ms.isOperator;
                dsig.isInfix = m.isInfix;
                dsig.isSuspend = m.isSuspend;
                ms.applyVararg(dsig);
                dsig.isClassMethod = true;
                dsig.ownerStructType = iid;
                dsig.loc = m.loc;
                dsig.astDecl = &m;
                dsig.paramNames.push_back("this");
                dsig.paramTypes.push_back(iid);
                dsig.paramDefaults.push_back(nullptr);
                HirFunction dhf;
                dhf.loc = m.loc;
                dhf.sourceFile = im.sourceFile;
                dhf.name = dsig.name;
                dhf.isExprBody = m.isExprBody;
                dhf.isSuspend = m.isSuspend;
                dhf.isClassMethod = true;
                dhf.ownerStructType = iid;
                dhf.params.push_back(HirParam{0u, m.loc, "this", iid});
                for (size_t pi = 0; pi < m.params.size(); ++pi) {
                    dsig.paramNames.push_back(m.params[pi].name);
                    dsig.paramTypes.push_back(ms.paramTypes[pi]);
                    dsig.paramDefaults.push_back(m.params[pi].defaultValue.get());
                    dhf.params.push_back(HirParam{static_cast<uint32_t>(pi + 1u), m.params[pi].loc, m.params[pi].name, ms.paramTypes[pi]});
                }
                dsig.returnType = ms.returnType;
                if (inferOverride)
                    dsig.pendingOverrideReturn = ms.returnType;
                dsig.returnTypeKnown = m.hasReturnType || !m.strippedInferredReturnSig.empty() || !m.isExprBody;
                declareDefaultSyms(dsig, msParamSyms, msRetSym);
                dhf.returnType = ms.returnType;
                uint32_t did = registerIfaceDefaultFunc(std::move(dsig), std::move(dhf));
                ms.hasDefault = true;
                ms.defaultFuncId = did;
                auto& mSlot = im.slots[static_cast<size_t>(mIdx)];
                mSlot.hasDefault = true;
                mSlot.defaultFuncId = did;
                mSlot.inheritedDefaults = {did};
            }
            im.abstractMethods.push_back(std::move(ms));
        }

        if (im.isFunInterface) {
            size_t totalAbsMethods = 0;
            size_t totalAbsProps = 0;
            for (const auto& sl : im.slots) {
                if (!sl.inheritedDefaults.empty()) {
                    continue;
                }
                if (sl.kind == InterfaceSlotSpec::Kind::Method) {
                    ++totalAbsMethods;
                } else {
                    ++totalAbsProps;
                }
            }
            if (totalAbsProps > 0 || totalAbsMethods != 1) {
                diagError(im.sourceFile, ast.loc, "'fun interface' '" + m_types.nameOf(iid) + "' must have exactly one abstract method and no abstract properties");
            }
        }
        // 逻辑视图共享同一运行时接口身份。每个声明在槽位确定后一次性投影给 HIR
        auto& contracts = mod.interfaceSlots[m_types.get(iid).typeHash];
        contracts.resize(im.slots.size());
        for (const auto& slot : im.slots)
            contracts.at(slot.slotIdx) = {slot.isSuspend, 1u + static_cast<uint32_t>(slot.paramTypes.size())};
        im.resolving = false;
        im.resolved = true;
    }

    // 解析具体类型实现的接口列表并校验 sealed / fun 限制
    for (size_t tidx = 0; tidx < m_typeOrder.size(); ++tidx) {
        TypeId tid = m_typeOrder[tidx];
        auto& meta = m_structs[tid];
        if (meta.resolved) {
            continue;
        }
        meta.resolved = true;
        if (meta.astDecl->superInterfaces.empty()) {
            continue;
        }
        std::vector<TypeId> ifaces;
        std::vector<SymTypeId> ifaceSyms;
        auto addUnique = [&](TypeId x) {
            for (TypeId e : ifaces) {
                if (e == x) {
                    return;
                }
            }
            ifaces.push_back(x);
        };
        auto addUniqueSym = [&](SymTypeId s) {
            if (!m_symTypes.isValid(s)) {
                return;
            }
            for (SymTypeId e : ifaceSyms) {
                if (e == s) {
                    return;
                }
            }
            ifaceSyms.push_back(s);
        };
        DeclarationScope scope(*this, m_types.get(tid).isLocal || m_types.get(tid).isAnonymous, !meta.typeParamBindings.empty(), false);
        m_typeParamStack.push_back(GenericTypeArgScope{meta.typeParamBindings});
        const SymEnvironment symEnv = enterOwnerSymEnvironment(meta.astDecl, meta.sourceFile, tid);
        for (size_t si = 0; si < meta.astDecl->superInterfaces.size(); ++si) {
            const auto& supTn = meta.astDecl->superInterfaces[si];
            const AstExpr* delExpr = (si < meta.astDecl->superDelegates.size()) ? meta.astDecl->superDelegates[si].get() : nullptr;
            const bool hasStrippedSupDel = meta.isDep && si < meta.astDecl->hasStrippedSuperDelegates.size() && meta.astDecl->hasStrippedSuperDelegates[si] != 0u;
            TypeId supId = resolveTypeName(supTn, meta.sourceFile);
            if (!m_types.isValid(supId)) {
                continue;
            }
            if (m_types.get(supId).kind != TypeKind::Interface) {
                diagError(meta.sourceFile, supTn.loc, "classes and structs cannot inherit from '" + m_types.nameOf(supId) + "'; only interfaces are supported");
                continue;
            }
            if (std::ranges::find(meta.directInterfaces, supId) == meta.directInterfaces.end())
                meta.directInterfaces.push_back(supId);
            SymTypeId supSym = m_symTypeActive ? resolveSymTypeName(supTn, meta.sourceFile) : concreteSym(supId);
            addUniqueSym(supSym);
            const auto& supIm = m_interfaces[supId];
            if (meta.declKind == AstTypeDeclKind::Struct || meta.declKind == AstTypeDeclKind::Enum) {
                if (delExpr != nullptr) {
                    diagError(meta.sourceFile, delExpr->loc, std::string(meta.declKind == AstTypeDeclKind::Enum ? "enum '" : "struct '") + m_types.nameOf(tid) + "' does not support interface delegation 'by'");
                }
                if (supIm.isSealed || supIm.isFunInterface) {
                    diagError(meta.sourceFile, supTn.loc, std::string(meta.declKind == AstTypeDeclKind::Enum ? "enum '" : "struct '") + m_types.nameOf(tid) + "' cannot implement sealed or fun interface '" + m_types.nameOf(supId) + "'");
                }
            } else if (meta.astDecl->isAnonymous && supIm.isSealed) {
                diagError(meta.sourceFile, supTn.loc, "anonymous object cannot implement sealed interface '" + m_types.nameOf(supId) + "'");
            } else {
                checkSealedParent(supId, meta.ownerModule, meta.sourceFile, supTn.loc);
            }
            if ((delExpr != nullptr || hasStrippedSupDel) && meta.declKind != AstTypeDeclKind::Struct && meta.declKind != AstTypeDeclKind::Enum) {
                StructMeta::ClassDelegateInfo cdi;
                cdi.ifaceType = supId;
                cdi.ifaceSym = supSym;
                cdi.expr = delExpr;
                cdi.loc = (delExpr != nullptr) ? delExpr->loc : supTn.loc;
                meta.classDelegates.push_back(cdi);
            }
            if (meta.declKind != AstTypeDeclKind::Struct && meta.declKind != AstTypeDeclKind::Enum && !meta.astDecl->isAnonymous) {
                auto& implList = m_interfaces[supId].directImplementors;
                bool seenImpl = false;
                for (TypeId prev : implList) {
                    if (prev == tid) {
                        seenImpl = true;
                        break;
                    }
                }
                if (!seenImpl) {
                    implList.push_back(tid);
                }
                // 局部密封接口不在模块类型路径表中，登记直接实现者时补充声明边
                if (supIm.isSealed && supIm.astDecl && meta.astDecl && !m_sealedHashes.contains(supIm.astDecl)) {
                    auto& edges = m_sealedChildren[supIm.astDecl];
                    if (std::ranges::none_of(edges, [&](const SealedEdge& e) { return e.child == meta.astDecl; }))
                        edges.push_back(SealedEdge{meta.astDecl, {}, {}});
                }
            }
            addUnique(supId);
            const SymTypeSubst supSubst(symDeclOfType(supId), m_symTypes.get(supSym).args);
            for (SymTypeId outerSup : supIm.superIfaceSymTypes) {
                addUniqueSym(m_symTypes.substitute(outerSup, supSubst));
            }
            for (TypeId ts : supIm.allSupers) {
                addUnique(ts);
            }
        }
        meta.superIfaceSymTypes = std::move(ifaceSyms);
        // B3-5 第 4 条：同一泛型接口不能以不同实参多次实现（含经父接口间接实现）
        {
            std::unordered_map<std::string, TypeId> seenGenericIfaces;
            for (TypeId iid : ifaces) {
                const TypeInfo& iti = m_types.get(iid);
                if (iti.genericBaseName.empty()) {
                    continue;
                }
                auto git = seenGenericIfaces.find(iti.genericBaseName);
                if (git != seenGenericIfaces.end() && git->second != iid) {
                    diagError(meta.sourceFile, meta.astDecl->loc,
                              "type '" + m_types.nameOf(tid) + "' cannot implement generic interface '" + iti.genericBaseName + "' multiple times with different type arguments ('" + m_types.nameOf(git->second) + "' and '" +
                                  m_types.nameOf(iid) + "')");
                } else {
                    seenGenericIfaces[iti.genericBaseName] = iid;
                }
            }
        }
        m_types.setTypeInterfaces(tid, std::move(ifaces));
    }
    resolveSealedHierarchy();
}

void TypeChecker::registerTypeMembers(TypeId tid, HirModule& mod) {
    auto& meta = m_structs[tid];
    const auto& st = *meta.astDecl;
    const std::string& file = meta.sourceFile;
    struct ScopedTypeCtx {
        TypeChecker& tc;
        TypeId savedStructType;
        std::string savedFile;
        ScopedTypeCtx(TypeChecker& t, TypeId curTid, const std::string& curFile) : tc(t), savedStructType(t.m_state.currentStructType), savedFile(t.m_currentFile) {
            tc.m_state.currentStructType = curTid;
            tc.m_currentFile = curFile;
        }
        ~ScopedTypeCtx() {
            tc.m_state.currentStructType = savedStructType;
            tc.m_currentFile = std::move(savedFile);
        }
    } scopedCtx(*this, tid, file);
    bool isClass = (m_types.get(tid).kind == TypeKind::Class);
    bool isEnum = (m_types.get(tid).kind == TypeKind::Enum);

    const bool ownerSymActive = m_symTypeActive || !st.typeParams.empty();
    const SymTypeId ownerSelfSym = ownerSymActive ? makeOwnerSelfSymType(tid, st) : INVALID_SYM_TYPE_ID;
    auto registerFuncSig = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        sig.ownerModule = meta.ownerModule;
        sig.ownerNamespace = meta.ownerNamespace;
        sig.ownerFileId = meta.ownerFileId;
        if (meta.isDep) {
            sig.isDep = true;
        }
        hf.id = id;
        hf.ownerNamespace = meta.ownerNamespace;
        if (ownerSymActive) {
            fillFuncLogicalKeysFromSym(hf, sig.paramSymTypes, sig.returnSymType, false);
        }
        m_funcSigs.push_back(std::move(sig));
        mod.functions.push_back(std::move(hf));
        return id;
    };

    if (isEnum) {
        if (!st.primaryParams.empty() || st.hasPrimaryCtor) {
            diagError(file, st.loc, "'enum' cannot have a primary constructor");
        }
        if (!st.secondaryCtors.empty()) {
            diagError(file, st.secondaryCtors[0].loc, "'enum' cannot have secondary constructors");
        }
        if (!st.initBlocks.empty()) {
            diagError(file, st.initBlocks[0]->loc, "'enum' cannot have 'init' blocks");
        }
        std::vector<EnumVariantLayoutInfo> variantLayouts;
        variantLayouts.reserve(st.enumVariants.size());
        for (size_t vi = 0; vi < st.enumVariants.size(); ++vi) {
            const auto& av = st.enumVariants[vi];
            if (meta.enumVariantByName.find(av.name) != meta.enumVariantByName.end()) {
                diagError(file, av.loc, "duplicate enum variant '" + av.name + "' in '" + m_types.nameOf(tid) + "'");
                continue;
            }
            if (av.name == "name" || av.name == "ordinal") {
                diagError(file, av.loc, "enum variant cannot be named '" + av.name + "'");
            }
            EnumVariantMeta vm;
            vm.ordinal = static_cast<uint32_t>(variantLayouts.size());
            vm.name = av.name;
            vm.loc = av.loc;
            vm.hasPayload = !av.params.empty();

            EnumVariantLayoutInfo vlay;
            vlay.name = av.name;
            vlay.ordinal = vm.ordinal;
            std::unordered_map<std::string, bool> seenVarField;
            for (size_t fi = 0; fi < av.params.size(); ++fi) {
                const auto& vp = av.params[fi];
                rejectAlignAnnotation(vp.annotations, file);
                if (vp.hasValVar && !vp.isVal) {
                    diagError(file, vp.loc, "enum variant field '" + vp.name + "' must be immutable ('val')");
                }
                if (vp.name == "name" || vp.name == "ordinal") {
                    diagError(file, vp.loc, "enum variant field cannot be named '" + vp.name + "' (conflicts with built-in enum property)");
                }
                if (seenVarField.find(vp.name) != seenVarField.end()) {
                    diagError(file, vp.loc, "duplicate field '" + vp.name + "' in enum variant '" + av.name + "'");
                    continue;
                }
                seenVarField[vp.name] = true;
                TypeId ft = resolveTypeName(vp.type, file);
                SymTypeId ftSym = ownerSymActive ? resolveSymTypeName(vp.type, file) : concreteSym(ft);
                vm.fieldNames.push_back(vp.name);
                vm.fieldTypes.push_back(ft);
                vm.variantFieldIndices.push_back(static_cast<uint32_t>(vlay.fields.size()));
                vm.physicalFieldIndices.push_back(0u);
                EnumVariantFieldInfo vfi;
                vfi.name = vp.name;
                vfi.type = ft;
                vlay.fields.push_back(std::move(vfi));
                if (meta.enumVariantFieldSymTypes.size() <= vm.ordinal) {
                    meta.enumVariantFieldSymTypes.resize(static_cast<size_t>(vm.ordinal) + 1u);
                }
                meta.enumVariantFieldSymTypes[vm.ordinal].push_back(ftSym);
            }
            meta.enumVariantByName.emplace(av.name, vm.ordinal);
            meta.enumVariants.push_back(std::move(vm));
            variantLayouts.push_back(std::move(vlay));
        }
        m_types.finalizeEnumLayout(tid, std::move(variantLayouts));
        const auto& finalizedVars = m_types.get(tid).enumVariants;
        for (size_t vi = 0; vi < meta.enumVariants.size() && vi < finalizedVars.size(); ++vi) {
            for (size_t fi = 0; fi < meta.enumVariants[vi].physicalFieldIndices.size() && fi < finalizedVars[vi].fields.size(); ++fi) {
                meta.enumVariants[vi].physicalFieldIndices[fi] = finalizedVars[vi].fields[fi].physicalFieldIndex;
            }
        }
    }

    if (st.isData) {
        if (!st.hasPrimaryCtor || st.primaryParams.empty()) {
            diagError(file, st.loc, std::string("'data ") + (isClass ? "class" : "struct") + "' must have at least one primary constructor parameter");
        }
        for (const auto& pp : st.primaryParams) {
            if (!pp.hasValVar) {
                diagError(file, pp.loc, std::string("primary constructor parameters of 'data ") + (isClass ? "class" : "struct") + "' must be marked 'val' or 'var'");
            }
        }
    }

    std::vector<StructFieldInfo> fields;
    std::unordered_map<std::string, uint32_t> seenNames;
    meta.primaryParamCount = st.primaryParams.size();

    for (const auto& pp : st.primaryParams) {
        rejectInteropAnnotations(pp.annotations, file);
        TypeId pt = resolveTypeName(pp.type, file);
        SymTypeId ptSym = ownerSymActive ? resolveSymTypeName(pp.type, file) : concreteSym(pt);
        if (pp.isOverride && !isClass) {
            diagError(file, pp.loc, "'override' is not allowed on struct primary constructor parameters");
        }
        if (pp.hasValVar) {
            if (seenNames.find(pp.name) != seenNames.end()) {
                diagError(file, pp.loc, "duplicate field '" + pp.name + "' in type '" + m_types.nameOf(tid) + "'");
                meta.primaryParamIsField.push_back(false);
            } else {
                uint32_t fidx = static_cast<uint32_t>(fields.size());
                seenNames.emplace(pp.name, fidx);
                meta.fieldIndexByName.emplace(pp.name, fidx);
                uint32_t fAlign = parseAlignAnnotation(pp.annotations, file);
                fields.push_back(StructFieldInfo{pp.name, pt, 0u, fAlign, pp.isVal, true});
                meta.fieldSymTypes.push_back(ptSym);
                meta.primaryParamIsField.push_back(true);

                PropMeta pm;
                pm.name = pp.name;
                pm.loc = pp.loc;
                pm.visibility = pp.visibility;
                pm.setterVisibility = pp.visibility;
                pm.isPublishedApi = hasPublishedApiAnnotation(pp.annotations, pp.visibility, file);
                pm.isVal = pp.isVal;
                pm.isOverride = pp.isOverride;
                pm.hasBackingField = true;
                pm.physicalFieldIndex = fidx;
                pm.type = pt;
                pm.symType = ptSym;
                meta.props.emplace(pp.name, std::move(pm));
                meta.propOrder.push_back(pp.name);
            }
        } else {
            rejectAlignAnnotation(pp.annotations, file);
            meta.primaryParamIsField.push_back(false);
        }
    }

    for (const auto& bf : st.bodyFields) {
        rejectInteropAnnotations(bf.annotations, file);
        if (bf.hasReceiver) {
            TypeId recvT = resolveTypeName(bf.receiverType, file);
            TypeId propT = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, file) : m_types.invalidType();
            const SymTypeId recvSym = ownerSymActive ? resolveSymTypeName(bf.receiverType, file) : INVALID_SYM_TYPE_ID;
            const SymTypeId propSym = !ownerSymActive ? INVALID_SYM_TYPE_ID : bf.hasTypeAnnot ? resolveSymTypeName(bf.typeAnnot, file) : m_symTypes.unknown();
            if (!bf.hasTypeAnnot) {
                diagError(file, bf.loc, "extension property '" + bf.name + "' must declare an explicit type");
            }
            const bool hasGetBody = (bf.getter.body != nullptr) || (meta.isDep && bf.getter.hasStrippedBody);
            const bool hasSetBody = (bf.setter.body != nullptr) || (meta.isDep && bf.setter.hasStrippedBody);
            if (!bf.getter.present || !hasGetBody) {
                diagError(file, bf.loc, "extension property '" + bf.name + "' must define a 'get()' accessor");
            }
            if (!bf.isVal && (!bf.setter.present || !hasSetBody)) {
                diagError(file, bf.loc, "mutable extension property '" + bf.name + "' must define a 'set(...)' accessor");
            }
            ExtensionPropMeta epm;
            epm.name = bf.name;
            epm.loc = bf.loc;
            epm.sourceFile = file;
            epm.visibility = bf.visibility;
            epm.isVal = bf.isVal;
            epm.ownerStructType = tid;
            epm.ownerModule = meta.ownerModule;
            epm.isPublishedApi = hasPublishedApiAnnotation(bf.annotations, bf.visibility, file);
            epm.receiverType = recvT;
            epm.propType = propT;
            epm.setterVisibility = bf.setter.present ? bf.setter.visibility : bf.visibility;
            epm.astField = &bf;
            if (bf.getter.present && hasGetBody) {
                FuncSig gsig;
                gsig.name = m_types.get(tid).mangleName + ".<mext_get-" + bf.name + ">";
                gsig.sourceFile = file;
                gsig.visibility = bf.visibility;
                gsig.isClassMethod = isClass;
                gsig.isStructMethod = !isClass;
                gsig.isExtension = true;
                gsig.isMemberExtension = true;
                gsig.ownerStructType = tid;
                gsig.receiverType = recvT;
                gsig.loc = bf.getter.loc;
                gsig.paramNames = {"$dispatch_this", "this"};
                gsig.paramTypes = {tid, recvT};
                gsig.paramDefaults = {nullptr, nullptr};
                gsig.returnType = propT;
                gsig.returnTypeKnown = m_types.isValid(propT);
                if (ownerSymActive) {
                    gsig.ownerSymType = ownerSelfSym;
                    gsig.paramSymTypes = {ownerSelfSym, recvSym};
                    gsig.returnSymType = propSym;
                }
                HirFunction ghf;
                ghf.loc = bf.getter.loc;
                ghf.sourceFile = file;
                ghf.name = gsig.name;
                ghf.isExprBody = bf.getter.isExprBody;
                ghf.isClassMethod = isClass;
                ghf.isStructMethod = !isClass;
                ghf.ownerStructType = tid;
                ghf.params = {HirParam{0u, bf.getter.loc, "$dispatch_this", tid}, HirParam{1u, bf.getter.loc, "this", recvT}};
                ghf.returnType = propT;
                epm.getterFuncId = registerFuncSig(std::move(gsig), std::move(ghf));
                if (m_funcChecked.size() <= epm.getterFuncId) {
                    m_funcChecked.resize(epm.getterFuncId + 1, false);
                }
            }
            if (!bf.isVal && bf.setter.present && hasSetBody) {
                std::string pName = bf.setter.paramName.empty() ? "value" : bf.setter.paramName;
                FuncSig ssig;
                ssig.name = m_types.get(tid).mangleName + ".<mext_set-" + bf.name + ">";
                ssig.sourceFile = file;
                ssig.visibility = bf.setter.hasExplicitVis ? bf.setter.visibility : bf.visibility;
                ssig.isClassMethod = isClass;
                ssig.isStructMethod = !isClass;
                ssig.isExtension = true;
                ssig.isMemberExtension = true;
                ssig.ownerStructType = tid;
                ssig.receiverType = recvT;
                ssig.loc = bf.setter.loc;
                ssig.paramNames = {"$dispatch_this", "this", pName};
                ssig.paramTypes = {tid, recvT, propT};
                ssig.paramDefaults = {nullptr, nullptr, nullptr};
                ssig.returnType = m_types.unitType();
                ssig.returnTypeKnown = true;
                if (ownerSymActive) {
                    ssig.ownerSymType = ownerSelfSym;
                    ssig.paramSymTypes = {ownerSelfSym, recvSym, propSym};
                    ssig.returnSymType = concreteSym(m_types.unitType());
                }
                HirFunction shf;
                shf.loc = bf.setter.loc;
                shf.sourceFile = file;
                shf.name = ssig.name;
                shf.isExprBody = bf.setter.isExprBody;
                shf.isClassMethod = isClass;
                shf.isStructMethod = !isClass;
                shf.ownerStructType = tid;
                shf.params = {HirParam{0u, bf.setter.loc, "$dispatch_this", tid}, HirParam{1u, bf.setter.loc, "this", recvT}, HirParam{2u, bf.setter.loc, pName, propT}};
                shf.returnType = m_types.unitType();
                epm.setterFuncId = registerFuncSig(std::move(ssig), std::move(shf));
                if (m_funcChecked.size() <= epm.setterFuncId) {
                    m_funcChecked.resize(epm.setterFuncId + 1, false);
                }
            }
            meta.memberExtProps[bf.name].push_back(std::move(epm));
            continue;
        }
        if (seenNames.find(bf.name) != seenNames.end() || meta.props.find(bf.name) != meta.props.end()) {
            diagError(file, bf.loc, "duplicate property '" + bf.name + "' in type '" + m_types.nameOf(tid) + "'");
            continue;
        }
        TypeId ft = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, file) : m_types.invalidType();
        SymTypeId ftSym = (bf.hasTypeAnnot && ownerSymActive) ? resolveSymTypeName(bf.typeAnnot, file) : (bf.hasTypeAnnot ? concreteSym(ft) : INVALID_SYM_TYPE_ID);
        if (!bf.hasTypeAnnot && !bf.isConst && bf.initExpr) {
            ConstVal cv;
            if (evalConstExpr(*bf.initExpr, INVALID_TYPE_ID, cv, file)) {
                ft = cv.type;
                ftSym = concreteSym(ft);
            }
        }

        bool isObjOrComp = (st.kind == AstTypeDeclKind::Object || st.kind == AstTypeDeclKind::Companion);
        bool isDelegatedProp = (bf.delegateExpr != nullptr) || (meta.isDep && !bf.strippedDelegateTypeSig.empty());
        if (isDelegatedProp && !isClass) {
            diagError(file, bf.loc, isEnum ? "'enum' properties cannot use delegation 'by'" : "'struct' properties cannot use delegation 'by'");
        }
        bool hasCustomGet = bf.getter.present;
        bool hasCustomSet = bf.setter.present && (bf.setter.body != nullptr || (meta.isDep && bf.setter.hasStrippedBody));
        bool hasBacking = false;
        if (bf.precomputedBackingMode == 1u) {
            hasBacking = false;
        } else if (bf.precomputedBackingMode == 2u) {
            hasBacking = !bf.isConst && !isDelegatedProp;
        } else {
            hasBacking = !bf.isConst && !isDelegatedProp && ((bf.initExpr != nullptr) || (!hasCustomGet && !hasCustomSet) || exprUsesFieldKeyword(bf.getter.body.get()) || exprUsesFieldKeyword(bf.setter.body.get()));
        }

        if (bf.isConst) {
            if (!isObjOrComp) {
                diagError(file, bf.loc, "'const' is only allowed on top-level, 'object', or 'companion' 'val' declarations");
            }
            if (!bf.isVal) {
                diagError(file, bf.loc, "'const' can only modify 'val'");
            }
            if (bf.isOverride) {
                diagError(file, bf.loc, "'const val' cannot be marked 'override'");
            }
            if (bf.isLateinit) {
                diagError(file, bf.loc, "'lateinit' cannot be combined with 'const'");
            }
            if (isDelegatedProp || hasCustomGet || hasCustomSet) {
                diagError(file, bf.loc, "'const val' cannot have custom getter, setter, or delegate");
            }
            if (bf.initExpr == nullptr && bf.precomputedConst.kind == AstPrecomputedConst::Kind::None) {
                diagError(file, bf.loc, "'const val' must have a compile-time constant initializer");
            }
            rejectAlignAnnotation(bf.annotations, file);
            rejectInteropAnnotations(bf.annotations, file);
        }

        if (isEnum) {
            if (!bf.isVal || bf.isLateinit || hasBacking || hasCustomSet || !hasCustomGet || bf.initExpr != nullptr) {
                diagError(file, bf.loc, "'enum' only allows computed 'val' properties without backing fields");
            }
            if (bf.name == "name" || bf.name == "ordinal") {
                diagError(file, bf.loc, "enum property cannot shadow built-in property '" + bf.name + "'");
            }
        }

        if (bf.isLateinit) {
            if (!isClass) {
                diagError(file, bf.loc, "'lateinit' is not allowed on 'struct' or 'enum' properties");
            } else {
                if (bf.isVal) {
                    diagError(file, bf.loc, "'lateinit' modifier is allowed only on mutable 'var' properties");
                }
                if (bf.initExpr != nullptr) {
                    diagError(file, bf.loc, "'lateinit' property '" + bf.name + "' cannot have an initializer");
                }
                if (hasCustomGet || hasCustomSet) {
                    diagError(file, bf.loc, "'lateinit' property '" + bf.name + "' cannot have a custom getter or setter");
                }
                if (!bf.hasTypeAnnot) {
                    diagError(file, bf.loc, "'lateinit' property '" + bf.name + "' must declare an explicit type");
                } else if (m_types.isValid(ft)) {
                    if (m_types.isNullable(ft)) {
                        diagError(file, bf.loc, "'lateinit' modifier is not allowed on nullable type '" + m_types.nameOf(ft) + "'");
                    } else if (!m_types.isReference(ft) || ft == m_types.nothingType()) {
                        diagError(file, bf.loc, "'lateinit' modifier is not allowed on primitive or value type '" + m_types.nameOf(ft) + "'");
                    }
                }
            }
        }

        PropMeta pm;
        pm.name = bf.name;
        pm.loc = bf.loc;
        pm.visibility = bf.visibility;
        pm.setterVisibility = bf.setter.present ? bf.setter.visibility : bf.visibility;
        pm.isPublishedApi = hasPublishedApiAnnotation(bf.annotations, bf.visibility, file);
        pm.isVal = bf.isVal;
        pm.isConst = bf.isConst;
        pm.isOverride = bf.isOverride;
        pm.hasBackingField = hasBacking;
        pm.isLateinit = bf.isLateinit;
        pm.type = ft;
        pm.symType = ftSym;
        pm.hasCustomGetter = hasCustomGet;
        pm.hasCustomSetter = hasCustomSet;
        pm.isDelegated = isDelegatedProp;
        pm.astField = &bf;
        if (bf.isConst) {
            pm.constContractKey = "const:" + m_types.get(tid).mangleName + "." + bf.name;
        }

        if (hasBacking && !isEnum) {
            uint32_t fidx = static_cast<uint32_t>(fields.size());
            seenNames.emplace(bf.name, fidx);
            meta.fieldIndexByName.emplace(bf.name, fidx);
            uint32_t fAlign = parseAlignAnnotation(bf.annotations, file);
            fields.push_back(StructFieldInfo{bf.name, ft, 0u, fAlign, bf.isVal, false});
            meta.fieldSymTypes.push_back(ftSym);
            pm.physicalFieldIndex = fidx;
        } else if (!bf.isConst) {
            rejectAlignAnnotation(bf.annotations, file);
        }

        meta.props.emplace(bf.name, std::move(pm));
        meta.propOrder.push_back(bf.name);
    }

    // 对 object / companion 内的 const val 完成编译期常量求值
    if (st.kind == AstTypeDeclKind::Object || st.kind == AstTypeDeclKind::Companion) {
        for (const auto& pname : meta.propOrder) {
            auto& pm = meta.props[pname];
            if (!pm.isConst || pm.astField == nullptr || (pm.astField->initExpr == nullptr && pm.astField->precomputedConst.kind == AstPrecomputedConst::Kind::None)) {
                continue;
            }
            size_t errBefore = m_diag.items().size();
            if (!ensurePropConstEvaluated(meta, pm) && !pm.hasConstVal && !meta.isDep && m_diag.items().size() == errBefore) {
                diagError(file, pm.loc, "'const val' initializer must be a compile-time constant expression");
            }
        }
    }

    if (isClass && !meta.classDelegates.empty()) {
        for (size_t di = 0; di < meta.classDelegates.size(); ++di) {
            uint32_t fidx = static_cast<uint32_t>(fields.size());
            meta.classDelegates[di].fieldIndex = fidx;
            fields.push_back(StructFieldInfo{"$delegate_" + std::to_string(di), meta.classDelegates[di].ifaceType, 0u, 0u, true, false});
            meta.fieldSymTypes.push_back(meta.classDelegates[di].ifaceSym);
        }
    }

    if (isClass) {
        m_types.finalizeClassLayout(tid, std::move(fields));
    } else if (!isEnum) {
        m_types.finalizeStructLayout(tid, std::move(fields));
    }

    if (m_topLevelFuncsRegistered) {
        inferOneTypeUntypedProperties(tid, mod);
    }

    // 注册自定义属性访问器函数签名
    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (pm.hasCustomGetter && pm.astField != nullptr) {
            FuncSig gsig;
            gsig.name = m_types.get(tid).mangleName + ".<get-" + pm.name + ">";
            gsig.sourceFile = file;
            gsig.visibility = pm.visibility;
            gsig.isPublishedApi = pm.isPublishedApi;
            gsig.isStructMethod = !isClass;
            gsig.isClassMethod = isClass;
            gsig.ownerStructType = tid;
            gsig.loc = pm.astField->getter.loc;
            gsig.paramNames.push_back("this");
            gsig.paramTypes.push_back(tid);
            gsig.paramDefaults.push_back(nullptr);
            if (ownerSymActive) {
                gsig.ownerSymType = ownerSelfSym;
                gsig.paramSymTypes.push_back(ownerSelfSym);
                gsig.returnSymType = pm.symType;
            }
            if (m_types.isValid(pm.type)) {
                gsig.returnType = pm.type;
                gsig.returnTypeKnown = true;
            }
            HirFunction ghf;
            ghf.loc = gsig.loc;
            ghf.sourceFile = file;
            ghf.name = gsig.name;
            ghf.isPublishedApi = gsig.isPublishedApi;
            ghf.isStructMethod = !isClass;
            ghf.isClassMethod = isClass;
            ghf.ownerStructType = tid;
            ghf.isExprBody = pm.astField->getter.isExprBody;
            ghf.params.push_back(HirParam{0u, gsig.loc, "this", tid});
            ghf.returnType = gsig.returnType;
            pm.getterFuncId = registerFuncSig(std::move(gsig), std::move(ghf));
            if (m_funcChecked.size() <= pm.getterFuncId) {
                m_funcChecked.resize(pm.getterFuncId + 1, false);
            }
        }
        if (pm.hasCustomSetter && pm.astField != nullptr) {
            FuncSig ssig;
            ssig.name = m_types.get(tid).mangleName + ".<set-" + pm.name + ">";
            ssig.sourceFile = file;
            ssig.visibility = pm.setterVisibility;
            ssig.isPublishedApi = (pm.setterVisibility == AstVisibility::Internal && pm.isPublishedApi);
            ssig.isStructMethod = !isClass;
            ssig.isClassMethod = isClass;
            ssig.isMutating = !isClass; // struct setter 隐式 mutating
            ssig.ownerStructType = tid;
            ssig.loc = pm.astField->setter.loc;
            ssig.paramNames = {"this", pm.astField->setter.paramName.empty() ? "value" : pm.astField->setter.paramName};
            ssig.paramTypes = {tid, pm.type};
            ssig.paramDefaults = {nullptr, nullptr};
            if (ownerSymActive) {
                ssig.ownerSymType = ownerSelfSym;
                ssig.paramSymTypes = {ownerSelfSym, pm.symType};
                ssig.returnSymType = concreteSym(m_types.unitType());
            }
            ssig.returnType = m_types.unitType();
            ssig.returnTypeKnown = true;
            HirFunction shf;
            shf.loc = ssig.loc;
            shf.sourceFile = file;
            shf.name = ssig.name;
            shf.isPublishedApi = ssig.isPublishedApi;
            shf.isStructMethod = !isClass;
            shf.isClassMethod = isClass;
            shf.isMutating = !isClass;
            shf.ownerStructType = tid;
            shf.isExprBody = pm.astField->setter.isExprBody;
            shf.params.push_back(HirParam{0u, ssig.loc, "this", tid});
            shf.params.push_back(HirParam{1u, ssig.loc, ssig.paramNames[1], pm.type});
            shf.returnType = m_types.unitType();
            pm.setterFuncId = registerFuncSig(std::move(ssig), std::move(shf));
            if (m_funcChecked.size() <= pm.setterFuncId) {
                m_funcChecked.resize(pm.setterFuncId + 1, false);
            }
        }
    }

    // 注册构造函数或单例初始化函数
    if (isEnum) {
        // enum 不允许主/次构造函数或单例初始化
    } else if (meta.isSingleton) {
        if (!meta.isDep && meta.singletonId != INVALID_LIR_ID) {
            FuncSig ssig;
            ssig.name = m_types.get(tid).mangleName + ".<init_singleton>";
            ssig.sourceFile = file;
            ssig.isCtor = true;
            ssig.isSingletonInit = true;
            ssig.ownerStructType = tid;
            ssig.returnType = tid;
            ssig.returnTypeKnown = true;
            ssig.loc = st.loc;
            HirFunction shf;
            shf.loc = st.loc;
            shf.sourceFile = file;
            shf.name = ssig.name;
            shf.returnType = tid;
            shf.isCtor = true;
            shf.isSingletonInit = true;
            shf.ownerStructType = tid;
            meta.singletonInitFuncId = registerFuncSig(std::move(ssig), std::move(shf));
            mod.singletons[meta.singletonId].initFuncId = meta.singletonInitFuncId;
            if (m_funcChecked.size() <= meta.singletonInitFuncId) {
                m_funcChecked.resize(meta.singletonInitFuncId + 1, false);
            }
        }
    } else if (!m_types.get(tid).isBuiltinArray) {
        if (st.hasPrimaryCtor || st.secondaryCtors.empty()) {
            FuncSig csig;
            csig.name = m_types.get(tid).mangleName + ".<init>";
            csig.sourceFile = file;
            csig.visibility = meta.visibility;
            csig.isPublishedApi = meta.isPublishedApi;
            csig.isCtor = true;
            csig.ownerStructType = tid;
            csig.ownerModule = meta.ownerModule;
            csig.ownerNamespace = meta.ownerNamespace;
            csig.ownerFileId = meta.ownerFileId;
            csig.isDep = meta.isDep;
            csig.returnType = tid;
            csig.returnTypeKnown = true;
            csig.loc = st.loc;
            HirFunction chf;
            chf.loc = st.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.isPublishedApi = csig.isPublishedApi;
            chf.returnType = tid;
            chf.isCtor = true;
            chf.ownerStructType = tid;
            for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
                TypeId pt = resolveTypeName(st.primaryParams[pi].type, file);
                csig.paramNames.push_back(st.primaryParams[pi].name);
                csig.paramTypes.push_back(pt);
                if (ownerSymActive) {
                    csig.paramSymTypes.push_back(resolveSymTypeName(st.primaryParams[pi].type, file));
                }
                csig.paramDefaults.push_back(st.primaryParams[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), st.primaryParams[pi].loc, st.primaryParams[pi].name, pt});
            }
            if (ownerSymActive) {
                csig.ownerSymType = ownerSelfSym;
                csig.returnSymType = ownerSelfSym;
            }
            meta.primaryCtorFuncId = registerFuncSig(std::move(csig), std::move(chf));
            if (m_funcChecked.size() <= meta.primaryCtorFuncId) {
                m_funcChecked.resize(meta.primaryCtorFuncId + 1, false);
            }
        }
        for (size_t si = 0; si < st.secondaryCtors.size(); ++si) {
            const auto& sc = st.secondaryCtors[si];
            rejectAlignAnnotation(sc.annotations, file);
            rejectInteropAnnotations(sc.annotations, file);
            bool scPubApi = hasPublishedApiAnnotation(sc.annotations, sc.visibility, file);
            FuncSig csig;
            csig.name = m_types.get(tid).mangleName + ".<ctor" + std::to_string(si) + ">";
            csig.sourceFile = file;
            csig.visibility = sc.visibility;
            csig.isPublishedApi = scPubApi;
            csig.isCtor = true;
            csig.ownerStructType = tid;
            csig.ownerModule = meta.ownerModule;
            csig.ownerNamespace = meta.ownerNamespace;
            csig.ownerFileId = meta.ownerFileId;
            csig.isDep = meta.isDep;
            csig.returnType = tid;
            csig.returnTypeKnown = true;
            csig.loc = sc.loc;
            HirFunction chf;
            chf.loc = sc.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.isPublishedApi = scPubApi;
            chf.returnType = tid;
            chf.isCtor = true;
            chf.ownerStructType = tid;
            for (size_t pi = 0; pi < sc.params.size(); ++pi) {
                rejectAlignAnnotation(sc.params[pi].annotations, file);
                TypeId pt = resolveTypeName(sc.params[pi].type, file);
                csig.paramNames.push_back(sc.params[pi].name);
                csig.paramTypes.push_back(pt);
                if (ownerSymActive) {
                    csig.paramSymTypes.push_back(resolveSymTypeName(sc.params[pi].type, file));
                }
                csig.paramDefaults.push_back(sc.params[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), sc.params[pi].loc, sc.params[pi].name, pt});
            }
            if (ownerSymActive) {
                csig.ownerSymType = ownerSelfSym;
                csig.returnSymType = ownerSelfSym;
            }
            uint32_t cid = registerFuncSig(std::move(csig), std::move(chf));
            meta.secondaryCtorFuncIds.push_back(cid);
            if (m_funcChecked.size() <= cid) {
                m_funcChecked.resize(cid + 1, false);
            }
        }
    }

    // 注册方法签名
    for (const auto& m : st.methods) {
        if (meta.isDep) {
            bool mPubApi = false;
            for (const auto& a : m.annotations) {
                if (a.name == "PublishedApi") {
                    mPubApi = true;
                    break;
                }
            }
            // 不可见的覆写仍占用接口槽，不能让消费方误选默认体；访问权限由使用点检查
            if (!m.isOverride && (m.visibility == AstVisibility::Private || (m.visibility == AstVisibility::Internal && !mPubApi))) {
                continue;
            }
        }
        rejectAlignAnnotation(m.annotations, file);
        rejectInteropAnnotations(m.annotations, file);
        for (size_t pi = 0; pi < m.params.size(); ++pi) {
            rejectInteropAnnotations(m.params[pi].annotations, file);
        }
        if (!m.typeParams.empty()) {
            if (m.hasReceiver) {
                diagError(file, m.loc, "generic member extension functions are not supported yet");
                continue;
            }
            if ((isClass || isEnum) && m.isMutating) {
                diagError(file, m.loc, isEnum ? "'mutating' is not allowed on 'enum' methods" : "'mutating' is only allowed on 'struct' methods");
            }
            if (st.isData && isClass) {
                if (m.name == "copy") {
                    diagError(file, m.loc, "'data class' cannot declare custom 'copy'");
                } else if (m.name.rfind("component", 0) == 0 && m.name.size() > 9 && std::isdigit(static_cast<unsigned char>(m.name[9]))) {
                    diagError(file, m.loc, "'data class' cannot declare custom '" + m.name + "'");
                }
            }
            GenericFuncTemplate gft;
            gft.name = m.name;
            gft.sourceFile = file;
            gft.astDecl = &m;
            gft.isExtension = false;
            gft.ownerStructType = tid;
            gft.isPublishedApi = hasPublishedApiAnnotation(m.annotations, m.visibility, file);
            gft.ownerModule = meta.ownerModule;
            gft.ownerNamespace = meta.ownerNamespace;
            gft.ownerFileId = meta.ownerFileId;
            gft.isDep = meta.isDep;
            if (auto fsIt = m_declParamForceSpecialize.find(&m); fsIt != m_declParamForceSpecialize.end()) {
                gft.paramNeedsRuntimeType = fsIt->second;
            }
            if (auto pwIt = m_declParamNeedsWitness.find(&m); pwIt != m_declParamNeedsWitness.end()) {
                gft.paramNeedsWitness = pwIt->second;
            }
            registerGenericOverload(meta.genericMethods[m.name], std::move(gft));
            continue;
        }
        if (m.hasReceiver) {
            TypeId recvT = resolveTypeName(m.receiverType, file);
            if (m.isMutating) {
                diagError(file, m.loc, "'mutating' is not supported on member extension functions");
            }
            FuncSig msig;
            msig.name = m_types.get(tid).mangleName + ".<mext>" + m.name;
            msig.sourceFile = file;
            msig.visibility = m.visibility;
            msig.isMutating = false;
            msig.isOverride = m.isOverride;
            msig.isOperator = m.isOperator;
            msig.isInfix = m.isInfix;
            msig.isInline = m.isInline;
            msig.isSuspend = m.isSuspend;
            msig.isPublishedApi = hasPublishedApiAnnotation(m.annotations, m.visibility, file);
            msig.isStructMethod = !isClass;
            msig.isClassMethod = isClass;
            msig.isExtension = true;
            msig.isMemberExtension = true;
            msig.ownerStructType = tid;
            msig.ownerModule = meta.ownerModule;
            msig.ownerNamespace = meta.ownerNamespace;
            msig.ownerFileId = meta.ownerFileId;
            msig.isDep = meta.isDep;
            msig.receiverType = recvT;
            msig.loc = m.loc;
            msig.astDecl = &m;
            msig.paramNames = {"$dispatch_this", "this"};
            msig.paramTypes = {tid, recvT};
            msig.paramDefaults = {nullptr, nullptr};
            msig.paramIsNoinline = {false, false};
            msig.paramIsCrossinline = {false, false};

            HirFunction mhf;
            mhf.loc = m.loc;
            mhf.sourceFile = file;
            mhf.name = msig.name;
            mhf.isInline = m.isInline;
            mhf.isSuspend = m.isSuspend;
            mhf.isPublishedApi = msig.isPublishedApi;
            mhf.paramIsNoinline = {false, false};
            mhf.paramIsCrossinline = {false, false};
            mhf.isStructMethod = !isClass;
            mhf.isClassMethod = isClass;
            mhf.ownerStructType = tid;
            mhf.isExprBody = m.isExprBody;
            mhf.params = {HirParam{0u, m.loc, "$dispatch_this", tid}, HirParam{1u, m.loc, "this", recvT}};

            for (size_t pi = 0; pi < m.params.size(); ++pi) {
                rejectAlignAnnotation(m.params[pi].annotations, file);
                TypeId pt = resolveTypeName(m.params[pi].type, file);
                if (m.params[pi].isNoinline || m.params[pi].isCrossinline) {
                    if (!m.isInline) {
                        diagError(file, m.params[pi].loc, "'noinline' / 'crossinline' can only be used on parameters of an 'inline' function");
                    } else if (m.params[pi].isNoinline && m.params[pi].isCrossinline) {
                        diagError(file, m.params[pi].loc, "parameter '" + m.params[pi].name + "' cannot be both 'noinline' and 'crossinline'");
                    } else if (m_types.isValid(pt) && m_types.get(m_types.unwrapNullable(pt)).kind != TypeKind::Function) {
                        diagError(file, m.params[pi].loc, "'noinline' / 'crossinline' can only modify a function-typed parameter");
                    }
                }
                if (m.params[pi].isVararg)
                    pt = bindVararg(m, pi, file, pt, 2u, msig.varargParamIndex, msig.varargElemType);
                msig.paramNames.push_back(m.params[pi].name);
                msig.paramTypes.push_back(pt);
                msig.paramDefaults.push_back(m.params[pi].defaultValue.get());
                msig.paramIsNoinline.push_back(m.params[pi].isNoinline);
                msig.paramIsCrossinline.push_back(m.params[pi].isCrossinline);
                mhf.paramIsNoinline.push_back(m.params[pi].isNoinline);
                mhf.paramIsCrossinline.push_back(m.params[pi].isCrossinline);
                HirParam hp{static_cast<uint32_t>(pi + 2), m.params[pi].loc, m.params[pi].name, pt};
                hp.annotations = checkAnnotations(m.params[pi].annotations, file);
                mhf.params.push_back(std::move(hp));
            }
            if (m.hasReturnType) {
                msig.returnType = resolveTypeName(m.returnType, file);
                msig.returnTypeKnown = true;
            } else if (!m.strippedInferredReturnSig.empty()) {
                msig.returnType = resolveLogicalTypeSignature(m.strippedInferredReturnSig, file);
                msig.returnTypeKnown = m_types.isValid(msig.returnType);
            } else if (!m.isExprBody) {
                msig.returnType = m_types.unitType();
                msig.returnTypeKnown = true;
            }
            mhf.returnType = msig.returnType;
            mhf.annotations = checkAnnotations(m.annotations, file);
            uint32_t mid = registerFuncSig(std::move(msig), std::move(mhf));
            if (m_funcChecked.size() <= mid) {
                m_funcChecked.resize(mid + 1, false);
            }
            auto& overloads = meta.memberExtFuncs[m.name];
            for (auto prev : overloads)
                if (m_funcSigs[prev].paramTypes == m_funcSigs[mid].paramTypes)
                    diagError(file, m.loc, "conflicting overloads for member extension '" + m.name + "'");
            overloads.push_back(mid);
            continue;
        }
        if ((isClass || isEnum) && m.isMutating) {
            diagError(file, m.loc, isEnum ? "'mutating' is not allowed on 'enum' methods" : "'mutating' is only allowed on 'struct' methods");
        }
        if (st.isData && isClass) {
            if (m.name == "copy") {
                diagError(file, m.loc, "'data class' cannot declare custom 'copy'");
            } else if (m.name.rfind("component", 0) == 0 && m.name.size() > 9 && std::isdigit(static_cast<unsigned char>(m.name[9]))) {
                diagError(file, m.loc, "'data class' cannot declare custom '" + m.name + "'");
            }
        }
        FuncSig msig;
        msig.name = m_types.get(tid).mangleName + "." + m.name;
        msig.sourceFile = file;
        msig.visibility = m.visibility;
        msig.isMutating = m.isMutating;
        msig.isOverride = m.isOverride;
        msig.isOperator = m.isOperator;
        msig.isInfix = m.isInfix;
        msig.isInline = m.isInline;
        msig.isSuspend = m.isSuspend;
        msig.isPublishedApi = hasPublishedApiAnnotation(m.annotations, m.visibility, file);
        msig.isStructMethod = !isClass;
        msig.isClassMethod = isClass;
        msig.ownerStructType = tid;
        msig.ownerModule = meta.ownerModule;
        msig.ownerNamespace = meta.ownerNamespace;
        msig.ownerFileId = meta.ownerFileId;
        msig.isDep = meta.isDep;
        msig.loc = m.loc;
        msig.astDecl = &m;
        msig.paramNames.push_back("this");
        msig.paramTypes.push_back(tid);
        if (ownerSymActive) {
            msig.ownerSymType = ownerSelfSym;
            msig.paramSymTypes.push_back(ownerSelfSym);
        }
        msig.paramDefaults.push_back(nullptr);
        msig.paramIsNoinline.push_back(false);
        msig.paramIsCrossinline.push_back(false);

        HirFunction mhf;
        mhf.loc = m.loc;
        mhf.sourceFile = file;
        mhf.name = msig.name;
        mhf.isInline = m.isInline;
        mhf.isSuspend = m.isSuspend;
        mhf.isPublishedApi = msig.isPublishedApi;
        mhf.paramIsNoinline.push_back(false);
        mhf.paramIsCrossinline.push_back(false);
        mhf.isStructMethod = !isClass;
        mhf.isClassMethod = isClass;
        mhf.isMutating = m.isMutating;
        mhf.ownerStructType = tid;
        mhf.isExprBody = m.isExprBody;
        mhf.params.push_back(HirParam{0u, m.loc, "this", tid});

        for (size_t pi = 0; pi < m.params.size(); ++pi) {
            rejectAlignAnnotation(m.params[pi].annotations, file);
            TypeId pt = resolveTypeName(m.params[pi].type, file);
            SymTypeId ptSym = ownerSymActive ? resolveSymTypeName(m.params[pi].type, file) : INVALID_SYM_TYPE_ID;
            if (m.params[pi].isNoinline || m.params[pi].isCrossinline) {
                if (!m.isInline) {
                    diagError(file, m.params[pi].loc, "'noinline' / 'crossinline' can only be used on parameters of an 'inline' function");
                } else if (m.params[pi].isNoinline && m.params[pi].isCrossinline) {
                    diagError(file, m.params[pi].loc, "parameter '" + m.params[pi].name + "' cannot be both 'noinline' and 'crossinline'");
                } else if (m_types.isValid(pt) && m_types.get(m_types.unwrapNullable(pt)).kind != TypeKind::Function) {
                    diagError(file, m.params[pi].loc, "'noinline' / 'crossinline' can only modify a function-typed parameter");
                }
            }
            if (m.params[pi].isVararg)
                pt = bindVararg(m, pi, file, pt, 1u, msig.varargParamIndex, msig.varargElemType, &ptSym);
            msig.paramNames.push_back(m.params[pi].name);
            msig.paramTypes.push_back(pt);
            if (ownerSymActive) {
                msig.paramSymTypes.push_back(ptSym);
            }
            msig.paramDefaults.push_back(m.params[pi].defaultValue.get());
            msig.paramIsNoinline.push_back(m.params[pi].isNoinline);
            msig.paramIsCrossinline.push_back(m.params[pi].isCrossinline);
            mhf.paramIsNoinline.push_back(m.params[pi].isNoinline);
            mhf.paramIsCrossinline.push_back(m.params[pi].isCrossinline);
            mhf.params.push_back(HirParam{static_cast<uint32_t>(pi + 1), m.params[pi].loc, m.params[pi].name, pt});
        }
        if (m.hasReturnType) {
            msig.returnType = resolveTypeName(m.returnType, file);
            msig.returnTypeKnown = true;
            if (ownerSymActive) {
                msig.returnSymType = resolveSymTypeName(m.returnType, file);
            }
        } else if (!m.strippedInferredReturnSig.empty()) {
            msig.returnType = resolveLogicalTypeSignature(m.strippedInferredReturnSig, file);
            msig.returnTypeKnown = m_types.isValid(msig.returnType);
            if (ownerSymActive) {
                msig.returnSymType = independentConcreteSym(msig.returnType);
            }
        } else if (!m.isExprBody) {
            msig.returnType = m_types.unitType();
            msig.returnTypeKnown = true;
            if (ownerSymActive) {
                msig.returnSymType = concreteSym(msig.returnType);
            }
        }
        mhf.returnType = msig.returnType;

        uint32_t mid = registerFuncSig(std::move(msig), std::move(mhf));
        if (m_funcChecked.size() <= mid) {
            m_funcChecked.resize(mid + 1, false);
        }
        auto& overList = meta.methodOverloads[m.name];
        for (uint32_t prev : overList) {
            if (m_funcSigs[prev].paramTypes == m_funcSigs[mid].paramTypes) {
                diagError(file, m.loc, "conflicting overloads for method '" + m.name + "' on type '" + m_types.nameOf(tid) + "'");
                break;
            }
        }
        overList.push_back(mid);
        if (m.name == "equals" && m.params.size() == 1 && m_funcSigs[mid].paramTypes[1] == tid) {
            if (m.isOverride) {
                diagError(file, m.loc, "custom 'equals' must not be marked 'override'");
            }
            meta.equalsFuncId = mid;
        } else if (m.name == "hashCode" && m.params.empty()) {
            meta.hashCodeFuncId = mid;
        } else if (m.name == "toString" && m.params.empty()) {
            meta.toStringFuncId = mid;
        }
        if (m.isSuspend && meta.equalsFuncId == mid) {
            const char* message = "object protocol method 'equals' cannot be marked 'suspend'";
            if (m_defaultDiagnostics && !meta.isDep && ((m_inspectingType && m_inspectingType == meta.astDecl) || m_inspectingOwner == tid))
                m_defaultDiagnostics->error(file, m.loc, message, DiagnosticKind::SuspendBoundary);
            else
                diagError(file, m.loc, message);
        }
    }
}

void TypeChecker::collectAndCheckTypes(HirModule& mod) {
    // 第一步：为所有顶层与嵌套类型预留 TypeId（带类型参数的泛型模板单独登记，按需实例化）
    for (size_t i = 0; i < m_allTypes.size(); ++i) {
        reserveAllTypes(*m_allTypes[i], m_typeFiles[i], INVALID_TYPE_ID, false);
    }
    collectSealedDeclarations();
    const size_t reservedNonGenericTypeCount = m_typeOrder.size();

    // 第二步：解析接口继承与类型实现接口关系
    resolveSupertypesAndCheckInterfaces(mod);

    // 校验所有 annotation class 的主构造参数（必须为 val，类型限于原生类型 / String / 无载荷 enum）
    for (auto& [aname, am] : m_annotationClasses) {
        (void)aname;
        if (am.astDecl == nullptr) {
            continue;
        }
        const auto& ad = *am.astDecl;
        for (const auto& pp : ad.primaryParams) {
            if (!pp.hasValVar || !pp.isVal) {
                diagError(am.sourceFile, pp.loc, "annotation class parameter '" + pp.name + "' must be declared as 'val'");
            }
            TypeId pt = resolveTypeName(pp.type, am.sourceFile);
            bool allowed = false;
            if (m_types.isValid(pt) && !m_types.isNullable(pt)) {
                const TypeInfo& pti = m_types.get(pt);
                if (m_types.isNumeric(pt) || pti.kind == TypeKind::Boolean || pti.kind == TypeKind::Char || pti.kind == TypeKind::String) {
                    allowed = true;
                } else if (pti.kind == TypeKind::Enum) {
                    auto sit = m_structs.find(pt);
                    bool anyPayload = false;
                    if (sit != m_structs.end()) {
                        for (const auto& ev : sit->second.enumVariants) {
                            if (ev.hasPayload) {
                                anyPayload = true;
                                break;
                            }
                        }
                    }
                    allowed = !anyPayload;
                }
            }
            if (m_types.isValid(pt) && !allowed) {
                diagError(am.sourceFile, pp.loc, "annotation class parameter '" + pp.name + "' has unsupported type '" + m_types.nameOf(pt) + "' (allowed: primitives, String, payload-less enum)");
            }
            am.paramNames.push_back(pp.name);
            am.paramTypes.push_back(pt);
            am.paramDefaults.push_back(pp.defaultValue.get());
        }
    }

    auto registerFuncSigEarly = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        hf.id = id;
        m_funcSigs.push_back(std::move(sig));
        mod.functions.push_back(std::move(hf));
        return id;
    };

    // 第三步：收集顶层变量、const val 与顶层扩展属性
    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        const auto& g = *m_allGlobals[i];
        const std::string& file = m_globalFiles[i];
        if (g.hasReceiver) {
            rejectInteropAnnotations(g.annotations, file);
            rejectAlignAnnotation(g.annotations, file);
            if (g.isConst || g.isLateinit || g.initExpr != nullptr || g.delegateExpr != nullptr) {
                diagError(file, g.loc, "extension property '" + g.name + "' cannot have a backing field, initializer, 'const', 'lateinit', or delegate");
            }
            if (!g.hasTypeAnnot) {
                diagError(file, g.loc, "extension property '" + g.name + "' must declare an explicit type");
            }
            if (!g.getter.present) {
                diagError(file, g.loc, "extension property '" + g.name + "' must declare a getter");
            }
            if (!g.isVal && !g.setter.present) {
                diagError(file, g.loc, "mutable extension property '" + g.name + "' must declare a setter");
            }
            TypeId recvT = resolveTypeName(g.receiverType, file);
            TypeId propT = g.hasTypeAnnot ? resolveTypeName(g.typeAnnot, file) : m_types.invalidType();
            ExtensionPropMeta ep;
            ep.name = g.name;
            ep.sourceFile = file;
            ep.receiverType = recvT;
            ep.propType = propT;
            ep.isVal = g.isVal;
            ep.visibility = g.visibility;
            ep.setterVisibility = g.setter.present ? g.setter.visibility : g.visibility;
            ep.loc = g.loc;
            ep.astGlobal = &g;
            const FileScope* epFs = fileScopeByPath(file);
            std::string epMod = (epFs != nullptr) ? epFs->moduleName : m_moduleName;
            std::string epNs = (epFs != nullptr) ? epFs->namespaceName : m_moduleName;
            uint32_t epFileId = (epFs != nullptr) ? epFs->fileId : 0u;
            bool epIsDep = (epFs != nullptr && epFs->isDep);
            ep.isPublishedApi = hasPublishedApiAnnotation(g.annotations, g.visibility, file);
            ep.ownerModule = epMod;
            ep.ownerNamespace = epNs;
            ep.ownerFileId = epFileId;
            ep.isDep = epIsDep;
            if (g.getter.present) {
                FuncSig gsig;
                gsig.name = "<ext_get-" + g.name + ">";
                gsig.sourceFile = file;
                gsig.visibility = g.visibility;
                gsig.isPublishedApi = ep.isPublishedApi;
                gsig.isExtension = true;
                gsig.receiverType = recvT;
                gsig.loc = g.getter.loc;
                gsig.paramNames = {"this"};
                gsig.paramTypes = {recvT};
                gsig.paramDefaults = {nullptr};
                gsig.returnType = propT;
                gsig.returnTypeKnown = true;
                gsig.ownerModule = epMod;
                gsig.ownerNamespace = epNs;
                gsig.ownerFileId = epFileId;
                gsig.isDep = epIsDep;
                gsig.exportSymbolKey = computeFuncExportSymbolKey(gsig);
                gsig.sigHash = computeFuncSigHash(gsig);

                HirFunction ghf;
                ghf.loc = g.getter.loc;
                ghf.sourceFile = file;
                ghf.ownerNamespace = epNs;
                ghf.name = gsig.name;
                ghf.isPublishedApi = ep.isPublishedApi;
                ghf.isExprBody = g.getter.isExprBody;
                ghf.params = {HirParam{0u, g.getter.loc, "this", recvT}};
                ghf.returnType = propT;
                ghf.annotations = checkAnnotations(g.annotations, file);
                ghf.isImported = epIsDep;
                ghf.importModule = epIsDep ? epMod : "";
                ghf.isExported = (!epIsDep && (g.visibility == AstVisibility::Public || ep.isPublishedApi));
                ghf.exportSymbolKey = gsig.exportSymbolKey;
                ghf.sigHash = gsig.sigHash;
                ep.getterFuncId = registerFuncSigEarly(std::move(gsig), std::move(ghf));
            }
            if (!g.isVal && g.setter.present) {
                std::string pName = g.setter.paramName.empty() ? "value" : g.setter.paramName;
                FuncSig ssig;
                ssig.name = "<ext_set-" + g.name + ">";
                ssig.sourceFile = file;
                ssig.visibility = ep.setterVisibility;
                ssig.isPublishedApi = (ep.setterVisibility == AstVisibility::Internal && ep.isPublishedApi);
                ssig.isExtension = true;
                ssig.receiverType = recvT;
                ssig.loc = g.setter.loc;
                ssig.paramNames = {"this", pName};
                ssig.paramTypes = {recvT, propT};
                ssig.paramDefaults = {nullptr, nullptr};
                ssig.returnType = m_types.unitType();
                ssig.returnTypeKnown = true;
                ssig.ownerModule = epMod;
                ssig.ownerNamespace = epNs;
                ssig.ownerFileId = epFileId;
                ssig.isDep = epIsDep;
                ssig.exportSymbolKey = computeFuncExportSymbolKey(ssig);
                ssig.sigHash = computeFuncSigHash(ssig);

                HirFunction shf;
                shf.loc = g.setter.loc;
                shf.sourceFile = file;
                shf.ownerNamespace = epNs;
                shf.name = ssig.name;
                shf.isPublishedApi = ssig.isPublishedApi;
                shf.isExprBody = g.setter.isExprBody;
                shf.params = {HirParam{0u, g.setter.loc, "this", recvT}, HirParam{1u, g.setter.loc, pName, propT}};
                shf.returnType = m_types.unitType();
                shf.isImported = epIsDep;
                shf.importModule = epIsDep ? epMod : "";
                shf.isExported = (!epIsDep && (ep.setterVisibility == AstVisibility::Public || shf.isPublishedApi));
                shf.exportSymbolKey = ssig.exportSymbolKey;
                shf.sigHash = ssig.sigHash;
                ep.setterFuncId = registerFuncSigEarly(std::move(ssig), std::move(shf));
            }
            m_extProps[g.name].push_back(std::move(ep));
            continue;
        }
        GlobalInfo info;
        info.id = INVALID_LIR_ID;
        info.isVal = g.isVal;
        info.isConst = g.isConst;
        info.astDecl = &g;
        info.sourceFile = file;
        info.isLateinit = g.isLateinit;
        info.visibility = g.visibility;
        info.isPublishedApi = hasPublishedApiAnnotation(g.annotations, g.visibility, file);
        info.loc = g.loc;
        info.type = g.hasTypeAnnot ? resolveTypeName(g.typeAnnot, file) : m_types.invalidType();
        if (g.isLateinit) {
            if (g.isConst) {
                diagError(file, g.loc, "'lateinit' cannot be combined with 'const'");
            } else if (g.isVal) {
                diagError(file, g.loc, "'lateinit' modifier is allowed only on mutable 'var' declarations");
            }
            if (g.initExpr != nullptr) {
                diagError(file, g.loc, "'lateinit' variable '" + g.name + "' cannot have an initializer");
            }
            if (!g.hasTypeAnnot) {
                diagError(file, g.loc, "'lateinit' variable '" + g.name + "' must declare an explicit type");
            } else if (m_types.isValid(info.type)) {
                if (m_types.isNullable(info.type)) {
                    diagError(file, g.loc, "'lateinit' modifier is not allowed on nullable type '" + m_types.nameOf(info.type) + "'");
                } else if (!m_types.isReference(info.type) || info.type == m_types.nothingType()) {
                    diagError(file, g.loc, "'lateinit' modifier is not allowed on primitive or value type '" + m_types.nameOf(info.type) + "'");
                }
            }
        }
        const FileScope* gfs = fileScopeByPath(file);
        info.ownerModule = (gfs != nullptr) ? gfs->moduleName : m_moduleName;
        info.ownerNamespace = (gfs != nullptr) ? gfs->namespaceName : m_moduleName;
        info.ownerFileId = (gfs != nullptr) ? gfs->fileId : 0u;
        info.isDep = (gfs != nullptr && gfs->isDep);

        for (const auto& ann : g.annotations) {
            if (ann.name != "Native") {
                continue;
            }
            if (info.isNative) {
                if (!info.isDep) {
                    diagError(file, ann.loc, "duplicate @Native annotation on top-level variable '" + g.name + "'");
                }
                continue;
            }
            if (ann.args.size() != 1 || !ann.args[0].name.empty() || !ann.args[0].value || ann.args[0].value->kind != AstExpr::Kind::StringLit || ann.args[0].value->stringValue.empty()) {
                if (!info.isDep) {
                    diagError(file, ann.loc, "@Native expects exactly 1 non-empty string literal argument");
                }
            } else {
                info.isNative = true;
                info.nativeName = ann.args[0].value->stringValue;
            }
            if (!info.isDep) {
                if (!g.isVal) {
                    diagError(file, g.loc, "@Native is not allowed on mutable 'var' declaration '" + g.name + "'; only top-level 'val' is supported");
                }
                if (g.isConst) {
                    diagError(file, g.loc, "@Native cannot be combined with 'const' on '" + g.name + "'");
                }
                if (g.isLateinit) {
                    diagError(file, g.loc, "@Native cannot be combined with 'lateinit' on '" + g.name + "'");
                }
                if (g.initExpr != nullptr) {
                    diagError(file, g.loc, "@Native val '" + g.name + "' must not have an initializer");
                }
                if (g.delegateExpr != nullptr) {
                    diagError(file, g.loc, "@Native val '" + g.name + "' cannot use property delegation 'by'");
                }
                if (g.getter.present || g.setter.present) {
                    diagError(file, g.loc, "@Native val '" + g.name + "' cannot have custom accessors");
                }
                if (!g.typeParams.empty()) {
                    diagError(file, g.loc, "@Native val '" + g.name + "' cannot have type parameters");
                }
                if (!g.hasTypeAnnot) {
                    diagError(file, g.loc, "@Native val '" + g.name + "' must declare an explicit type");
                }
            }
        }
        auto isAllowedNativeValueType = [&](TypeId tid) -> bool {
            if (!m_types.isValid(tid)) {
                return true;
            }
            if (tid == m_types.nullableNothingType()) {
                return false;
            }
            TypeKind tk = m_types.get(tid).kind;
            return tk != TypeKind::Range && tk != TypeKind::Nothing && tk != TypeKind::Unit;
        };
        if (info.isNative) {
            if (!info.isDep && g.hasTypeAnnot) {
                checkSignatureVisibility(info.type, g.visibility, info.isPublishedApi, g.loc, file);
                if (!isAllowedNativeValueType(info.type)) {
                    diagError(file, g.loc, "unsupported type '" + m_types.nameOf(info.type) + "' in @Native val");
                } else if (!(info.ownerModule == "std" && info.nativeName.rfind("yk.", 0) == 0)) {
                    checkNativeSignature(info.type, g.loc, file);
                }
            }
            info.initialized = true;
            info.checked = true;
        }

        std::string gMapKey = (g.visibility == AstVisibility::Private) ? (info.ownerNamespace + ".#f" + std::to_string(info.ownerFileId) + "." + g.name) : (info.ownerNamespace + "." + g.name);
        if (g.isConst) {
            info.constContractKey = "const:" + info.ownerNamespace + "." + g.name;
        }
        if (g.name != "<invalid>" && m_globals.find(gMapKey) != m_globals.end()) {
            diagError(file, g.loc, "redeclaration of top-level variable '" + g.name + "'");
        } else if (g.name != "<invalid>") {
            if (info.isDep && !g.isConst && (g.visibility == AstVisibility::Public || info.isPublishedApi)) {
                // 依赖模块的顶层变量不占本模块 globals 槽，改为注册跨模块导入 getter/setter
                FuncSig getSig;
                getSig.name = "__yk_gget_" + gMapKey;
                getSig.sourceFile = file;
                getSig.visibility = AstVisibility::Public;
                getSig.returnType = info.type;
                getSig.returnTypeKnown = true;
                getSig.ownerModule = info.ownerModule;
                getSig.ownerNamespace = info.ownerNamespace;
                getSig.ownerFileId = info.ownerFileId;
                getSig.isDep = true;
                getSig.exportSymbolKey = info.ownerNamespace + "::__gget." + g.name + "()->" + canonicalTypeSigString(info.type);
                getSig.sigHash = computeFuncSigHash(getSig);
                HirFunction getHf;
                getHf.loc = g.loc;
                getHf.sourceFile = file;
                getHf.ownerNamespace = info.ownerNamespace;
                getHf.name = getSig.name;
                getHf.returnType = info.type;
                getHf.isImported = true;
                getHf.importModule = info.ownerModule;
                getHf.exportSymbolKey = getSig.exportSymbolKey;
                getHf.sigHash = getSig.sigHash;
                info.depGlobalGetFuncId = registerFuncSigEarly(std::move(getSig), std::move(getHf));

                if (!g.isVal) {
                    FuncSig setSig;
                    setSig.name = "__yk_gset_" + gMapKey;
                    setSig.sourceFile = file;
                    setSig.visibility = AstVisibility::Public;
                    setSig.paramNames = {"value"};
                    setSig.paramTypes = {info.type};
                    setSig.paramDefaults = {nullptr};
                    setSig.returnType = m_types.unitType();
                    setSig.returnTypeKnown = true;
                    setSig.ownerModule = info.ownerModule;
                    setSig.ownerNamespace = info.ownerNamespace;
                    setSig.ownerFileId = info.ownerFileId;
                    setSig.isDep = true;
                    setSig.exportSymbolKey = info.ownerNamespace + "::__gset." + g.name + "(" + canonicalTypeSigString(info.type) + ")->Unit";
                    setSig.sigHash = computeFuncSigHash(setSig);
                    HirFunction setHf;
                    setHf.loc = g.loc;
                    setHf.sourceFile = file;
                    setHf.ownerNamespace = info.ownerNamespace;
                    setHf.name = setSig.name;
                    setHf.params.push_back(HirParam{0u, g.loc, "value", info.type});
                    setHf.returnType = m_types.unitType();
                    setHf.isImported = true;
                    setHf.importModule = info.ownerModule;
                    setHf.exportSymbolKey = setSig.exportSymbolKey;
                    setHf.sigHash = setSig.sigHash;
                    info.depGlobalSetFuncId = registerFuncSigEarly(std::move(setSig), std::move(setHf));
                }
                info.isDelegated = true;
                info.getterFuncId = info.depGlobalGetFuncId;
                info.setterFuncId = info.depGlobalSetFuncId;
                info.initialized = true;
            }
            m_globals.emplace(gMapKey, info);
            m_globalKeysByShortName[g.name].push_back(gMapKey);
        }
        if (g.isConst) {
            if (!info.isDep) {
                rejectInteropAnnotations(g.annotations, file, true, false, false);
                rejectAlignAnnotation(g.annotations, file);
            }
        } else if (!info.isDep) {
            HirGlobalVar hg;
            hg.id = static_cast<uint32_t>(mod.globals.size());
            if (g.name != "<invalid>") {
                m_globals[gMapKey].id = hg.id;
            }
            hg.loc = g.loc;
            hg.isVal = g.isVal;
            hg.isConst = false;
            hg.isLateinit = g.isLateinit;
            hg.isNative = info.isNative;
            hg.isPrivate = (g.visibility == AstVisibility::Private);
            hg.nativeName = info.nativeName;
            hg.ownerNamespace = info.ownerNamespace;
            hg.sourceFile = file;
            rejectInteropAnnotations(g.annotations, file, true, false, false);
            hg.explicitAlign = parseAlignAnnotation(g.annotations, file);
            hg.name = g.name;
            hg.type = info.type;
            hg.annotations = checkAnnotations(g.annotations, file);
            mod.globals.push_back(std::move(hg));
        }
    }

    // 预求值顶层 const val（供结构体字段 InlineArray<T, N> / @Align(N) 等编译期表达式使用；跨文件依赖支持按需递归求值）
    for (auto& [gkey, gi] : m_globals) {
        (void)gkey;
        if (gi.isConst && gi.astDecl != nullptr && (gi.astDecl->initExpr != nullptr || gi.astDecl->precomputedConst.kind != AstPrecomputedConst::Kind::None)) {
            ensureGlobalConstEvaluated(gi);
        }
    }

    // 第四步：注册所有非泛型 struct / class / object / companion / enum 的字段、属性访问器、构造与方法（前序步骤触发的泛型实例已在 instantiateGenericType 内完成成员注册）
    for (size_t i = 0; i < reservedNonGenericTypeCount; ++i) {
        registerTypeMembers(m_typeOrder[i], mod);
    }

    // 二次求值尚未解出的顶层 const val（例如引用了 object / companion 中 const val 的顶层常量）并报告非法常量初始化错误
    for (auto& [gkey, gi] : m_globals) {
        (void)gkey;
        if (gi.isConst && !gi.hasConstVal && gi.astDecl != nullptr && (gi.astDecl->initExpr != nullptr || gi.astDecl->precomputedConst.kind != AstPrecomputedConst::Kind::None)) {
            size_t errBefore = m_diag.items().size();
            if (!ensureGlobalConstEvaluated(gi) && !gi.isDep && m_diag.items().size() == errBefore) {
                diagError(gi.sourceFile, gi.loc, "'const val' initializer must be a compile-time constant expression");
            }
        }
    }

    // 校验所有类型与接口上的注解（放在 registerTypeMembers 之后以便解析 enum 变体常量），记录 @DslMarker 与 Typed HIR 注解
    for (TypeId iid : m_ifaceOrder) {
        auto& im = m_interfaces[iid];
        if (im.astDecl != nullptr) {
            auto anns = checkAnnotations(im.astDecl->annotations, im.sourceFile, &im.dslMarkers);
            if (!anns.empty()) {
                mod.typeAnnotations[iid] = std::move(anns);
            }
        }
    }
    for (size_t i = 0, n = m_typeOrder.size(); i < n; ++i) {
        TypeId tid = m_typeOrder[i];
        auto& meta = m_structs[tid];
        if (meta.astDecl != nullptr) {
            auto anns = checkAnnotations(meta.astDecl->annotations, meta.sourceFile, &meta.dslMarkers);
            if (!anns.empty()) {
                mod.typeAnnotations[tid] = std::move(anns);
            }
        }
    }

    if (checkNoStructCycles()) {
        for (size_t pass = 0; pass < m_typeOrder.size(); ++pass) {
            m_types.refreshCompositeLayouts();
            for (TypeId sid : m_typeOrder) {
                TypeKind sk = m_types.get(sid).kind;
                if (sk == TypeKind::Struct) {
                    m_types.finalizeStructLayout(sid, m_types.get(sid).fields);
                } else if (sk == TypeKind::Class) {
                    m_types.finalizeClassLayout(sid, m_types.get(sid).fields);
                } else if (sk == TypeKind::Enum) {
                    m_types.finalizeEnumLayout(sid, m_types.get(sid).enumVariants);
                }
            }
            m_types.refreshCompositeLayouts();
        }
    } else {
        m_types.refreshCompositeLayouts();
    }

    auto registerFuncSig = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        hf.id = id;
        m_funcSigs.push_back(std::move(sig));
        mod.functions.push_back(std::move(hf));
        return id;
    };

    // 第五步：注册顶层函数（prelude + 依赖 + 用户函数）
    for (size_t i = 0, n = m_typeOrder.size(); i < n; ++i) {
        TypeId tid = m_typeOrder[i];
        auto& meta = m_structs[tid];
        if (meta.isDep && meta.isSingleton && meta.depSingletonGetFuncId == INVALID_LIR_ID) {
            std::string ns = meta.ownerNamespace.empty() ? meta.ownerModule : meta.ownerNamespace;
            std::string tname = m_types.get(tid).mangleName;
            FuncSig ssig;
            ssig.name = "__yk_sget_" + tname;
            ssig.sourceFile = meta.sourceFile;
            ssig.visibility = AstVisibility::Public;
            ssig.returnType = tid;
            ssig.returnTypeKnown = true;
            ssig.ownerModule = meta.ownerModule;
            ssig.ownerNamespace = ns;
            ssig.ownerFileId = meta.ownerFileId;
            ssig.isDep = true;
            ssig.exportSymbolKey = ns + "::__sget." + tname + "()->" + canonicalTypeSigString(tid);
            ssig.sigHash = computeFuncSigHash(ssig);
            HirFunction shf;
            shf.sourceFile = meta.sourceFile;
            shf.ownerNamespace = ns;
            shf.name = ssig.name;
            shf.returnType = tid;
            shf.isImported = true;
            shf.importModule = meta.ownerModule;
            shf.exportSymbolKey = ssig.exportSymbolKey;
            shf.sigHash = ssig.sigHash;
            meta.depSingletonGetFuncId = registerFuncSig(std::move(ssig), std::move(shf));
        }
    }

    for (size_t i = 0; i < m_allFuncs.size(); ++i) {
        const auto& f = *m_allFuncs[i];
        const std::string& file = m_funcFiles[i];
        const FileScope* ffs = fileScopeByPath(file);
        const std::string fOwnerMod = (ffs != nullptr) ? ffs->moduleName : m_moduleName;
        const std::string fOwnerNs = (ffs != nullptr) ? ffs->namespaceName : m_moduleName;
        const uint32_t fOwnerFid = (ffs != nullptr) ? ffs->fileId : 0u;
        const bool fIsDep = (ffs != nullptr && ffs->isDep);
        validateSuspendFuncDecl(f, file);
        if (!f.typeParams.empty()) {
            if (!fIsDep && !f.hasReceiver && f.name == "main")
                diagError(file, f.loc, "entry point 'main' cannot declare type parameters");
            for (const auto& ann : f.annotations) {
                if (ann.name == "Native") {
                    diagError(file, ann.loc, "@Native function '" + f.name + "' cannot declare generic type parameters");
                } else if (ann.name == "External") {
                    diagError(file, ann.loc, "@External function '" + f.name + "' cannot declare generic type parameters");
                }
            }
            GenericFuncTemplate gft;
            gft.name = f.name;
            gft.sourceFile = file;
            gft.astDecl = &f;
            gft.isExtension = f.hasReceiver;
            gft.isPublishedApi = hasPublishedApiAnnotation(f.annotations, f.visibility, file);
            gft.ownerModule = fOwnerMod;
            gft.ownerNamespace = fOwnerNs;
            gft.ownerFileId = fOwnerFid;
            gft.isDep = fIsDep;
            registerGenericOverload((f.hasReceiver ? m_genericExtFuncs : m_genericFuncs)[f.name], std::move(gft));
            continue;
        }
        FuncSig sig;
        sig.name = f.name;
        sig.sourceFile = file;
        sig.visibility = f.visibility;
        sig.isPrelude = f.isPrelude;
        sig.isTestEntry = f.isTestEntry;
        sig.isOperator = f.isOperator;
        sig.isInfix = f.isInfix;
        sig.isInline = f.isInline;
        sig.isSuspend = f.isSuspend;
        sig.isPublishedApi = hasPublishedApiAnnotation(f.annotations, f.visibility, file);
        sig.loc = f.loc;
        sig.astDecl = &f;
        sig.ownerModule = fOwnerMod;
        sig.ownerNamespace = fOwnerNs;
        sig.ownerFileId = fOwnerFid;
        sig.isDep = fIsDep;

        HirFunction hf;
        hf.loc = f.loc;
        hf.sourceFile = file;
        hf.ownerNamespace = fOwnerNs;
        hf.name = f.name;
        hf.isInline = f.isInline;
        hf.isSuspend = f.isSuspend;
        hf.isPublishedApi = sig.isPublishedApi;
        hf.isPrelude = f.isPrelude;
        hf.isTestEntry = f.isTestEntry;
        hf.isExprBody = f.isExprBody;

        // 解析 @Native("name") 与 @External("dll", name = "...") 注解
        rejectAlignAnnotation(f.annotations, file);
        rejectInteropAnnotations(f.annotations, file, true, true, false);
        hf.annotations = checkAnnotations(f.annotations, file);

        TypeId extRecvType = INVALID_TYPE_ID;
        if (f.hasReceiver) {
            extRecvType = resolveTypeName(f.receiverType, file);
            sig.isExtension = true;
            sig.receiverType = extRecvType;
            sig.isMutating = f.isMutating;
            hf.isMutating = f.isMutating;
            if (f.isMutating && m_types.isValid(extRecvType) && (m_types.isNullable(extRecvType) || m_types.get(extRecvType).kind != TypeKind::Struct)) {
                diagError(file, f.loc, "'mutating' extension function '" + f.name + "' is only allowed on non-nullable 'struct' receiver");
            }
            sig.name = m_types.nameOf(extRecvType) + "." + f.name;
            hf.name = sig.name;
            sig.paramNames.push_back("this");
            sig.paramTypes.push_back(extRecvType);
            sig.paramDefaults.push_back(nullptr);
            sig.paramIsNoinline.push_back(false);
            sig.paramIsCrossinline.push_back(false);
            sig.externalParamModes.push_back(ExternalParamMode::Value);
            hf.paramIsNoinline.push_back(false);
            hf.paramIsCrossinline.push_back(false);
            hf.externalParamModes.push_back(ExternalParamMode::Value);
            hf.params.push_back(HirParam{0u, f.loc, "this", extRecvType});
        } else if (f.isMutating) {
            diagError(file, f.loc, "'mutating' is only allowed on struct methods or struct extension functions");
        }
        for (const auto& ann : f.annotations) {
            if (ann.name == "Native") {
                if (sig.isNative) {
                    diagError(file, ann.loc, "duplicate @Native annotation on function '" + f.name + "'");
                    continue;
                }
                if (ann.args.size() != 1 || !ann.args[0].name.empty() || !ann.args[0].value || ann.args[0].value->kind != AstExpr::Kind::StringLit || ann.args[0].value->stringValue.empty()) {
                    diagError(file, ann.loc, "@Native expects exactly 1 non-empty string literal argument");
                } else {
                    sig.isNative = true;
                    sig.nativeName = ann.args[0].value->stringValue;
                    hf.isNative = true;
                    hf.nativeName = sig.nativeName;
                }
                if (f.body != nullptr) {
                    diagError(file, f.loc, "@Native function '" + f.name + "' must not have a body");
                }
            } else if (ann.name == "External") {
                if (sig.isExternal) {
                    diagError(file, ann.loc, "duplicate @External annotation on function '" + f.name + "'");
                    continue;
                }
                if (ann.args.empty() || ann.args.size() > 2) {
                    diagError(file, ann.loc, "@External expects 1 or 2 arguments: (dllName[, name = symbolName])");
                } else {
                    bool ok = true;
                    if (!ann.args[0].name.empty() || !ann.args[0].value || ann.args[0].value->kind != AstExpr::Kind::StringLit || ann.args[0].value->stringValue.empty()) {
                        diagError(file, ann.args[0].loc, "@External first argument must be a non-empty DLL name string literal");
                        ok = false;
                    }
                    std::string symName = f.name;
                    if (ann.args.size() == 2) {
                        if (ann.args[1].name != "name" || !ann.args[1].value || ann.args[1].value->kind != AstExpr::Kind::StringLit || ann.args[1].value->stringValue.empty()) {
                            diagError(file, ann.args[1].loc, "@External second argument must be 'name = \"...\"' with a non-empty string literal");
                            ok = false;
                        } else {
                            symName = ann.args[1].value->stringValue;
                        }
                    }
                    if (ok) {
                        sig.isExternal = true;
                        sig.externalDll = ann.args[0].value->stringValue;
                        sig.externalSymbol = symName;
                        hf.isExternal = true;
                        hf.externalDll = sig.externalDll;
                        hf.externalSymbol = sig.externalSymbol;
                    }
                }
                if (f.body != nullptr) {
                    diagError(file, f.loc, "@External function '" + f.name + "' must not have a body");
                }
            }
        }
        if (sig.isNative && sig.isExternal) {
            diagError(file, f.loc, "function '" + f.name + "' cannot be both @Native and @External");
        }
        if (sig.isExternal && (f.isMutating || f.isOverride || f.isOperator || f.isInfix || f.isInline)) {
            diagError(file, f.loc, "@External function '" + f.name + "' cannot use 'mutating', 'override', 'operator', 'infix', or 'inline'");
        }
        if (sig.isNative && f.isInline) {
            diagError(file, f.loc, "@Native function '" + f.name + "' cannot be 'inline'");
        }
        if (sig.isExternal && f.params.size() > 24u) {
            diagError(file, f.loc, "@External function '" + f.name + "' exceeds maximum of 24 parameters");
        }

        auto isAllowedNativeType = [&](TypeId tid, bool isReturn) -> bool {
            if (!m_types.isValid(tid)) {
                return true;
            }
            if (tid == m_types.nullableNothingType()) {
                return isReturn;
            }
            TypeKind tk = m_types.get(tid).kind;
            if (tk == TypeKind::Range) {
                return false;
            }
            if (tk == TypeKind::Nothing || tk == TypeKind::Unit) {
                return isReturn;
            }
            return true;
        };

        for (size_t pi = 0; pi < f.params.size(); ++pi) {
            rejectAlignAnnotation(f.params[pi].annotations, file);
            rejectInteropAnnotations(f.params[pi].annotations, file, false, false, sig.isExternal);
            TypeId pt = resolveTypeName(f.params[pi].type, file);
            if (f.params[pi].isNoinline || f.params[pi].isCrossinline) {
                if (!f.isInline) {
                    diagError(file, f.params[pi].loc, "'noinline' / 'crossinline' can only be used on parameters of an 'inline' function");
                } else if (f.params[pi].isNoinline && f.params[pi].isCrossinline) {
                    diagError(file, f.params[pi].loc, "parameter '" + f.params[pi].name + "' cannot be both 'noinline' and 'crossinline'");
                } else if (m_types.isValid(pt) && m_types.get(m_types.unwrapNullable(pt)).kind != TypeKind::Function) {
                    diagError(file, f.params[pi].loc, "'noinline' / 'crossinline' can only modify a function-typed parameter");
                }
            }
            sig.paramIsNoinline.push_back(f.params[pi].isNoinline);
            sig.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
            hf.paramIsNoinline.push_back(f.params[pi].isNoinline);
            hf.paramIsCrossinline.push_back(f.params[pi].isCrossinline);
            ExternalParamMode pmode = ExternalParamMode::Value;
            if (sig.isExternal) {
                if (f.params[pi].isVararg)
                    diagError(file, f.params[pi].loc, "@External functions cannot have a 'vararg' parameter");
                bool hasMode = false;
                for (const auto& pann : f.params[pi].annotations) {
                    ExternalParamMode curMode = ExternalParamMode::Value;
                    if (pann.name == "Pointer") {
                        curMode = ExternalParamMode::Ptr;
                    } else if (pann.name == "MutablePointer") {
                        curMode = ExternalParamMode::MutPtr;
                    } else if (pann.name == "WideString") {
                        curMode = ExternalParamMode::WStr;
                    } else if (pann.name == "CString") {
                        curMode = ExternalParamMode::CStr;
                    } else {
                        continue;
                    }
                    if (!pann.args.empty()) {
                        diagError(file, pann.loc, "@" + pann.name + " does not accept arguments");
                    }
                    if (hasMode) {
                        diagError(file, pann.loc, "parameter '" + f.params[pi].name + "' cannot combine multiple external passing attributes");
                    } else {
                        hasMode = true;
                        pmode = curMode;
                    }
                }
                if (pmode == ExternalParamMode::MutPtr && f.params[pi].defaultValue != nullptr) {
                    diagError(file, f.params[pi].loc, "@MutablePointer parameter '" + f.params[pi].name + "' cannot have a default value");
                }
                if (m_types.isValid(pt)) {
                    if (pmode == ExternalParamMode::WStr || pmode == ExternalParamMode::CStr) {
                        TypeId base = m_types.unwrapNullable(pt);
                        if (base != m_types.stringType()) {
                            diagError(file, f.params[pi].loc, "@" + std::string(pmode == ExternalParamMode::WStr ? "WideString" : "CString") + " parameter '" + f.params[pi].name + "' must have type 'String' or 'String?'");
                        }
                    } else if (pmode == ExternalParamMode::Ptr || pmode == ExternalParamMode::MutPtr) {
                        TypeId base = m_types.unwrapNullable(pt);
                        const TypeInfo& baseInfo = m_types.get(base);
                        auto baseStructOwnerStd = [&](TypeId tid) {
                            auto sit = m_structs.find(tid);
                            return sit != m_structs.end() && sit->second.ownerModule == "std";
                        };
                        bool isArr = (baseInfo.kind == TypeKind::Class && baseInfo.isBuiltinArray);
                        bool isReadSlice = (baseInfo.kind == TypeKind::Struct && baseInfo.genericBaseName == "Slice" && !baseInfo.genericDisplayArgs.empty() && baseStructOwnerStd(base));
                        bool isMutSlice = (baseInfo.kind == TypeKind::Struct && baseInfo.genericBaseName == "MutableSlice" && !baseInfo.genericDisplayArgs.empty() && baseStructOwnerStd(base));
                        if (pmode == ExternalParamMode::Ptr) {
                            if (isArr) {
                                TypeId elemT = m_types.builtinArrayElemType(base);
                                if (!m_types.isValid(elemT) || !isExternalCompatibleValueType(elemT, true)) {
                                    diagError(file, f.params[pi].loc, "unsupported @Pointer array element type '" + m_types.nameOf(elemT) + "' in @External function");
                                } else {
                                    pmode = ExternalParamMode::PtrArray;
                                }
                            } else if (isReadSlice) {
                                TypeId elemT = baseInfo.genericDisplayArgs[0];
                                if (!m_types.isValid(elemT) || !isExternalCompatibleValueType(elemT, true)) {
                                    diagError(file, f.params[pi].loc, "unsupported @Pointer slice element type '" + m_types.nameOf(elemT) + "' in @External function");
                                } else {
                                    pmode = ExternalParamMode::PtrSlice;
                                }
                            } else if (isMutSlice) {
                                diagError(file, f.params[pi].loc, "@Pointer parameter '" + f.params[pi].name + "' cannot use 'MutableSlice'; use 'Slice' or '.asSlice()'");
                            } else if (!isExternalCompatibleValueType(base, true)) {
                                diagError(file, f.params[pi].loc, "unsupported @Pointer parameter type '" + m_types.nameOf(pt) + "' in @External function");
                            }
                        } else {
                            if (isArr) {
                                TypeId elemT = m_types.builtinArrayElemType(base);
                                if (!m_types.isValid(elemT) || !isExternalCompatibleValueType(elemT, true)) {
                                    diagError(file, f.params[pi].loc, "unsupported @MutablePointer array element type '" + m_types.nameOf(elemT) + "' in @External function");
                                } else {
                                    pmode = ExternalParamMode::MutPtrArray;
                                }
                            } else if (isMutSlice) {
                                TypeId elemT = baseInfo.genericDisplayArgs[0];
                                if (!m_types.isValid(elemT) || !isExternalCompatibleValueType(elemT, true)) {
                                    diagError(file, f.params[pi].loc, "unsupported @MutablePointer slice element type '" + m_types.nameOf(elemT) + "' in @External function");
                                } else {
                                    pmode = ExternalParamMode::MutPtrSlice;
                                }
                            } else if (isReadSlice) {
                                diagError(file, f.params[pi].loc, "@MutablePointer parameter '" + f.params[pi].name + "' cannot use read-only 'Slice'; use 'MutableSlice'");
                            } else if (m_types.isNullable(pt)) {
                                diagError(file, f.params[pi].loc, "@MutablePointer parameter '" + f.params[pi].name + "' cannot be nullable");
                            } else if (!isExternalCompatibleValueType(pt, true)) {
                                diagError(file, f.params[pi].loc, "unsupported @MutablePointer parameter type '" + m_types.nameOf(pt) + "' in @External function");
                            }
                        }
                    } else {
                        TypeId base = m_types.unwrapNullable(pt);
                        if (base == m_types.stringType()) {
                            diagError(file, f.params[pi].loc, "raw 'String' parameter '" + f.params[pi].name + "' is not allowed in @External function; use @WideString or @CString");
                        } else if (m_types.get(pt).kind == TypeKind::InlineArray) {
                            diagError(file, f.params[pi].loc, "'InlineArray' parameter '" + f.params[pi].name + "' cannot be passed by value in @External function; use @Pointer or @MutablePointer");
                        } else if (!isExternalCompatibleValueType(pt, false)) {
                            diagError(file, f.params[pi].loc, "unsupported parameter type '" + m_types.nameOf(pt) + "' in @External function");
                        } else if (m_types.get(pt).kind == TypeKind::Struct && m_types.sizeOf(pt) > 16u) {
                            diagError(file, f.params[pi].loc,
                                      "by-value struct parameter '" + m_types.nameOf(pt) + "' (" + std::to_string(m_types.sizeOf(pt)) + " bytes) exceeds 16-byte limit in @External function; use @Pointer or @MutablePointer");
                        }
                    }
                }
            }
            if (sig.isNative && !isAllowedNativeType(pt, false)) {
                diagError(file, f.params[pi].loc, "unsupported parameter type '" + m_types.nameOf(pt) + "' in @Native function");
            }
            if (f.params[pi].isVararg)
                pt = bindVararg(f, pi, file, pt, f.hasReceiver ? 1u : 0u, sig.varargParamIndex, sig.varargElemType);
            if (!fIsDep) {
                checkSignatureVisibility(pt, f.visibility, sig.isPublishedApi, f.params[pi].loc, file);
            }
            sig.paramNames.push_back(f.params[pi].name);
            sig.paramTypes.push_back(pt);
            sig.paramDefaults.push_back(f.params[pi].defaultValue.get());
            sig.externalParamModes.push_back(pmode);
            hf.externalParamModes.push_back(pmode);
            HirParam hp{static_cast<uint32_t>(f.hasReceiver ? pi + 1 : pi), f.params[pi].loc, f.params[pi].name, pt, pmode};
            hp.annotations = checkAnnotations(f.params[pi].annotations, file);
            hf.params.push_back(std::move(hp));
        }
        if (f.hasReturnType) {
            sig.returnType = resolveTypeName(f.returnType, file);
            sig.returnTypeKnown = true;
            if (!fIsDep) {
                checkSignatureVisibility(sig.returnType, f.visibility, sig.isPublishedApi, f.loc, file);
            }
        } else if (!f.strippedInferredReturnSig.empty()) {
            sig.returnType = resolveLogicalTypeSignature(f.strippedInferredReturnSig, file);
            sig.returnTypeKnown = m_types.isValid(sig.returnType);
        } else if (!f.isExprBody) {
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
        }
        if (sig.isNative && !isAllowedNativeType(sig.returnType, true)) {
            diagError(file, f.loc, "unsupported return type '" + m_types.nameOf(sig.returnType) + "' in @Native function");
        }
        if (sig.isNative && !fIsDep && !(fOwnerMod == "std" && sig.nativeName.rfind("yk.", 0) == 0)) {
            for (size_t pi = 0; pi < hf.params.size(); ++pi) {
                checkNativeSignature(hf.params[pi].type, hf.params[pi].loc, file);
            }
            checkNativeSignature(sig.returnType, f.loc, file);
        }
        if (sig.isExternal && m_types.isValid(sig.returnType) && sig.returnType != m_types.unitType()) {
            TypeId rbase = m_types.unwrapNullable(sig.returnType);
            if (rbase == m_types.stringType()) {
                diagError(file, f.loc, "@External function '" + f.name + "' cannot return 'String'");
            } else if (m_types.get(sig.returnType).kind == TypeKind::InlineArray) {
                diagError(file, f.loc, "@External function '" + f.name + "' cannot return 'InlineArray' by value");
            } else if (!isExternalCompatibleValueType(sig.returnType, false)) {
                diagError(file, f.loc, "unsupported return type '" + m_types.nameOf(sig.returnType) + "' in @External function");
            } else if (m_types.get(sig.returnType).kind == TypeKind::Struct && m_types.sizeOf(sig.returnType) > 16u) {
                diagError(file, f.loc, "by-value struct return type '" + m_types.nameOf(sig.returnType) + "' (" + std::to_string(m_types.sizeOf(sig.returnType)) + " bytes) exceeds 16-byte limit in @External function");
            }
        }
        if (!sig.isNative && !sig.isExternal && f.body == nullptr) {
            if (fOwnerMod == "std" && f.name == "panic") {
                sig.isBuiltin = true;
                hf.isBuiltin = true;
            } else if (!fIsDep || f.isInline) {
                diagError(file, f.loc, "function '" + f.name + "' must have a body");
            }
        }
        hf.returnType = sig.returnType;

        if (f.hasReceiver) {
            auto extIt = m_extFuncs.find(f.name);
            if (extIt != m_extFuncs.end()) {
                for (uint32_t prevId : extIt->second) {
                    const auto& prev = m_funcSigs[prevId];
                    bool sameScope = (prev.ownerNamespace == sig.ownerNamespace) && !(prev.visibility == AstVisibility::Private && sig.visibility == AstVisibility::Private && prev.ownerFileId != sig.ownerFileId);
                    if (sameScope && prev.paramTypes == sig.paramTypes) {
                        diagError(file, f.loc, "conflicting overloads for extension function '" + f.name + "'");
                        break;
                    }
                }
            }
            uint32_t fid = registerFuncSig(std::move(sig), std::move(hf));
            if (f.name != "<invalid>") {
                m_extFuncs[f.name].push_back(fid);
            }
            continue;
        }

        if (!f.isPrelude) {
            auto overIt = m_funcOverloads.find(f.name);
            if (overIt != m_funcOverloads.end()) {
                if (f.name == "main" && !fIsDep) {
                    for (uint32_t prevId : overIt->second) {
                        if (!m_funcSigs[prevId].isDep && m_funcSigs[prevId].ownerModule == sig.ownerModule) {
                            diagError(file, f.loc, "duplicate entry point 'main' in module");
                            break;
                        }
                    }
                } else {
                    for (uint32_t prevId : overIt->second) {
                        const auto& prev = m_funcSigs[prevId];
                        if (prev.isPrelude && prev.paramTypes == sig.paramTypes) {
                            diagError(file, f.loc, "cannot redeclare prelude function '" + f.name + "'");
                            break;
                        }
                        bool sameScope = (prev.ownerNamespace == sig.ownerNamespace) && !(prev.visibility == AstVisibility::Private && sig.visibility == AstVisibility::Private && prev.ownerFileId != sig.ownerFileId);
                        if (sameScope && prev.paramTypes == sig.paramTypes) {
                            diagError(file, f.loc, "conflicting overloads for function '" + f.name + "'");
                            break;
                        }
                    }
                }
            }
            if (f.name == "main" && !fIsDep) {
                if (fOwnerNs != m_moduleName) {
                    diagError(file, f.loc, "entry point 'main' is only allowed in the module root namespace");
                }
                if (sig.isNative || sig.isExternal) {
                    diagError(file, f.loc, "entry point 'main' cannot be @Native or @External");
                }
                if (!f.params.empty()) {
                    diagError(file, f.loc, "'main' must not take any parameters");
                }
                if (sig.returnTypeKnown && sig.returnType != m_types.unitType() && sig.returnType != m_types.intType() && m_types.isValid(sig.returnType)) {
                    diagError(file, f.loc, "'main' must return 'Unit' or 'Int'");
                }
            }
        }

        uint32_t fid = registerFuncSig(std::move(sig), std::move(hf));
        if (f.name != "<invalid>") {
            m_funcOverloads[f.name].push_back(fid);
        }
    }
}

bool TypeChecker::resolvePropertyDelegate(TypeId delegateType, bool isVal, TypeId expectedPropType, SourceLoc loc, const std::string& file, uint32_t& outGetFn, uint32_t& outSetFn, bool& outSetMutating, TypeId& outPropType) {
    outGetFn = INVALID_LIR_ID;
    outSetFn = INVALID_LIR_ID;
    outSetMutating = false;
    outPropType = INVALID_TYPE_ID;
    if (!m_types.isValid(delegateType)) {
        return false;
    }
    auto sit = m_structs.find(delegateType);
    if (sit == m_structs.end()) {
        diagError(file, loc, "delegate type '" + m_types.nameOf(delegateType) + "' must provide 'operator fun getValue()'");
        return false;
    }
    const auto& dMeta = sit->second;
    auto git = dMeta.methodOverloads.find("getValue");
    if (git != dMeta.methodOverloads.end()) {
        for (uint32_t mid : git->second) {
            const auto& msig = m_funcSigs[mid];
            if (dMeta.isOperatorMethod(mid, msig) && msig.paramTypes.size() == 1 && !msig.isMutating) {
                outGetFn = mid;
                break;
            }
        }
    }
    if (outGetFn == INVALID_LIR_ID) {
        diagError(file, loc, "delegate type '" + m_types.nameOf(delegateType) + "' must define 'operator fun getValue()'");
        return false;
    }
    TypeId retType = m_funcSigs[outGetFn].returnType;
    if (auto lrit = dMeta.logicalMethodRetTypes.find(outGetFn); lrit != dMeta.logicalMethodRetTypes.end() && m_types.isValid(lrit->second)) {
        retType = lrit->second;
    }
    if (m_types.isValid(expectedPropType)) {
        if (m_types.isValid(retType) && !m_types.isSubtype(retType, expectedPropType)) {
            diagError(file, loc, "delegate 'getValue()' return type '" + m_types.nameOf(retType) + "' does not match property type '" + m_types.nameOf(expectedPropType) + "'");
        }
        outPropType = expectedPropType;
    } else {
        if (!m_types.isValid(retType) || retType == m_types.nothingType()) {
            diagError(file, loc, "cannot infer delegated property type from 'getValue()'");
            return false;
        }
        outPropType = retType;
    }

    if (!isVal) {
        auto setIt = dMeta.methodOverloads.find("setValue");
        if (setIt != dMeta.methodOverloads.end()) {
            for (uint32_t mid : setIt->second) {
                const auto& msig = m_funcSigs[mid];
                TypeId setParamTy = (msig.paramTypes.size() == 2) ? msig.paramTypes[1] : INVALID_TYPE_ID;
                if (auto lpit = dMeta.logicalMethodParamTypes.find(mid); lpit != dMeta.logicalMethodParamTypes.end() && lpit->second.size() == 2 && m_types.isValid(lpit->second[1])) {
                    setParamTy = lpit->second[1];
                }
                if (dMeta.isOperatorMethod(mid, msig) && msig.paramTypes.size() == 2 && m_types.isValid(setParamTy) && m_types.isSubtype(outPropType, setParamTy)) {
                    outSetFn = mid;
                    outSetMutating = msig.isMutating;
                    break;
                }
            }
        }
        if (outSetFn == INVALID_LIR_ID) {
            diagError(file, loc, "delegate type '" + m_types.nameOf(delegateType) + "' for 'var' property must define 'operator fun setValue(value: " + m_types.nameOf(outPropType) + ")'");
            return false;
        }
    }
    return true;
}

void TypeChecker::resolveOneTypeDelegatedProperties(TypeId tid, bool preserveOuterState, HirModule& mod) {
    if (m_types.get(tid).kind != TypeKind::Class) {
        return;
    }
    auto& meta = m_structs[tid];
    auto registerSynth = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        sig.ownerModule = meta.ownerModule;
        sig.ownerNamespace = meta.ownerNamespace;
        sig.ownerFileId = meta.ownerFileId;
        sig.isDep = meta.isDep;
        hf.id = id;
        hf.ownerNamespace = meta.ownerNamespace;
        m_funcSigs.push_back(std::move(sig));
        mod.functions.push_back(std::move(hf));
        if (m_funcChecked.size() <= id) {
            m_funcChecked.resize(id + 1, false);
        }
        return id;
    };
    const auto& st = *meta.astDecl;
    const std::string& file = meta.sourceFile;
    const SymEnvironment symEnv = enterOwnerSymEnvironment(&st, file);

    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (!pm.isDelegated || pm.astField == nullptr || (pm.astField->delegateExpr == nullptr && !(meta.isDep && !pm.astField->strippedDelegateTypeSig.empty()))) {
            continue;
        }
        const auto& bf = *pm.astField;
        TypeId delType = INVALID_TYPE_ID;
        SymTypeId delSym = INVALID_SYM_TYPE_ID;
        if (bf.delegateExpr == nullptr && meta.isDep && !bf.strippedDelegateTypeSig.empty()) {
            delType = resolveLogicalTypeSignature(bf.strippedDelegateTypeSig, file);
            delSym = independentConcreteSym(delType);
        } else {
            std::unique_ptr<HirExpr> delProbe;
            if (preserveOuterState) {
                std::string savedFile = m_currentFile;
                bool savedSuppress = m_suppressImportRecording;
                m_currentFile = file;
                m_suppressImportRecording = meta.isDep;
                pushScope();
                for (const auto& pp : st.primaryParams) {
                    LocalBinding lb;
                    lb.id = allocLocalId();
                    lb.isParam = true;
                    lb.isVal = true;
                    lb.type = resolveTypeName(pp.type, file);
                    lb.symType = m_symTypeActive ? resolveSymTypeName(pp.type, file) : concreteSym(lb.type);
                    declareLocal(pp.name, lb, pp.loc);
                }
                delProbe = checkExpr(*bf.delegateExpr, INVALID_TYPE_ID, false);
                popScope();
                m_suppressImportRecording = savedSuppress;
                m_currentFile = savedFile;
            } else {
                // 在主构造参数作用域下推断委托表达式类型
                FuncCheckState saved = std::move(m_state);
                std::string savedFile = m_currentFile;
                bool savedSuppress = m_suppressImportRecording;
                m_state = FuncCheckState{};
                m_currentFile = file;
                m_suppressImportRecording = meta.isDep;
                pushScope();
                for (const auto& pp : st.primaryParams) {
                    LocalBinding lb;
                    lb.id = m_state.nextLocalId++;
                    lb.isParam = true;
                    lb.isVal = true;
                    lb.type = resolveTypeName(pp.type, file);
                    lb.symType = m_symTypeActive ? resolveSymTypeName(pp.type, file) : concreteSym(lb.type);
                    declareLocal(pp.name, lb, pp.loc);
                }
                delProbe = checkExpr(*bf.delegateExpr, INVALID_TYPE_ID, false);
                popScope();
                m_suppressImportRecording = savedSuppress;
                m_currentFile = savedFile;
                m_state = std::move(saved);
            }
            delType = delProbe ? delProbe->type : m_types.invalidType();
            delSym = delProbe ? symTypeOf(*delProbe) : INVALID_SYM_TYPE_ID;
        }
        uint32_t getFn = INVALID_LIR_ID;
        uint32_t setFn = INVALID_LIR_ID;
        bool setMut = false;
        TypeId propType = INVALID_TYPE_ID;
        if (!resolvePropertyDelegate(delType, bf.isVal, pm.type, bf.loc, file, getFn, setFn, setMut, propType)) {
            continue;
        }
        isTypeVisibleAndDegradeAnon(propType, pm.visibility, bf.loc, file);
        auto updatedFields = m_types.get(tid).fields;
        uint32_t fidx = static_cast<uint32_t>(updatedFields.size());
        updatedFields.push_back(StructFieldInfo{"$delegate_" + pm.name, delType, 0u, 0u, false, false});
        m_types.finalizeClassLayout(tid, std::move(updatedFields));

        pm.type = propType;
        if (!m_symTypes.isValid(pm.symType)) {
            pm.symType = m_symTypeActive ? funcResultSymType(getFn, delSym, propType) : concreteSym(propType);
        }
        if (meta.fieldSymTypes.size() <= fidx) {
            meta.fieldSymTypes.resize(static_cast<size_t>(fidx) + 1u, INVALID_SYM_TYPE_ID);
        }
        meta.fieldSymTypes[fidx] = delSym;
        pm.delegateType = delType;
        pm.delegateFieldIndex = fidx;
        pm.delegateGetFuncId = getFn;
        pm.delegateSetFuncId = setFn;
        pm.delegateSetMutating = setMut;
        pm.hasCustomGetter = true;
        pm.hasCustomSetter = !bf.isVal;

        // 合成 getter: this.$delegate_p.getValue()
        {
            FuncSig gsig;
            gsig.name = m_types.get(tid).mangleName + ".<get-" + pm.name + ">";
            gsig.sourceFile = file;
            gsig.visibility = pm.visibility;
            gsig.isClassMethod = true;
            gsig.ownerStructType = tid;
            gsig.loc = bf.loc;
            gsig.paramNames = {"this"};
            gsig.paramTypes = {tid};
            gsig.paramDefaults = {nullptr};
            gsig.returnType = propType;
            gsig.returnTypeKnown = true;

            auto thisRef = std::make_unique<HirExpr>();
            thisRef->kind = HirExpr::Kind::ParamRef;
            thisRef->loc = bf.loc;
            thisRef->type = tid;
            thisRef->symbolId = 0u;
            auto delGet = std::make_unique<HirExpr>();
            delGet->kind = HirExpr::Kind::ClassFieldAccess;
            delGet->loc = bf.loc;
            delGet->type = delType;
            delGet->object = std::move(thisRef);
            delGet->fieldIndex = fidx;
            auto callGet = std::make_unique<HirExpr>();
            callGet->kind = HirExpr::Kind::MethodCall;
            callGet->loc = bf.loc;
            callGet->symbolId = getFn;
            callGet->type = m_funcSigs[getFn].returnType;
            callGet->object = std::move(delGet);
            std::unique_ptr<HirExpr> retExpr = std::move(callGet);
            if (m_types.isValid(retExpr->type) && retExpr->type != propType && !m_types.isSubtype(retExpr->type, propType) && m_types.isReference(retExpr->type) && m_types.isReference(propType)) {
                auto cast = std::make_unique<HirExpr>();
                cast->kind = HirExpr::Kind::UncheckedRefCast;
                cast->loc = bf.loc;
                cast->type = propType;
                cast->operand = std::move(retExpr);
                retExpr = std::move(cast);
            }
            auto ret = std::make_unique<HirExpr>();
            ret->kind = HirExpr::Kind::Return;
            ret->loc = bf.loc;
            ret->type = m_types.nothingType();
            ret->returnValue = coerceExprToType(std::move(retExpr), propType, bf.loc, nullptr);
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = bf.loc;
            stExpr->expr = std::move(ret);
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = bf.loc;
            blk->type = m_types.unitType();
            blk->stmts.push_back(std::move(stExpr));

            HirFunction ghf;
            ghf.loc = bf.loc;
            ghf.sourceFile = file;
            ghf.name = gsig.name;
            ghf.isClassMethod = true;
            ghf.ownerStructType = tid;
            ghf.params = {HirParam{0u, bf.loc, "this", tid}};
            ghf.returnType = propType;
            ghf.body = std::move(blk);
            ghf.localCount = 1u;
            pm.getterFuncId = registerSynth(std::move(gsig), std::move(ghf));
            m_funcChecked[pm.getterFuncId] = true;
        }

        // 合成 setter: this.$delegate_p.setValue(v)
        if (!bf.isVal && setFn != INVALID_LIR_ID) {
            FuncSig ssig;
            ssig.name = m_types.get(tid).mangleName + ".<set-" + pm.name + ">";
            ssig.sourceFile = file;
            ssig.visibility = pm.setterVisibility;
            ssig.isClassMethod = true;
            ssig.ownerStructType = tid;
            ssig.loc = bf.loc;
            ssig.paramNames = {"this", "value"};
            ssig.paramTypes = {tid, propType};
            ssig.paramDefaults = {nullptr, nullptr};
            ssig.returnType = m_types.unitType();
            ssig.returnTypeKnown = true;

            auto callSet = std::make_unique<HirExpr>();
            callSet->kind = HirExpr::Kind::MethodCall;
            callSet->loc = bf.loc;
            callSet->symbolId = setFn;
            callSet->type = m_types.unitType();
            auto valRef = std::make_unique<HirExpr>();
            valRef->kind = HirExpr::Kind::ParamRef;
            valRef->loc = bf.loc;
            valRef->type = propType;
            valRef->symbolId = 1u;
            callSet->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(valRef), m_funcSigs[setFn].paramTypes[1], bf.loc, nullptr)});
            if (setMut) {
                callSet->isMutatingCall = true;
                callSet->mutatingLValue.rootKind = HirLValue::RootKind::Local;
                callSet->mutatingLValue.rootId = 0u;
                callSet->mutatingLValue.rootType = tid;
                HirLValueStep step;
                step.kind = HirLValueStep::Kind::ClassField;
                step.loc = bf.loc;
                step.fieldIndex = fidx;
                step.resultType = delType;
                callSet->mutatingLValue.steps.push_back(std::move(step));
            } else {
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = bf.loc;
                thisRef->type = tid;
                thisRef->symbolId = 0u;
                auto delGet = std::make_unique<HirExpr>();
                delGet->kind = HirExpr::Kind::ClassFieldAccess;
                delGet->loc = bf.loc;
                delGet->type = delType;
                delGet->object = std::move(thisRef);
                delGet->fieldIndex = fidx;
                callSet->object = std::move(delGet);
            }
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = bf.loc;
            stExpr->expr = std::move(callSet);
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = bf.loc;
            blk->type = m_types.unitType();
            blk->stmts.push_back(std::move(stExpr));

            HirFunction shf;
            shf.loc = bf.loc;
            shf.sourceFile = file;
            shf.name = ssig.name;
            shf.isClassMethod = true;
            shf.ownerStructType = tid;
            shf.params = {HirParam{0u, bf.loc, "this", tid}, HirParam{1u, bf.loc, "value", propType}};
            shf.returnType = m_types.unitType();
            shf.body = std::move(blk);
            shf.localCount = 2u;
            pm.setterFuncId = registerSynth(std::move(ssig), std::move(shf));
            m_funcChecked[pm.setterFuncId] = true;
        }
    }
    m_types.refreshCompositeLayouts();
}

void TypeChecker::inferOneTypeUntypedProperties(TypeId tid, HirModule& mod) {
    auto sit = m_structs.find(tid);
    if (sit == m_structs.end() || sit->second.astDecl == nullptr) {
        return;
    }
    auto& meta = sit->second;
    const auto& st = *meta.astDecl;
    const std::string& file = meta.sourceFile;
    bool isClass = (m_types.get(tid).kind == TypeKind::Class);

    const SymEnvironment symEnv = enterOwnerSymEnvironment(&st, file);
    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (pm.astField == nullptr || pm.isDelegated || pm.isConst || m_types.isValid(pm.type)) {
            continue;
        }
        const auto& bf = *pm.astField;
        if (bf.hasTypeAnnot) {
            continue;
        }
        if (bf.initExpr != nullptr) {
            FuncCheckState saved = std::move(m_state);
            std::string savedFile = m_currentFile;
            bool savedSuppress = m_suppressImportRecording;
            m_state = FuncCheckState{};
            m_currentFile = file;
            m_suppressImportRecording = meta.isDep;
            if (!saved.activeLocalTypes.empty()) {
                size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
                m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
                m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
                m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
                m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
                m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
            }
            m_state.currentStructType = tid;
            pushScope();
            for (const auto& pp : st.primaryParams) {
                LocalBinding lb;
                lb.id = m_state.nextLocalId++;
                lb.isParam = true;
                lb.isVal = true;
                lb.type = resolveTypeName(pp.type, file);
                lb.symType = m_symTypeActive ? resolveSymTypeName(pp.type, file) : concreteSym(lb.type);
                declareLocal(pp.name, lb, pp.loc);
            }
            auto inf = checkExpr(*bf.initExpr, INVALID_TYPE_ID, false);
            popScope();
            m_suppressImportRecording = savedSuppress;
            m_currentFile = savedFile;
            if (!m_state.activeLocalTypes.empty()) {
                saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
                saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
            }
            m_state = std::move(saved);
            if (m_types.isValid(inf->type) && inf->type != m_types.nothingType()) {
                pm.type = inf->type;
                if (m_symTypeActive) {
                    pm.symType = m_symTypes.isValid(inf->symType) ? inf->symType : m_symTypes.unknown();
                } else {
                    pm.symType = concreteSym(pm.type);
                }
                if (pm.hasBackingField && pm.physicalFieldIndex != INVALID_LIR_ID) {
                    if (meta.fieldSymTypes.size() <= pm.physicalFieldIndex) {
                        meta.fieldSymTypes.resize(static_cast<size_t>(pm.physicalFieldIndex) + 1u, INVALID_SYM_TYPE_ID);
                    }
                    meta.fieldSymTypes[pm.physicalFieldIndex] = pm.symType;
                }
                // 同步已提前创建的共享泛型视图副本上的物理与逻辑属性类型，避免直接读取时 pm.type 或 logicalFieldTypes 缺失
                std::vector<TypeId> viewsToUpdate;
                for (const auto& [vtid, vmeta] : m_structs) {
                    if (vtid != tid && m_types.canonicalOf(vtid) == tid) {
                        viewsToUpdate.push_back(vtid);
                    }
                }
                for (TypeId vtid : viewsToUpdate) {
                    auto& vmeta = m_structs[vtid];
                    auto vpit = vmeta.props.find(pname);
                    if (vpit != vmeta.props.end() && !m_types.isValid(vpit->second.type)) {
                        vpit->second.type = pm.type;
                        vpit->second.symType = pm.symType;
                    }
                    if (m_symTypes.isValid(pm.symType) && !m_symTypes.containsUnproven(pm.symType)) {
                        auto vArgs = m_types.get(vtid).genericDisplayArgs;
                        TypeId lft = symTypeToTypeId(pm.symType, symDeclOf(&st), vArgs, bf.loc, file);
                        if (m_types.isValid(lft)) {
                            m_structs[vtid].logicalFieldTypes[pname] = lft;
                        }
                    } else if (m_symTypes.isValid(pm.symType) && m_symTypes.containsInstDependent(pm.symType) && !m_symTypes.containsUnknown(pm.symType) && !m_structs[vtid].logicalFieldTypes.contains(pname) && bf.initExpr != nullptr) {
                        // 对在推断完成前已创建的共享视图，补算实例级逻辑字段类型以同步 rep-inst: 证据
                        FuncCheckState savedVSt = std::move(m_state);
                        std::string savedVFile = m_currentFile;
                        bool savedVSuppress = m_suppressImportRecording;
                        GenericTypeArgScope vScope;
                        const auto& vArgs = m_types.get(vtid).genericDisplayArgs;
                        for (size_t pi = 0; pi < st.typeParams.size() && pi < vArgs.size(); ++pi) {
                            vScope.bindings[st.typeParams[pi].name] = vArgs[pi];
                        }
                        m_typeParamStack.push_back(std::move(vScope));
                        m_state = FuncCheckState{};
                        m_currentFile = file;
                        m_suppressImportRecording = true;
                        m_state.currentStructType = vtid;
                        pushScope();
                        for (const auto& pp : st.primaryParams) {
                            LocalBinding lb;
                            lb.id = m_state.nextLocalId++;
                            lb.isParam = true;
                            lb.isVal = true;
                            lb.type = resolveTypeName(pp.type, file);
                            declareLocal(pp.name, lb, pp.loc);
                        }
                        auto vInf = checkExpr(*bf.initExpr, INVALID_TYPE_ID, false);
                        popScope();
                        m_suppressImportRecording = savedVSuppress;
                        m_currentFile = savedVFile;
                        m_state = std::move(savedVSt);
                        m_typeParamStack.pop_back();
                        if (m_types.isValid(vInf->type) && vInf->type != m_types.nothingType()) {
                            m_structs[vtid].logicalFieldTypes[pname] = vInf->type;
                        }
                    }
                }
                isTypeVisibleAndDegradeAnon(pm.type, pm.visibility, bf.loc, file);
                if (pm.hasBackingField) {
                    auto updated = m_types.get(tid).fields;
                    if (pm.physicalFieldIndex < updated.size()) {
                        updated[pm.physicalFieldIndex].type = pm.type;
                        if (isClass) {
                            m_types.finalizeClassLayout(tid, std::move(updated));
                        } else {
                            m_types.finalizeStructLayout(tid, std::move(updated));
                        }
                    }
                }
                if (pm.hasCustomGetter && pm.getterFuncId != INVALID_LIR_ID && pm.getterFuncId < m_funcSigs.size() && !m_funcSigs[pm.getterFuncId].returnTypeKnown) {
                    m_funcSigs[pm.getterFuncId].returnType = pm.type;
                    m_funcSigs[pm.getterFuncId].returnSymType = pm.symType;
                    m_funcSigs[pm.getterFuncId].returnTypeKnown = true;
                    if (pm.getterFuncId < mod.functions.size()) {
                        mod.functions[pm.getterFuncId].returnType = pm.type;
                        if (m_symTypeActive) {
                            fillFuncLogicalKeysFromSym(mod.functions[pm.getterFuncId], m_funcSigs[pm.getterFuncId].paramSymTypes, pm.symType, false);
                        }
                    }
                }
                if (pm.hasCustomSetter && pm.setterFuncId != INVALID_LIR_ID && pm.setterFuncId < m_funcSigs.size() && m_funcSigs[pm.setterFuncId].paramTypes.size() >= 2) {
                    m_funcSigs[pm.setterFuncId].paramTypes[1] = pm.type;
                    if (m_funcSigs[pm.setterFuncId].paramSymTypes.size() >= 2) {
                        m_funcSigs[pm.setterFuncId].paramSymTypes[1] = pm.symType;
                    }
                    if (pm.setterFuncId < mod.functions.size() && mod.functions[pm.setterFuncId].params.size() >= 2) {
                        mod.functions[pm.setterFuncId].params[1].type = pm.type;
                        if (m_symTypeActive) {
                            fillFuncLogicalKeysFromSym(mod.functions[pm.setterFuncId], m_funcSigs[pm.setterFuncId].paramSymTypes, m_funcSigs[pm.setterFuncId].returnSymType, false);
                        }
                    }
                }
            } else {
                diagError(file, bf.loc, "cannot infer type for property '" + bf.name + "'");
            }
        } else if (!bf.getter.present) {
            diagError(file, bf.loc, "property '" + bf.name + "' must declare a type or initializer");
        }
    }
}

void TypeChecker::inferUntypedMemberProperties(HirModule& mod) {
    for (size_t i = 0, n = m_typeOrder.size(); i < n; ++i) {
        TypeId tid = m_typeOrder[i];
        bool pushed = false;
        bool savedInGen = m_inGenericInstantiation;
        auto sit = m_structs.find(tid);
        if (sit != m_structs.end() && !sit->second.typeParamBindings.empty()) {
            m_typeParamStack.push_back(GenericTypeArgScope{sit->second.typeParamBindings});
            m_inGenericInstantiation = true;
            pushed = true;
        }
        inferOneTypeUntypedProperties(tid, mod);
        if (pushed) {
            m_inGenericInstantiation = savedInGen;
            m_typeParamStack.pop_back();
        }
    }
    m_types.refreshCompositeLayouts();
}

void TypeChecker::resolveDelegatedMemberProperties(HirModule& mod) {
    // 按索引遍历，避免委托属性解析期间触发泛型实例化向 m_typeOrder 追加元素导致迭代器失效
    for (size_t i = 0, n = m_typeOrder.size(); i < n; ++i) {
        TypeId tid = m_typeOrder[i];
        bool pushed = false;
        bool savedInGen = m_inGenericInstantiation;
        auto sit = m_structs.find(tid);
        if (sit != m_structs.end() && !sit->second.typeParamBindings.empty()) {
            m_typeParamStack.push_back(GenericTypeArgScope{sit->second.typeParamBindings});
            m_inGenericInstantiation = true;
            pushed = true;
        }
        resolveOneTypeDelegatedProperties(tid, false, mod);
        if (pushed) {
            m_inGenericInstantiation = savedInGen;
            m_typeParamStack.pop_back();
        }
    }
    m_types.refreshCompositeLayouts();
}

void TypeChecker::checkInterfaceDefaults(HirModule& mod) {
    auto pushIfaceThis = [&](TypeId iid, const LocalBinding& self) {
        EnclosingThisCtx ctx{iid, m_state.scopes.size() - 1, self.id, true, true, false, false};
        ctx.symType = self.symType;
        m_state.enclosingThisStack.push_back(std::move(ctx));
    };
    for (size_t index = 0; index < m_ifaceOrder.size(); ++index) {
        const TypeId iid = m_ifaceOrder[index];
        auto& im = m_interfaces[iid];
        if (im.isDep) {
            continue;
        }
        const std::string& file = im.sourceFile;
        const SymEnvironment symEnv = enterOwnerSymEnvironment(im.astDecl, file, iid);
        const bool savedInGen = m_inGenericInstantiation;
        m_typeParamStack.push_back(interfaceTypeScope(iid));
        m_inGenericInstantiation = savedInGen || !m_typeParamStack.back().bindings.empty();

        // 检查接口默认方法体
        for (const auto& ms : im.abstractMethods) {
            if (!ms.hasDefault || ms.defaultFuncId == INVALID_LIR_ID || ms.astDecl == nullptr) {
                continue;
            }
            uint32_t funcId = ms.defaultFuncId;
            if (funcId < m_funcChecked.size() && m_funcChecked[funcId]) {
                continue;
            }
            if (m_funcChecked.size() <= funcId) {
                m_funcChecked.resize(funcId + 1, false);
            }
            m_funcChecked[funcId] = true;

            const auto& m = *ms.astDecl;
            FuncCheckState saved = std::move(m_state);
            std::string savedFile = m_currentFile;
            m_state = FuncCheckState{};
            m_currentFile = file;
            collectBoxedVarDeclsForFunc(m);
            pushScope();

            m_state.currentStructType = iid;
            m_state.inClass = true;
            m_state.inStructMutating = false;
            m_state.inSuspend = m.isSuspend;
            m_state.currentReturnType = m_funcSigs[funcId].returnType;
            m_state.currentReturnSym = m_funcSigs[funcId].returnSymType;
            const std::vector<SymTypeId> paramSyms = m_funcSigs[funcId].paramSymTypes;

            LocalBinding thisLb;
            thisLb.id = m_state.nextLocalId++;
            thisLb.isParam = true;
            thisLb.isVal = true;
            thisLb.type = iid;
            thisLb.symType = m_funcSigs[funcId].ownerSymType;
            declareLocal("this", thisLb, m.loc);
            pushIfaceThis(iid, thisLb);

            for (size_t pi = 0; pi < m.params.size(); ++pi) {
                LocalBinding lb;
                lb.id = m_state.nextLocalId++;
                lb.isParam = true;
                lb.isVal = true;
                lb.type = ms.paramTypes[pi];
                lb.symType = pi + 1u < paramSyms.size() ? paramSyms[pi + 1u] : INVALID_SYM_TYPE_ID;
                declareLocal(m.params[pi].name, lb, m.params[pi].loc);
            }

            if (m.isExprBody && m.body != nullptr) {
                const bool inferOverride = m_funcSigs[funcId].pendingOverrideReturn != INVALID_TYPE_ID;
                auto bodyHir = inferOverride ? checkExpr(*m.body, INVALID_TYPE_ID, false) : checkExpr(*m.body, m_state.currentReturnType, false, m_state.currentReturnSym);
                if (inferOverride) {
                    checkOverrideReturn(iid, file, m, m_state.currentReturnType, bodyHir->type);
                    m_funcSigs[funcId].returnTypeKnown = true;
                } else if (m_types.isValid(m_state.currentReturnType) && m_types.isValid(bodyHir->type) && !m_types.isSubtype(bodyHir->type, m_state.currentReturnType) && bodyHir->type != m_types.nothingType()) {
                    diagError(file, m.body->loc, "return type mismatch in interface default method '" + m.name + "'");
                } else if (m_types.isValid(m_state.currentReturnType) && m_state.currentReturnType != m_types.unitType()) {
                    checkExprSymRelation(*bodyHir, m_state.currentReturnSym, m_state.currentReturnType);
                }
                bodyHir = coerceExprToType(std::move(bodyHir), m_state.currentReturnType, m.body->loc, nullptr);
                mod.functions[funcId].body = std::move(bodyHir);
            } else if (m.body != nullptr) {
                auto bodyHir = checkBlock(*m.body, m_types.unitType(), true);
                if (m_types.isValid(m_state.currentReturnType) && m_state.currentReturnType != m_types.unitType() && m_state.currentReturnType != m_types.nothingType() && !exprAlwaysDiverges(*bodyHir)) {
                    diagError(file, m.loc, "not all code paths return a value in interface default method '" + m.name + "'");
                }
                mod.functions[funcId].body = std::move(bodyHir);
            }
            mod.functions[funcId].localCount = m_state.nextLocalId;
            finishBodyProof(mod.functions[funcId]);
            m_state.enclosingThisStack.pop_back();
            popScope();
            m_currentFile = savedFile;
            m_state = std::move(saved);
        }

        // 检查接口默认计算属性 getter / setter 体
        for (const auto& pname : im.propOrder) {
            const auto& pm = im.abstractProps.at(pname);
            if (pm.astField == nullptr) {
                continue;
            }
            const auto& bf = *pm.astField;
            if (pm.hasDefaultGetter && pm.defaultGetterFuncId != INVALID_LIR_ID && bf.getter.body != nullptr) {
                uint32_t gFuncId = pm.defaultGetterFuncId;
                if (m_funcChecked.size() <= gFuncId) {
                    m_funcChecked.resize(gFuncId + 1, false);
                }
                if (!m_funcChecked[gFuncId]) {
                    m_funcChecked[gFuncId] = true;
                    FuncCheckState saved = std::move(m_state);
                    std::string savedFile = m_currentFile;
                    m_state = FuncCheckState{};
                    m_currentFile = file;
                    collectBoxedVarDeclsForExpr(bf.getter.body.get());
                    pushScope();
                    m_state.currentStructType = iid;
                    m_state.inClass = true;
                    m_state.inAccessor = true;
                    m_state.activePropHasBackingField = false;
                    m_state.activePropType = pm.type;
                    m_state.activePropSymType = pm.symType;
                    m_state.currentReturnType = pm.type;
                    m_state.currentReturnSym = pm.symType;
                    LocalBinding thisLb;
                    thisLb.id = m_state.nextLocalId++;
                    thisLb.isParam = true;
                    thisLb.isVal = true;
                    thisLb.type = iid;
                    thisLb.symType = m_funcSigs[gFuncId].ownerSymType;
                    declareLocal("this", thisLb, bf.getter.loc);
                    pushIfaceThis(iid, thisLb);

                    if (bf.getter.isExprBody) {
                        auto bodyHir = checkExpr(*bf.getter.body, pm.type, false, pm.symType);
                        if (m_types.isValid(pm.type) && m_types.isValid(bodyHir->type) && !m_types.isSubtype(bodyHir->type, pm.type) && bodyHir->type != m_types.nothingType()) {
                            diagError(file, bf.getter.body->loc, "getter return type mismatch in interface property '" + pm.name + "'");
                        } else if (m_types.isValid(pm.type)) {
                            checkExprSymRelation(*bodyHir, pm.symType, pm.type);
                        }
                        mod.functions[gFuncId].body = coerceExprToType(std::move(bodyHir), pm.type, bf.getter.body->loc, nullptr);
                    } else {
                        auto bodyHir = checkBlock(*bf.getter.body, m_types.unitType(), true);
                        if (m_types.isValid(pm.type) && pm.type != m_types.unitType() && pm.type != m_types.nothingType() && !exprAlwaysDiverges(*bodyHir)) {
                            diagError(file, bf.getter.loc, "not all code paths return a value in getter of interface property '" + pm.name + "'");
                        }
                        mod.functions[gFuncId].body = std::move(bodyHir);
                    }
                    mod.functions[gFuncId].localCount = m_state.nextLocalId;
                    finishBodyProof(mod.functions[gFuncId]);
                    m_state.enclosingThisStack.pop_back();
                    popScope();
                    m_currentFile = savedFile;
                    m_state = std::move(saved);
                }
            }
            if (pm.hasDefaultSetter && pm.defaultSetterFuncId != INVALID_LIR_ID && bf.setter.body != nullptr) {
                uint32_t sFuncId = pm.defaultSetterFuncId;
                if (m_funcChecked.size() <= sFuncId) {
                    m_funcChecked.resize(sFuncId + 1, false);
                }
                if (!m_funcChecked[sFuncId]) {
                    m_funcChecked[sFuncId] = true;
                    FuncCheckState saved = std::move(m_state);
                    std::string savedFile = m_currentFile;
                    m_state = FuncCheckState{};
                    m_currentFile = file;
                    collectBoxedVarDeclsForExpr(bf.setter.body.get());
                    pushScope();
                    m_state.currentStructType = iid;
                    m_state.inClass = true;
                    m_state.inAccessor = true;
                    m_state.activePropHasBackingField = false;
                    m_state.activePropType = pm.type;
                    m_state.activePropSymType = pm.symType;
                    m_state.currentReturnType = m_types.unitType();
                    LocalBinding thisLb;
                    thisLb.id = m_state.nextLocalId++;
                    thisLb.isParam = true;
                    thisLb.isVal = true;
                    thisLb.type = iid;
                    thisLb.symType = m_funcSigs[sFuncId].ownerSymType;
                    declareLocal("this", thisLb, bf.setter.loc);
                    pushIfaceThis(iid, thisLb);

                    LocalBinding valLb;
                    valLb.id = m_state.nextLocalId++;
                    valLb.isParam = true;
                    valLb.isVal = true;
                    valLb.type = pm.type;
                    valLb.symType = pm.symType;
                    declareLocal(m_funcSigs[sFuncId].paramNames[1], valLb, bf.setter.loc);

                    if (bf.setter.isExprBody) {
                        auto bodyHir = checkExpr(*bf.setter.body, m_types.unitType(), false);
                        mod.functions[sFuncId].body = std::move(bodyHir);
                    } else {
                        auto bodyHir = checkBlock(*bf.setter.body, m_types.unitType(), true);
                        mod.functions[sFuncId].body = std::move(bodyHir);
                    }
                    mod.functions[sFuncId].localCount = m_state.nextLocalId;
                    finishBodyProof(mod.functions[sFuncId]);
                    m_state.enclosingThisStack.pop_back();
                    popScope();
                    m_currentFile = savedFile;
                    m_state = std::move(saved);
                }
            }
        }
        m_inGenericInstantiation = savedInGen;
        m_typeParamStack.pop_back();
    }
}

void TypeChecker::checkExtensionPropBodies(HirModule& mod) {
    for (const auto& [name, list] : m_extProps) {
        (void)name;
        for (const auto& ep : list) {
            if (!ep.isDep)
                checkExtensionPropBody(ep, mod);
        }
    }
}

void TypeChecker::checkExtensionPropBody(const ExtensionPropMeta& ep, HirModule& mod) {
    const auto ownerType = ep.ownerStructType;
    const bool ownerIsClass = m_types.isValid(ownerType) && m_types.get(ownerType).kind == TypeKind::Class;
    const std::string& file = ep.sourceFile;
    const bool isMember = (ownerType != INVALID_TYPE_ID);
    auto checkAccessor = [&](bool isGetter, uint32_t funcId, const AstPropertyAccessor& acc) {
        if (funcId == INVALID_LIR_ID || acc.body == nullptr) {
            return;
        }
        if (m_funcChecked.size() <= funcId) {
            m_funcChecked.resize(funcId + 1, false);
        }
        if (m_funcChecked[funcId]) {
            return;
        }
        m_funcChecked[funcId] = true;
        // 访问器体检查可能扩容签名表，登记的来源须先取出
        const std::vector<SymTypeId> paramSyms = m_funcSigs[funcId].paramSymTypes;
        const SymTypeId returnSym = m_funcSigs[funcId].returnSymType;
        auto paramSym = [&](size_t index, TypeId type) { return index < paramSyms.size() ? paramSyms[index] : independentConcreteSym(type); };

        FuncCheckState saved = std::move(m_state);
        std::string savedFile = m_currentFile;
        m_state = FuncCheckState{};
        m_currentFile = file;
        collectBoxedVarDeclsForExpr(acc.body.get());
        pushScope();

        if (isMember) {
            m_state.currentStructType = ownerType;
            m_state.inClass = ownerIsClass;
            uint32_t dispatchId = m_state.nextLocalId++;
            m_state.enclosingThisStack.push_back(EnclosingThisCtx{ownerType, m_state.scopes.size() - 1, dispatchId, true, ownerIsClass, false, false, m_types.nameOf(ownerType), "", false, collectDslMarkersForType(ownerType),
                                                                  paramSym(0u, ownerType), currentLexicalPath(), ""});
        }

        m_state.inAccessor = true;
        m_state.activePropHasBackingField = false;
        m_state.activePropType = ep.propType;
        m_state.currentReturnType = isGetter ? ep.propType : m_types.unitType();
        m_state.currentReturnSym = !m_symTypeActive ? INVALID_SYM_TYPE_ID : m_symTypes.isValid(returnSym) ? returnSym : independentConcreteSym(m_state.currentReturnType);

        LocalBinding extLb;
        extLb.id = m_state.nextLocalId++;
        extLb.isParam = true;
        extLb.isVal = true;
        extLb.type = ep.receiverType;
        extLb.symType = paramSym(isMember ? 1u : 0u, ep.receiverType);
        declareLocal("this", extLb, acc.loc);
        bool extIsClass = m_types.isValid(ep.receiverType) && !m_types.isNullable(ep.receiverType) && m_types.get(ep.receiverType).kind == TypeKind::Class;
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{ep.receiverType, m_state.scopes.size() - 1, extLb.id, true, extIsClass, false, false, m_types.nameOf(ep.receiverType), ep.name, false, collectDslMarkersForType(ep.receiverType),
                                                              extLb.symType, currentLexicalPath(), extLb.declCountKey});

        if (!isGetter) {
            std::string pName = acc.paramName.empty() ? "value" : acc.paramName;
            LocalBinding valLb;
            valLb.id = m_state.nextLocalId++;
            valLb.isParam = true;
            valLb.isVal = true;
            valLb.type = ep.propType;
            valLb.symType = paramSym(isMember ? 2u : 1u, ep.propType);
            declareLocal(pName, valLb, acc.loc);
        }

        if (acc.isExprBody) {
            TypeId expected = isGetter ? ep.propType : m_types.unitType();
            auto bodyHir = checkExpr(*acc.body, expected, false, m_state.currentReturnSym);
            if (isGetter && m_types.isValid(ep.propType) && m_types.isValid(bodyHir->type) && !m_types.isSubtype(bodyHir->type, ep.propType) && bodyHir->type != m_types.nothingType()) {
                diagError(file, acc.body->loc, "getter return type mismatch in extension property '" + ep.name + "'");
            } else if (isGetter && m_types.isValid(ep.propType)) {
                checkExprSymRelation(*bodyHir, m_state.currentReturnSym, ep.propType);
            }
            mod.functions[funcId].body = isGetter ? coerceExprToType(std::move(bodyHir), ep.propType, acc.body->loc, nullptr) : std::move(bodyHir);
        } else {
            auto bodyHir = checkBlock(*acc.body, m_types.unitType(), true);
            if (isGetter && m_types.isValid(ep.propType) && ep.propType != m_types.unitType() && ep.propType != m_types.nothingType() && !exprAlwaysDiverges(*bodyHir)) {
                diagError(file, acc.loc, "not all code paths return a value in getter of extension property '" + ep.name + "'");
            }
            mod.functions[funcId].body = std::move(bodyHir);
        }

        mod.functions[funcId].localCount = m_state.nextLocalId;
        finishBodyProof(mod.functions[funcId]);
        m_state.enclosingThisStack.pop_back();
        if (isMember) {
            m_state.enclosingThisStack.pop_back();
        }
        popScope();
        m_currentFile = savedFile;
        m_state = std::move(saved);
    };

    if (ep.astGlobal != nullptr) {
        if (ep.astGlobal->getter.present) {
            checkAccessor(true, ep.getterFuncId, ep.astGlobal->getter);
        }
        if (!ep.isVal && ep.astGlobal->setter.present) {
            checkAccessor(false, ep.setterFuncId, ep.astGlobal->setter);
        }
    } else if (ep.astField != nullptr) {
        if (ep.astField->getter.present) {
            checkAccessor(true, ep.getterFuncId, ep.astField->getter);
        }
        if (!ep.isVal && ep.astField->setter.present) {
            checkAccessor(false, ep.setterFuncId, ep.astField->setter);
        }
    }
}

TypeChecker::ExtPropMatch TypeChecker::lookupExtensionProp(TypeId recvType, const std::string& propName, const SourceLoc& loc) {
    ExtPropMatch res;
    if (!m_types.isValid(recvType)) {
        return res;
    }
    // 1. 先查当前 enclosingThisStack 中的成员扩展属性（由内向外）
    for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
        size_t ti = idx - 1;
        const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti];
        if (!m_types.isValid(tctx.structType) || m_types.isNullable(tctx.structType)) {
            continue;
        }
        auto sit = m_structs.find(tctx.structType);
        if (sit == m_structs.end()) {
            continue;
        }
        auto epit = sit->second.memberExtProps.find(propName);
        if (epit == sit->second.memberExtProps.end()) {
            continue;
        }
        for (const auto& ep : epit->second) {
            if (!m_types.isSubtype(recvType, ep.receiverType)) {
                continue;
            }
            if (isReceiverBlockedByDslMarker(ti)) {
                diagError(m_currentFile, loc, "implicit access to member extension property '" + propName + "' on outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
            }
            res.found = true;
            res.isMemberExt = true;
            res.dispatchThisIdx = ti;
            res.prop = &ep;
            checkPropertyAccess(ep, ep.ownerStructType, ep.ownerModule, loc);
            return res;
        }
    }
    // 2. 再查顶层扩展属性（按当前文件命名空间 / import 过滤，优先精确 receiver 匹配，其次子类型匹配）
    const FileScope* curFs = currentFileScope();
    std::string lookupName = propName;
    if (curFs != nullptr) {
        auto exIt = curFs->exactImports.find(propName);
        if (exIt != curFs->exactImports.end()) {
            lookupName = exIt->second.second;
        }
    }
    const ExtensionPropMeta* bestExact = nullptr;
    int bestExactPrio = 0;
    const ExtensionPropMeta* bestSub = nullptr;
    int bestSubPrio = 0;
    auto scanKey = [&](const std::string& key) {
        auto tit = m_extProps.find(key);
        if (tit == m_extProps.end()) {
            return;
        }
        for (const auto& ep : tit->second) {
            int prio = matchSymbolInCurrentFile(ep.name, ep.ownerModule, ep.ownerNamespace, ep.ownerFileId, ep.visibility, propName);
            if (prio <= 0) {
                continue;
            }
            if (ep.receiverType == recvType) {
                if (prio > bestExactPrio) {
                    bestExactPrio = prio;
                    bestExact = &ep;
                }
            } else if (m_types.isSubtype(recvType, ep.receiverType)) {
                if (prio > bestSubPrio) {
                    bestSubPrio = prio;
                    bestSub = &ep;
                }
            }
        }
    };
    scanKey(lookupName);
    if (lookupName != propName) {
        scanKey(propName);
    }
    const ExtensionPropMeta* chosen = (bestExact != nullptr) ? bestExact : bestSub;
    if (chosen != nullptr) {
        checkPrivateDepLeak(chosen->ownerModule, chosen->name, loc, m_currentFile);
        res.found = true;
        res.isMemberExt = false;
        res.prop = chosen;
        checkPropertyAccess(*chosen, INVALID_TYPE_ID, chosen->ownerModule, loc, false, chosen->ownerFileId);
        return res;
    }
    return res;
}

TypeChecker::ExtFuncMatch TypeChecker::resolveExtensionCall(TypeId recvType, const std::string& fnName, const std::vector<AstCallArgView>& args, const AstExpr& call) {
    const auto& loc = call.loc;
    ExtFuncMatch res;
    if (!m_types.isValid(recvType)) {
        return res;
    }
    auto tryCandidates = [&](const std::vector<uint32_t>& allCands, const std::vector<int>* candPrios, size_t prefixParams, bool isMemberExt, size_t dispatchIdx) -> bool {
        if (!call.callTypeArgs.empty())
            return false;
        std::vector<uint32_t> eligible;
        std::unordered_map<uint32_t, int> prioMap;
        for (size_t ci = 0; ci < allCands.size(); ++ci) {
            uint32_t mid = allCands[ci];
            int prio = (candPrios != nullptr && ci < candPrios->size()) ? (*candPrios)[ci] : 4;
            if (prio <= 0) {
                continue;
            }
            const auto& sig = m_funcSigs[mid];
            if (sig.paramTypes.size() < prefixParams) {
                continue;
            }
            if (m_types.isSubtype(recvType, sig.receiverType)) {
                eligible.push_back(mid);
                prioMap[mid] = prio;
            }
        }
        if (eligible.empty()) {
            return false;
        }
        // 尝试精确 receiverType 优先
        std::vector<uint32_t> exact;
        for (uint32_t mid : eligible) {
            if (m_funcSigs[mid].receiverType == recvType) {
                exact.push_back(mid);
            }
        }
        const auto& pool = exact.empty() ? eligible : exact;
        if (m_collectTemplate)
            for (auto id : pool)
                if (auto* decl = m_funcSigs[id].astDecl)
                    m_templateFacts[&call].candidates.push_back(decl);
        // 扩展与普通成员共用形参映射和实参试配，接收者、可见性及导入优先级仍由扩展查找决定
        uint32_t chosen = INVALID_LIR_ID;
        const auto match = matchOverload(pool, args, chosen, loc, fnName, nullptr, true, &prioMap);
        if (match == OverloadMatch::NotApplicable)
            return false;
        if (match == OverloadMatch::Selected) {
            if (!isMemberExt) {
                const auto& cs = m_funcSigs[chosen];
                std::string shortName = (cs.astDecl != nullptr) ? cs.astDecl->name : fnName;
                checkPrivateDepLeak(cs.ownerModule, shortName, loc, m_currentFile);
            }
            if (!m_funcChecked[chosen] && m_funcSigs[chosen].astDecl != nullptr) {
                checkFunction(chosen, *m_hirMod);
            }
            if (isMemberExt && isReceiverBlockedByDslMarker(dispatchIdx)) {
                const EnclosingThisCtx tctx = m_state.enclosingThisStack[dispatchIdx];
                diagError(m_currentFile, loc, "implicit access to member extension function '" + fnName + "' on outer receiver '" + tctx.typeLabel + "' is forbidden by @DslMarker; use 'this@" + tctx.typeLabel + "' explicitly");
            }
        }
        res.found = true;
        res.isMemberExt = isMemberExt;
        res.dispatchThisIdx = dispatchIdx;
        res.funcId = chosen;
        return true;
    };

    // 1. 成员扩展函数（由内向外）
    for (size_t idx = m_state.enclosingThisStack.size(); idx > 0; --idx) {
        size_t ti = idx - 1;
        const EnclosingThisCtx tctx = m_state.enclosingThisStack[ti];
        if (!m_types.isValid(tctx.structType) || m_types.isNullable(tctx.structType)) {
            continue;
        }
        auto sit = m_structs.find(tctx.structType);
        if (sit == m_structs.end()) {
            continue;
        }
        auto fit = sit->second.memberExtFuncs.find(fnName);
        if (fit != sit->second.memberExtFuncs.end()) {
            if (tryCandidates(fit->second, nullptr, 2u, true, ti)) {
                return res;
            }
        }
    }
    // 2. 顶层扩展函数（按当前文件命名空间 / import 过滤）
    const FileScope* curFs = currentFileScope();
    std::string lookupName = fnName;
    if (curFs != nullptr) {
        auto exIt = curFs->exactImports.find(fnName);
        if (exIt != curFs->exactImports.end()) {
            lookupName = exIt->second.second;
        }
    }
    std::vector<uint32_t> topCands;
    std::vector<int> topPrios;
    auto collectKey = [&](const std::string& key) {
        if (auto it = m_genericExtFuncs.find(key); it != m_genericExtFuncs.end()) {
            for (const auto& candidate : it->second) {
                if (!candidate.astDecl || matchSymbolInCurrentFile(candidate.astDecl->name, candidate.ownerModule, candidate.ownerNamespace, candidate.ownerFileId, candidate.astDecl->visibility, fnName) <= 0)
                    continue;
                res.hasGeneric = true;
                if (!m_collectTemplate)
                    break;
                m_templateFacts[&call].candidates.push_back(candidate.astDecl);
            }
        }
        auto tit = m_extFuncs.find(key);
        if (tit == m_extFuncs.end()) {
            return;
        }
        for (uint32_t mid : tit->second) {
            const auto& sig = m_funcSigs[mid];
            std::string shortName = (sig.astDecl != nullptr) ? sig.astDecl->name : key;
            int prio = matchSymbolInCurrentFile(shortName, sig.ownerModule, sig.ownerNamespace, sig.ownerFileId, sig.visibility, fnName);
            if (prio > 0) {
                topCands.push_back(mid);
                topPrios.push_back(prio);
            }
        }
    };
    collectKey(lookupName);
    if (lookupName != fnName) {
        collectKey(fnName);
    }
    if (!topCands.empty()) {
        if (tryCandidates(topCands, &topPrios, 1u, false, 0u)) {
            return res;
        }
    }
    return res;
}

void TypeChecker::validateTypeInterfaceOverrides(StructMeta& meta, HirModule& mod) {
    TypeId tid = meta.typeId;
    const TypeInfo& tInfo = m_types.get(tid);
    bool isClass = (tInfo.kind == TypeKind::Class);
    const std::string& file = meta.sourceFile;
    const AstTypeDecl& stAst = *meta.astDecl;
    const SymEnvironment symEnv = enterOwnerSymEnvironment(meta.astDecl, file, tid);

    auto addSynthBridge = [&](const std::string& name, std::vector<HirParam> params, TypeId retType, std::unique_ptr<HirExpr> body, uint32_t localCount) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = id;
        sig.name = tInfo.mangleName + "." + name;
        sig.sourceFile = file;
        sig.ownerModule = meta.ownerModule;
        sig.ownerNamespace = meta.ownerNamespace;
        sig.ownerFileId = meta.ownerFileId;
        sig.isDep = meta.isDep;
        sig.isStructMethod = !isClass;
        sig.isClassMethod = isClass;
        sig.ownerStructType = tid;
        sig.returnType = retType;
        sig.returnTypeKnown = true;
        sig.loc = stAst.loc;
        for (const auto& p : params) {
            sig.paramNames.push_back(p.name);
            sig.paramTypes.push_back(p.type);
            sig.paramDefaults.push_back(nullptr);
        }
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.resize(id + 1u, false);
        m_funcChecked[id] = true;

        HirFunction hf;
        hf.id = id;
        hf.loc = stAst.loc;
        hf.sourceFile = file;
        hf.ownerNamespace = meta.ownerNamespace;
        hf.name = tInfo.mangleName + "." + name;
        hf.params = std::move(params);
        hf.returnType = retType;
        hf.isStructMethod = !isClass;
        hf.isClassMethod = isClass;
        hf.ownerStructType = tid;
        if (!meta.isDep)
            hf.body = std::move(body);
        hf.localCount = localCount;
        mod.functions.push_back(std::move(hf));
        return id;
    };

    std::unordered_map<uint32_t, bool> methodIsOverriding;
    std::unordered_map<std::string, bool> propIsOverriding;
    std::vector<ITableInfo> itable;

    auto findClassMethod = [&](const std::string& name, const std::vector<TypeId>& paramTypes) -> uint32_t {
        auto oit = meta.methodOverloads.find(name);
        if (oit == meta.methodOverloads.end()) {
            return INVALID_LIR_ID;
        }
        for (uint32_t mid : oit->second) {
            const auto& msig = m_funcSigs[mid];
            if (msig.paramTypes.size() == paramTypes.size() + 1) {
                bool paramsMatch = true;
                for (size_t pi = 0; pi < paramTypes.size(); ++pi) {
                    if (msig.paramTypes[pi + 1] != paramTypes[pi]) {
                        paramsMatch = false;
                        break;
                    }
                }
                if (paramsMatch) {
                    return mid;
                }
            }
        }
        return INVALID_LIR_ID;
    };

    // 收集该类实现的所有接口的去重槽位（按 (kind, name, paramTypes) 聚合来自不同接口的默认实现）
    struct AggregatedSlot {
        InterfaceSlotSpec::Kind kind = InterfaceSlotSpec::Kind::Method;
        std::string name;
        std::vector<TypeId> paramTypes;
        TypeId returnType = INVALID_TYPE_ID;
        TypeId firstIface = INVALID_TYPE_ID;
        bool isSuspend = false;
        AccessContract access;
        std::vector<uint32_t> defaultFuncIds;
        ArgumentDefaults argumentDefaults;
        StructMeta::MemberOrigin origin{};
        const InterfaceMethodSig* method = nullptr;
        std::vector<size_t> delegateIndices;
        uint32_t delegateSlot = INVALID_LIR_ID;
        AccessContract delegateAccess;
        uint32_t resolvedFuncId = INVALID_LIR_ID;
    };
    std::vector<AggregatedSlot> aggSlots;
    auto findAggSlot = [&](InterfaceSlotSpec::Kind kind, const std::string& name, const std::vector<TypeId>& paramTypes) -> int32_t {
        for (size_t ai = 0; ai < aggSlots.size(); ++ai) {
            if (aggSlots[ai].kind == kind && aggSlots[ai].name == name && aggSlots[ai].paramTypes == paramTypes) {
                return static_cast<int32_t>(ai);
            }
        }
        return -1;
    };
    auto addUniqueU32 = [](std::vector<uint32_t>& vec, uint32_t v) {
        if (v == INVALID_LIR_ID) {
            return;
        }
        for (uint32_t e : vec) {
            if (e == v) {
                return;
            }
        }
        vec.push_back(v);
    };

    // 仅收集该类直接声明的接口（含传递父接口去重）：先按直接接口汇总，避免父接口被子接口覆写的默认方法重复计入冲突
    for (TypeId diid : meta.directInterfaces) {
        const auto& im = m_interfaces[diid];
        for (const auto& sl : im.slots) {
            const auto* method = sl.kind == InterfaceSlotSpec::Kind::Method ? slotMethod(sl) : nullptr;
            int32_t aidx = findAggSlot(sl.kind, sl.name, sl.paramTypes);
            if (aidx < 0) {
                AggregatedSlot as;
                as.kind = sl.kind;
                as.name = sl.name;
                as.paramTypes = sl.paramTypes;
                as.returnType = sl.returnType;
                as.firstIface = diid;
                as.isSuspend = sl.isSuspend;
                as.access = sl.access;
                as.origin = {sl.declaringInterface, sl.declarationSlot};
                as.method = method;
                aggSlots.push_back(std::move(as));
                aidx = static_cast<int32_t>(aggSlots.size()) - 1;
            }
            auto& target = aggSlots[static_cast<size_t>(aidx)];
            target.origin.isOperator |= sl.isOperator;
            mergeAccessContracts(target.access, sl.access);
            if (target.isSuspend != sl.isSuspend)
                diagError(file, stAst.loc, "incompatible inherited suspend contracts for '" + sl.name + "'");
            if (target.method && method && !target.method->matchesVararg(*method))
                diagError(file, stAst.loc, "incompatible inherited vararg contracts for '" + sl.name + "'");
            mergeInterfaceContract(tid, file, stAst.loc, target.returnType, target.argumentDefaults, sl);
            for (uint32_t dfid : sl.inheritedDefaults) {
                addUniqueU32(target.defaultFuncIds, dfid);
            }
            // 检查哪些 classDelegates 覆盖了此直接接口的此槽位（委托继承被委托接口合并后的完整访问契约）
            for (size_t cdi = 0; cdi < meta.classDelegates.size(); ++cdi) {
                if (meta.classDelegates[cdi].ifaceType == diid) {
                    target.delegateIndices.push_back(cdi);
                    target.delegateSlot = sl.slotIdx;
                    target.delegateAccess = sl.access;
                    target.origin.iface = sl.declaringInterface;
                    target.origin.slot = sl.declarationSlot;
                    target.method = method;
                }
            }
        }
    }

    // 合成类委托转发方法/访问器与默认成员绑定
    struct InheritedPropEntry {
        std::string name;
        TypeId getOriginIface = INVALID_TYPE_ID;
        TypeId setOriginIface = INVALID_TYPE_ID;
        TypeId propType = INVALID_TYPE_ID;
        uint32_t getterFuncId = INVALID_LIR_ID;
        uint32_t setterFuncId = INVALID_LIR_ID;
        AccessContract getterAccess;
        AccessContract setterAccess;
        bool hasSetter = false;
    };
    std::vector<std::pair<std::string, uint32_t>> inheritedMethodsToRegister;
    std::vector<InheritedPropEntry> inheritedPropsToRegister;

    for (auto& as : aggSlots) {
        if (as.kind == InterfaceSlotSpec::Kind::Method) {
            uint32_t foundMid = findClassMethod(as.name, as.paramTypes);
            if (foundMid != INVALID_LIR_ID) {
                auto& msig = m_funcSigs[foundMid];
                msig.isOperator |= as.origin.isOperator;
                if (as.method && !as.method->matchesVararg(msig, 1))
                    diagError(file, msig.loc, "method '" + as.name + "' must preserve the vararg position and element type of the interface method");
                if (!msig.isOverride) {
                    diagError(file, msig.loc, "method '" + as.name + "' implementing interface '" + m_types.nameOf(as.firstIface) + "' must be marked 'override'");
                }
                const AccessContract methodContract = makeAccessContract(msig.visibility, tid, meta.ownerModule, msig.isPublishedApi);
                checkOverrideAccess(tid, file, msig.loc, "method", as.name, as.access, methodContract);
                if (msig.isSuspend != as.isSuspend) {
                    diagError(file, msig.loc,
                              std::string(as.isSuspend ? "non-suspend method '" : "suspend method '") + as.name + "' cannot override " + (as.isSuspend ? "suspend" : "non-suspend") + " method from interface '" +
                                  m_types.nameOf(as.firstIface) + "'");
                }
                if (msig.astDecl) {
                    checkOverrideDefaults(tid, file, *msig.astDecl);
                    if (msig.returnTypeKnown)
                        checkOverrideReturn(tid, file, *msig.astDecl, as.returnType, msig.returnType);
                    else
                        msig.pendingOverrideReturn = as.returnType;
                }
                methodIsOverriding[foundMid] = true;
                as.resolvedFuncId = foundMid;
            } else if (isClass && !as.delegateIndices.empty()) {
                if (as.delegateIndices.size() > 1) {
                    diagError(file, stAst.loc, "type '" + tInfo.name + "' must override '" + as.name + "' because multiple delegated interfaces provide it");
                    continue;
                }
                const auto& cdi = meta.classDelegates[as.delegateIndices[0]];
                const uint32_t delSlotIdx = as.delegateSlot;
                const auto* method = as.method;
                if (!method) {
                    diagError(file, stAst.loc, "missing delegated declaration for '" + as.name + "'");
                    continue;
                }
                checkOverrideAccess(tid, file, cdi.loc, "method", as.name, as.access, as.delegateAccess);
                std::vector<HirParam> fparams;
                fparams.push_back(HirParam{0u, cdi.loc, "this", tid});
                for (size_t pi = 0; pi < as.paramTypes.size(); ++pi) {
                    std::string pname = method->paramNames[pi];
                    fparams.push_back(HirParam{static_cast<uint32_t>(pi + 1u), cdi.loc, std::move(pname), as.paramTypes[pi]});
                }
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = cdi.loc;
                thisRef->type = tid;
                thisRef->symbolId = 0u;
                auto delGet = std::make_unique<HirExpr>();
                delGet->kind = HirExpr::Kind::ClassFieldAccess;
                delGet->loc = cdi.loc;
                delGet->type = cdi.ifaceType;
                delGet->object = std::move(thisRef);
                delGet->fieldIndex = cdi.fieldIndex;
                auto vc = std::make_unique<HirExpr>();
                vc->kind = HirExpr::Kind::VirtualCall;
                vc->loc = cdi.loc;
                vc->type = as.returnType;
                vc->vcallIfaceHash = m_types.get(cdi.ifaceType).typeHash;
                vc->vcallSlotIdx = delSlotIdx;
                vc->object = std::move(delGet);
                for (size_t pi = 0; pi < as.paramTypes.size(); ++pi) {
                    auto argRef = std::make_unique<HirExpr>();
                    argRef->kind = HirExpr::Kind::ParamRef;
                    argRef->loc = cdi.loc;
                    argRef->type = as.paramTypes[pi];
                    argRef->symbolId = static_cast<uint32_t>(pi + 1u);
                    vc->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(pi), std::move(argRef)});
                }
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->loc = cdi.loc;
                blk->type = m_types.unitType();
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->loc = cdi.loc;
                if (as.returnType != m_types.unitType() && as.returnType != m_types.nothingType()) {
                    auto ret = std::make_unique<HirExpr>();
                    ret->kind = HirExpr::Kind::Return;
                    ret->loc = cdi.loc;
                    ret->type = m_types.nothingType();
                    ret->returnValue = std::move(vc);
                    st->expr = std::move(ret);
                } else {
                    st->expr = std::move(vc);
                }
                blk->stmts.push_back(std::move(st));
                uint32_t fwdId = addSynthBridge("<delegate_" + as.name + ">", std::move(fparams), as.returnType, std::move(blk), static_cast<uint32_t>(1u + as.paramTypes.size()));
                m_funcSigs[fwdId].access = as.delegateAccess;
                m_funcSigs[fwdId].visibility = as.delegateAccess.widestVisibility();
                m_funcSigs[fwdId].isPublishedApi = as.delegateAccess.anyPublishedInternal();
                m_funcSigs[fwdId].isOperator = as.origin.isOperator;
                m_funcSigs[fwdId].isInfix = method->isInfix;
                m_funcSigs[fwdId].isSuspend = method->isSuspend;
                method->applyVararg(m_funcSigs[fwdId]);
                mod.functions[fwdId].isSuspend = method->isSuspend;
                if (m_logical)
                    m_dispatchBridges.emplace(fwdId, method->astDecl);
                as.resolvedFuncId = fwdId;
                meta.inheritedMembers.emplace(fwdId, as.origin);
                inheritedMethodsToRegister.push_back({as.name, fwdId});
            } else if (as.defaultFuncIds.size() == 1) {
                as.resolvedFuncId = as.defaultFuncIds[0];
                const auto& dsig = m_funcSigs[as.resolvedFuncId];
                const AccessContract defContract = makeAccessContract(dsig.visibility, dsig.ownerStructType, dsig.ownerModule, dsig.isPublishedApi);
                checkOverrideAccess(tid, file, stAst.loc, "method", as.name, as.access, defContract);
                if (isClass) {
                    meta.inheritedMembers.emplace(as.resolvedFuncId, as.origin);
                    inheritedMethodsToRegister.push_back({as.name, as.resolvedFuncId});
                }
            } else if (as.defaultFuncIds.size() > 1) {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' must override method '" + as.name + "' because it inherits multiple default implementations");
            } else {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' does not implement interface method '" + as.name + "' from '" + m_types.nameOf(as.firstIface) + "'");
            }
            if (as.resolvedFuncId != INVALID_LIR_ID && !as.argumentDefaults.empty())
                meta.methodDefaults.emplace(as.resolvedFuncId, std::move(as.argumentDefaults));
        }
    }

    // 处理接口属性（PropGet / PropSet）
    std::unordered_map<std::string, bool> propHandled;
    for (size_t ai = 0; ai < aggSlots.size(); ++ai) {
        auto& as = aggSlots[ai];
        if (as.kind != InterfaceSlotSpec::Kind::PropGet) {
            continue;
        }
        const std::string& ipname = as.name;
        propHandled[ipname] = true;
        int32_t setAi = -1;
        for (size_t sj = 0; sj < aggSlots.size(); ++sj) {
            if (aggSlots[sj].kind == InterfaceSlotSpec::Kind::PropSet && aggSlots[sj].name == ipname) {
                setAi = static_cast<int32_t>(sj);
                break;
            }
        }
        bool needSetter = (setAi >= 0);

        auto pit = meta.props.find(ipname);
        if (pit != meta.props.end()) {
            auto& pm = pit->second;
            if (!pm.isOverride) {
                diagError(file, pm.loc, "property '" + ipname + "' implementing interface '" + m_types.nameOf(as.firstIface) + "' must be marked 'override'");
            }
            if (m_types.isValid(pm.type) && m_types.isValid(as.returnType) && pm.type != as.returnType) {
                diagError(file, pm.loc, "type of overriding property '" + ipname + "' does not match interface '" + m_types.nameOf(as.firstIface) + "'");
            }
            if (needSetter && pm.isVal) {
                diagError(file, pm.loc, "interface 'var' property '" + ipname + "' cannot be overridden by 'val'");
            }
            const AccessContract propContract = makeAccessContract(pm.visibility, tid, meta.ownerModule, pm.isPublishedApi);
            checkOverrideAccess(tid, file, pm.loc, "property", ipname, as.access, propContract);
            if (needSetter && !pm.isVal) {
                const SourceLoc setLoc = (pm.astField && pm.astField->setter.present) ? pm.astField->setter.loc : pm.loc;
                const AccessContract setContract = makeAccessContract(pm.setterVisibility, tid, meta.ownerModule, pm.setterVisibility == AstVisibility::Internal && pm.isPublishedApi);
                checkOverrideAccess(tid, file, setLoc, "property setter", ipname, aggSlots[static_cast<size_t>(setAi)].access, setContract);
            }
            propIsOverriding[ipname] = true;
            if (isClass && !meta.isDep) {
                if (pm.getterFuncId == INVALID_LIR_ID && pm.hasBackingField) {
                    auto thisRef = std::make_unique<HirExpr>();
                    thisRef->kind = HirExpr::Kind::ParamRef;
                    thisRef->loc = pm.loc;
                    thisRef->type = tid;
                    thisRef->symbolId = 0u;
                    auto fldAcc = std::make_unique<HirExpr>();
                    fldAcc->kind = HirExpr::Kind::ClassFieldAccess;
                    fldAcc->loc = pm.loc;
                    fldAcc->type = pm.type;
                    fldAcc->object = std::move(thisRef);
                    fldAcc->fieldIndex = pm.physicalFieldIndex;
                    auto ret = std::make_unique<HirExpr>();
                    ret->kind = HirExpr::Kind::Return;
                    ret->loc = pm.loc;
                    ret->type = m_types.nothingType();
                    ret->returnValue = std::move(fldAcc);
                    auto blk = std::make_unique<HirExpr>();
                    blk->kind = HirExpr::Kind::Block;
                    blk->loc = pm.loc;
                    blk->type = m_types.unitType();
                    auto st = std::make_unique<HirStmt>();
                    st->kind = HirStmt::Kind::Expr;
                    st->expr = std::move(ret);
                    blk->stmts.push_back(std::move(st));
                    pm.getterFuncId = addSynthBridge("<iface_get_" + pm.name + ">", {HirParam{0u, pm.loc, "this", tid}}, pm.type, std::move(blk), 1u);
                    mod.functions.back().isFieldAccessor = true;
                }
                as.resolvedFuncId = pm.getterFuncId;
                if (needSetter) {
                    if (pm.setterFuncId == INVALID_LIR_ID && pm.hasBackingField) {
                        auto assign = std::make_unique<HirStmt>();
                        assign->kind = HirStmt::Kind::Assign;
                        assign->loc = pm.loc;
                        assign->assignOp = AssignOp::Assign;
                        assign->lvalue.rootKind = HirLValue::RootKind::Local;
                        assign->lvalue.rootId = 0u;
                        assign->lvalue.rootType = tid;
                        HirLValueStep step;
                        step.kind = HirLValueStep::Kind::ClassField;
                        step.fieldIndex = pm.physicalFieldIndex;
                        step.resultType = pm.type;
                        assign->lvalue.steps.push_back(std::move(step));
                        auto valRef = std::make_unique<HirExpr>();
                        valRef->kind = HirExpr::Kind::ParamRef;
                        valRef->loc = pm.loc;
                        valRef->type = pm.type;
                        valRef->symbolId = 1u;
                        assign->value = std::move(valRef);
                        auto blk = std::make_unique<HirExpr>();
                        blk->kind = HirExpr::Kind::Block;
                        blk->loc = pm.loc;
                        blk->type = m_types.unitType();
                        blk->stmts.push_back(std::move(assign));
                        pm.setterFuncId = addSynthBridge("<iface_set_" + pm.name + ">", {HirParam{0u, pm.loc, "this", tid}, HirParam{1u, pm.loc, "value", pm.type}}, m_types.unitType(), std::move(blk), 2u);
                        mod.functions.back().isFieldAccessor = true;
                    }
                    aggSlots[static_cast<size_t>(setAi)].resolvedFuncId = pm.setterFuncId;
                }
            }
            continue;
        }

        // 未手写 override：检查类委托或接口默认计算属性
        uint32_t resGetFn = INVALID_LIR_ID;
        uint32_t resSetFn = INVALID_LIR_ID;
        if (isClass && !as.delegateIndices.empty()) {
            if (as.delegateIndices.size() > 1) {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' must override property '" + ipname + "' because multiple delegated interfaces provide it");
                continue;
            }
            const auto& cdi = meta.classDelegates[as.delegateIndices[0]];
            const uint32_t delGetSlot = as.delegateSlot;
            const uint32_t delSetSlot = needSetter ? aggSlots[static_cast<size_t>(setAi)].delegateSlot : INVALID_LIR_ID;
            if (needSetter && (delSetSlot == INVALID_LIR_ID || aggSlots[static_cast<size_t>(setAi)].delegateIndices != as.delegateIndices)) {
                diagError(file, stAst.loc, "missing delegated setter for '" + ipname + "'");
                continue;
            }
            checkOverrideAccess(tid, file, cdi.loc, "property", ipname, as.access, as.delegateAccess);
            if (needSetter) {
                const auto& setAs = aggSlots[static_cast<size_t>(setAi)];
                checkOverrideAccess(tid, file, cdi.loc, "property setter", ipname, setAs.access, setAs.delegateAccess);
            }
            {
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = cdi.loc;
                thisRef->type = tid;
                thisRef->symbolId = 0u;
                auto delGet = std::make_unique<HirExpr>();
                delGet->kind = HirExpr::Kind::ClassFieldAccess;
                delGet->loc = cdi.loc;
                delGet->type = cdi.ifaceType;
                delGet->object = std::move(thisRef);
                delGet->fieldIndex = cdi.fieldIndex;
                auto vc = std::make_unique<HirExpr>();
                vc->kind = HirExpr::Kind::PropGetCall;
                vc->isVirtualProp = true;
                vc->loc = cdi.loc;
                vc->type = as.returnType;
                vc->vcallIfaceHash = m_types.get(cdi.ifaceType).typeHash;
                vc->vcallSlotIdx = delGetSlot;
                vc->object = std::move(delGet);
                auto ret = std::make_unique<HirExpr>();
                ret->kind = HirExpr::Kind::Return;
                ret->loc = cdi.loc;
                ret->type = m_types.nothingType();
                ret->returnValue = std::move(vc);
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->expr = std::move(ret);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(st));
                resGetFn = addSynthBridge("<delegate_get_" + ipname + ">", {HirParam{0u, cdi.loc, "this", tid}}, as.returnType, std::move(blk), 1u);
            }
            if (needSetter) {
                auto thisRef = std::make_unique<HirExpr>();
                thisRef->kind = HirExpr::Kind::ParamRef;
                thisRef->loc = cdi.loc;
                thisRef->type = tid;
                thisRef->symbolId = 0u;
                auto delGet = std::make_unique<HirExpr>();
                delGet->kind = HirExpr::Kind::ClassFieldAccess;
                delGet->loc = cdi.loc;
                delGet->type = cdi.ifaceType;
                delGet->object = std::move(thisRef);
                delGet->fieldIndex = cdi.fieldIndex;
                auto valRef = std::make_unique<HirExpr>();
                valRef->kind = HirExpr::Kind::ParamRef;
                valRef->loc = cdi.loc;
                valRef->type = as.returnType;
                valRef->symbolId = 1u;
                auto vc = std::make_unique<HirExpr>();
                vc->kind = HirExpr::Kind::VirtualCall;
                vc->loc = cdi.loc;
                vc->type = m_types.unitType();
                vc->vcallIfaceHash = m_types.get(cdi.ifaceType).typeHash;
                vc->vcallSlotIdx = delSetSlot;
                vc->object = std::move(delGet);
                vc->callArgs.push_back(HirCallArgInit{0u, std::move(valRef)});
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->expr = std::move(vc);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(st));
                resSetFn = addSynthBridge("<delegate_set_" + ipname + ">", {HirParam{0u, cdi.loc, "this", tid}, HirParam{1u, cdi.loc, "value", as.returnType}}, m_types.unitType(), std::move(blk), 2u);
            }
        } else {
            if (as.defaultFuncIds.size() == 1) {
                resGetFn = as.defaultFuncIds[0];
                const auto& gsig = m_funcSigs[resGetFn];
                const AccessContract defGet = makeAccessContract(gsig.visibility, gsig.ownerStructType, gsig.ownerModule, gsig.isPublishedApi);
                checkOverrideAccess(tid, file, stAst.loc, "property", ipname, as.access, defGet);
            } else if (as.defaultFuncIds.size() > 1) {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' must override property '" + ipname + "' because it inherits multiple default implementations");
            } else {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' does not implement interface property '" + ipname + "' from '" + m_types.nameOf(as.firstIface) + "'");
            }
            if (needSetter) {
                const auto& setAs = aggSlots[static_cast<size_t>(setAi)];
                if (setAs.defaultFuncIds.size() == 1) {
                    resSetFn = setAs.defaultFuncIds[0];
                    const auto& ssig = m_funcSigs[resSetFn];
                    const AccessContract defSet = makeAccessContract(ssig.visibility, ssig.ownerStructType, ssig.ownerModule, ssig.isPublishedApi);
                    checkOverrideAccess(tid, file, stAst.loc, "property setter", ipname, setAs.access, defSet);
                } else if (setAs.defaultFuncIds.size() > 1) {
                    diagError(file, stAst.loc, "type '" + tInfo.name + "' must override property '" + ipname + "' because it inherits multiple default setter implementations");
                } else if (resGetFn != INVALID_LIR_ID) {
                    diagError(file, stAst.loc, "type '" + tInfo.name + "' does not implement setter of interface property '" + ipname + "' from '" + m_types.nameOf(as.firstIface) + "'");
                }
            }
        }
        as.resolvedFuncId = resGetFn;
        if (needSetter) {
            aggSlots[static_cast<size_t>(setAi)].resolvedFuncId = resSetFn;
        }
        if (isClass && resGetFn != INVALID_LIR_ID) {
            InheritedPropEntry entry;
            entry.name = ipname;
            entry.getOriginIface = as.origin.iface;
            entry.propType = as.returnType;
            entry.getterFuncId = resGetFn;
            entry.setterFuncId = resSetFn;
            entry.getterAccess = !as.delegateIndices.empty() ? as.delegateAccess : as.access;
            entry.hasSetter = needSetter;
            if (needSetter) {
                const auto& setAs = aggSlots[static_cast<size_t>(setAi)];
                entry.setOriginIface = setAs.origin.iface;
                entry.setterAccess = !setAs.delegateIndices.empty() ? setAs.delegateAccess : setAs.access;
            } else {
                entry.setOriginIface = entry.getOriginIface;
                entry.setterAccess = entry.getterAccess;
            }
            inheritedPropsToRegister.push_back(std::move(entry));
            meta.inheritedMembers.emplace(resGetFn, as.origin);
            if (needSetter && resSetFn != INVALID_LIR_ID)
                meta.inheritedMembers.emplace(resSetFn, aggSlots[static_cast<size_t>(setAi)].origin);
        }
    }

    // 依赖类型仅导入成员契约，分派表由其所属模块生成
    if (isClass && !meta.isDep) {
        for (TypeId iid : tInfo.implementedInterfaces) {
            const auto& im = m_interfaces[iid];
            ITableInfo iti;
            iti.ifaceTypeHash = m_types.get(iid).typeHash;
            iti.methodFuncIds.assign(im.slots.size(), INVALID_LIR_ID);
            for (size_t si = 0; si < im.slots.size(); ++si) {
                const auto& sl = im.slots[si];
                int32_t aidx = findAggSlot(sl.kind, sl.name, sl.paramTypes);
                if (aidx >= 0) {
                    iti.methodFuncIds[si] = aggSlots[static_cast<size_t>(aidx)].resolvedFuncId;
                }
            }
            itable.push_back(std::move(iti));
        }
    }

    for (const auto& [mname, list] : meta.methodOverloads) {
        for (uint32_t mid : list) {
            if (m_funcSigs[mid].isOverride && !methodIsOverriding[mid]) {
                diagError(file, m_funcSigs[mid].loc, "method '" + mname + "' overrides nothing");
            }
        }
    }
    for (const auto& pname : meta.propOrder) {
        const auto& pm = meta.props[pname];
        if (pm.isOverride && !propIsOverriding[pname]) {
            diagError(file, pm.loc, "property '" + pname + "' overrides nothing");
        }
    }

    // 注册通过类委托或接口默认实现继承来的成员，使通过具体类实例直接访问也可用
    for (const auto& [mname, fid] : inheritedMethodsToRegister) {
        auto& overloads = meta.methodOverloads[mname];
        bool seen = false;
        for (uint32_t existing : overloads) {
            if (existing == fid) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            overloads.push_back(fid);
        }
    }
    for (const auto& entry : inheritedPropsToRegister) {
        if (meta.props.find(entry.name) == meta.props.end()) {
            PropMeta pm;
            pm.name = entry.name;
            pm.loc = stAst.loc;
            // 具体类型继承的访问器保留完整读写访问契约，与接口槽视图完全一致
            const auto& source = m_interfaces.at(entry.getOriginIface).abstractProps.at(entry.name);
            pm.declaringInterface = entry.getOriginIface;
            pm.setterInterface = entry.setOriginIface;
            pm.getterAccess = entry.getterAccess;
            pm.setterAccess = entry.setterAccess;
            pm.visibility = entry.getterAccess.widestVisibility();
            pm.isPublishedApi = entry.getterAccess.anyPublishedInternal();
            pm.isVal = !entry.hasSetter;
            pm.setterVisibility = entry.setterAccess.widestVisibility();
            pm.setterPublishedApi = entry.setterAccess.anyPublishedInternal();
            pm.hasBackingField = false;
            pm.type = entry.propType;
            pm.symType = !m_symTypeActive ? concreteSym(entry.propType) : propSymType(source, entry.getOriginIface, enclosingTypeSym(meta.typeId), entry.propType);
            pm.hasCustomGetter = true;
            pm.hasCustomSetter = entry.hasSetter;
            pm.getterFuncId = entry.getterFuncId;
            pm.setterFuncId = entry.setterFuncId;
            meta.props.emplace(entry.name, std::move(pm));
            meta.propOrder.push_back(entry.name);
        }
    }
    // 同一聚合槽可由一个接口声明、另一个接口提供默认体，按选定的实现回到实际声明
    for (auto& [id, origin] : meta.inheritedMembers) {
        const auto owner = m_funcSigs[id].ownerStructType;
        if (owner == tid)
            continue;
        const auto& slots = m_interfaces.at(owner).slots;
        const auto source = std::ranges::find(slots, id, &InterfaceSlotSpec::defaultFuncId);
        if (source == slots.end()) {
            diagError(file, stAst.loc, "missing interface default declaration");
            continue;
        }
        origin.iface = owner;
        origin.slot = source->declarationSlot;
    }
    projectInheritedMembers(meta);
    // 转发函数属于实现类，声明接口的符号形参须先换到实现类的环境中
    for (const auto& [id, origin] : meta.inheritedMembers) {
        auto& sig = m_funcSigs[id];
        if (sig.ownerStructType != tid || !m_symTypeActive)
            continue;
        const auto& iface = m_interfaces.at(origin.iface);
        const auto self = enclosingTypeSym(tid);
        sig.ownerSymType = self;
        sig.paramSymTypes = {self};
        for (auto param : iface.slotParamSymTypes.at(origin.slot))
            sig.paramSymTypes.push_back(substituteOwnerSymType(param, self, origin.iface));
        sig.returnSymType = substituteOwnerSymType(iface.slotRetSymTypes.at(origin.slot), self, origin.iface);
        fillFuncLogicalKeysFromSym(mod.functions[id], sig.paramSymTypes, sig.returnSymType, false);
    }

    if (isClass && !meta.isDep) {
        m_types.setTypeITable(tid, std::move(itable));
    }
}

void TypeChecker::checkPropertyAccessors(StructMeta& meta, HirModule& mod) {
    // 成员扩展与普通属性共享声明的类型参数环境，包括后续按需特化的类型
    for (const auto& entry : meta.memberExtProps)
        for (const auto& ep : entry.second)
            checkExtensionPropBody(ep, mod);
    TypeId tid = meta.typeId;
    bool isClass = (m_types.get(tid).kind == TypeKind::Class);
    const std::string& file = meta.sourceFile;

    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (pm.astField == nullptr) {
            continue;
        }
        const auto& bf = *pm.astField;

        if (pm.hasCustomGetter && pm.getterFuncId != INVALID_LIR_ID && !m_funcChecked[pm.getterFuncId]) {
            m_funcChecked[pm.getterFuncId] = true;
            uint32_t gFuncId = pm.getterFuncId;

            FuncCheckState saved = std::move(m_state);
            std::string savedFile = m_currentFile;
            m_state = FuncCheckState{};
            bool isLocalOwner = false;
            for (const auto& lt : saved.activeLocalTypes) {
                if (lt.typeId == tid) {
                    isLocalOwner = true;
                    break;
                }
            }
            if (isLocalOwner) {
                size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
                m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
                m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
                m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
                m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
                m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
                m_state.activeLambdas = std::move(saved.activeLambdas);
                m_state.captureBarriers = std::move(saved.captureBarriers);
                m_state.enclosingThisStack = std::move(saved.enclosingThisStack);
                m_state.boxedVarDecls = std::move(saved.boxedVarDecls);
                m_state.lexicalPathStack = std::move(saved.lexicalPathStack);
                m_state.nextDeclScopeToken = saved.nextDeclScopeToken;
                m_state.declScopeToken = m_state.nextDeclScopeToken++;
                m_state.allDeclCounts = std::move(saved.allDeclCounts);
                m_state.createdLocalTypes = std::move(saved.createdLocalTypes);
            } else {
                collectBoxedVarDeclsForTypeBody(*meta.astDecl, false, bf.getter.body.get(), nullptr);
            }
            m_currentFile = file;
            pushScope();

            m_state.currentStructType = tid;
            m_state.inClass = isClass;
            m_state.inStructMutating = false;
            m_state.inAccessor = true;
            m_state.activePropFieldIdx = pm.physicalFieldIndex;
            m_state.activePropType = pm.type;
            m_state.activePropSymType = pm.symType;
            m_state.activePropHasBackingField = pm.hasBackingField;

            LocalBinding thisLb;
            thisLb.id = m_state.nextLocalId++;
            thisLb.isParam = true;
            thisLb.isVal = true;
            thisLb.type = tid;
            thisLb.symType = (meta.astDecl != nullptr && !meta.astDecl->typeParams.empty()) ? makeOwnerSelfSymType(tid, *meta.astDecl) : concreteSym(tid);
            declareLocal("this", thisLb, bf.getter.loc);
            m_state.enclosingThisStack.push_back(EnclosingThisCtx{tid, m_state.scopes.size() - 1, thisLb.id, true, isClass, false, false, m_types.nameOf(tid), "", false, {}, thisLb.symType, currentLexicalPath(), thisLb.declCountKey});

            bool gKnown = m_funcSigs[gFuncId].returnTypeKnown;
            TypeId gRet = m_funcSigs[gFuncId].returnType;
            m_state.currentReturnType = gKnown ? gRet : m_types.invalidType();
            m_state.currentReturnSym = m_symTypeActive && gKnown ? pm.symType : INVALID_SYM_TYPE_ID;
            if (bf.getter.isExprBody && bf.getter.body != nullptr) {
                TypeId exp = gKnown ? gRet : INVALID_TYPE_ID;
                auto bodyHir = checkExpr(*bf.getter.body, exp, false, m_state.currentReturnSym);
                if (!m_funcSigs[gFuncId].returnTypeKnown) {
                    if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                        m_funcSigs[gFuncId].returnType = bodyHir->type;
                        m_funcSigs[gFuncId].returnSymType = m_symTypes.isValid(bodyHir->symType) ? bodyHir->symType : (m_symTypeActive ? m_symTypes.unknown() : concreteSym(bodyHir->type));
                        m_funcSigs[gFuncId].returnTypeKnown = true;
                        pm.type = bodyHir->type;
                        pm.symType = m_funcSigs[gFuncId].returnSymType;
                        if (m_symTypeActive) {
                            fillFuncLogicalKeysFromSym(mod.functions[gFuncId], m_funcSigs[gFuncId].paramSymTypes, m_funcSigs[gFuncId].returnSymType, false);
                        }
                    } else {
                        diagError(file, bf.getter.loc, "cannot infer getter type for property '" + pm.name + "'");
                    }
                } else if (m_types.isValid(bodyHir->type) && !m_types.isSubtype(bodyHir->type, m_funcSigs[gFuncId].returnType) && bodyHir->type != m_types.nothingType()) {
                    diagError(file, bf.getter.body->loc, "getter return type mismatch: expected '" + m_types.nameOf(m_funcSigs[gFuncId].returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
                } else {
                    checkExprSymRelation(*bodyHir, m_state.currentReturnSym, m_funcSigs[gFuncId].returnType);
                }
                bodyHir = coerceExprToType(std::move(bodyHir), m_funcSigs[gFuncId].returnType, bf.getter.body->loc, nullptr);
                mod.functions[gFuncId].returnType = m_funcSigs[gFuncId].returnType;
                mod.functions[gFuncId].body = std::move(bodyHir);
            } else if (bf.getter.body != nullptr) {
                auto bodyHir = checkBlock(*bf.getter.body, m_types.unitType(), true);
                TypeId curRet = m_funcSigs[gFuncId].returnType;
                if (m_types.isValid(curRet) && curRet != m_types.unitType() && curRet != m_types.nothingType()) {
                    if (!exprAlwaysDiverges(*bodyHir)) {
                        diagError(file, bf.getter.loc, "not all code paths return a value in getter of '" + pm.name + "'");
                    }
                }
                mod.functions[gFuncId].returnType = curRet;
                mod.functions[gFuncId].body = std::move(bodyHir);
            }
            patchCaptureDeclCounts(mod.functions[gFuncId].body.get(), m_state.allDeclCounts);
            patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
            mod.functions[gFuncId].localCount = m_state.nextLocalId;
            finishBodyProof(mod.functions[gFuncId]);

            m_state.enclosingThisStack.pop_back();
            popScope();
            m_currentFile = savedFile;
            if (isLocalOwner) {
                saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
                saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
                saved.activeLambdas = std::move(m_state.activeLambdas);
                saved.captureBarriers = std::move(m_state.captureBarriers);
                saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
                saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
                saved.lexicalPathStack = std::move(m_state.lexicalPathStack);
                saved.nextDeclScopeToken = m_state.nextDeclScopeToken;
                saved.allDeclCounts = std::move(m_state.allDeclCounts);
                saved.createdLocalTypes = std::move(m_state.createdLocalTypes);
            }
            m_state = std::move(saved);
        }

        if (pm.hasCustomSetter && pm.setterFuncId != INVALID_LIR_ID && !m_funcChecked[pm.setterFuncId]) {
            m_funcChecked[pm.setterFuncId] = true;
            uint32_t sFuncId = pm.setterFuncId;
            if (!m_types.isValid(pm.type)) {
                diagError(file, bf.setter.loc, "property '" + pm.name + "' with custom setter must declare type");
            }
            m_funcSigs[sFuncId].paramTypes[1] = pm.type;
            mod.functions[sFuncId].params[1].type = pm.type;
            std::string setterParamName = m_funcSigs[sFuncId].paramNames[1];

            FuncCheckState saved = std::move(m_state);
            std::string savedFile = m_currentFile;
            m_state = FuncCheckState{};
            bool isLocalOwner = false;
            for (const auto& lt : saved.activeLocalTypes) {
                if (lt.typeId == tid) {
                    isLocalOwner = true;
                    break;
                }
            }
            if (isLocalOwner) {
                size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
                m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
                m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
                m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
                m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
                m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
                m_state.activeLambdas = std::move(saved.activeLambdas);
                m_state.captureBarriers = std::move(saved.captureBarriers);
                m_state.enclosingThisStack = std::move(saved.enclosingThisStack);
                m_state.boxedVarDecls = std::move(saved.boxedVarDecls);
                m_state.lexicalPathStack = std::move(saved.lexicalPathStack);
                m_state.nextDeclScopeToken = saved.nextDeclScopeToken;
                m_state.declScopeToken = m_state.nextDeclScopeToken++;
                m_state.allDeclCounts = std::move(saved.allDeclCounts);
                m_state.createdLocalTypes = std::move(saved.createdLocalTypes);
            } else {
                std::vector<AstParam> setParams;
                AstParam sp;
                sp.name = setterParamName;
                setParams.push_back(std::move(sp));
                collectBoxedVarDeclsForTypeBody(*meta.astDecl, false, bf.setter.body.get(), &setParams);
            }
            m_currentFile = file;
            pushScope();

            m_state.currentStructType = tid;
            m_state.inClass = isClass;
            m_state.inStructMutating = !isClass;
            m_state.inAccessor = true;
            m_state.activePropFieldIdx = pm.physicalFieldIndex;
            m_state.activePropType = pm.type;
            m_state.activePropSymType = pm.symType;
            m_state.activePropHasBackingField = pm.hasBackingField;

            LocalBinding thisLb;
            thisLb.id = m_state.nextLocalId++;
            thisLb.isParam = true;
            thisLb.isVal = isClass;
            thisLb.type = tid;
            thisLb.symType = (meta.astDecl != nullptr && !meta.astDecl->typeParams.empty()) ? makeOwnerSelfSymType(tid, *meta.astDecl) : concreteSym(tid);
            declareLocal("this", thisLb, bf.setter.loc);
            m_state.enclosingThisStack.push_back(EnclosingThisCtx{tid, m_state.scopes.size() - 1, thisLb.id, true, isClass, !isClass, false, m_types.nameOf(tid), "", false, {}, thisLb.symType, currentLexicalPath(), thisLb.declCountKey});

            LocalBinding valLb;
            valLb.id = m_state.nextLocalId++;
            valLb.isParam = true;
            valLb.isVal = true;
            valLb.type = pm.type;
            valLb.symType = pm.symType;
            declareLocal(setterParamName, valLb, bf.setter.loc);

            m_state.currentReturnType = m_types.unitType();
            if (bf.setter.isExprBody && bf.setter.body != nullptr) {
                mod.functions[pm.setterFuncId].body = checkExpr(*bf.setter.body, m_types.unitType(), true);
            } else if (bf.setter.body != nullptr) {
                mod.functions[pm.setterFuncId].body = checkBlock(*bf.setter.body, m_types.unitType(), true);
            }
            patchCaptureDeclCounts(mod.functions[pm.setterFuncId].body.get(), m_state.allDeclCounts);
            patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
            mod.functions[pm.setterFuncId].localCount = m_state.nextLocalId;
            finishBodyProof(mod.functions[pm.setterFuncId]);

            m_state.enclosingThisStack.pop_back();
            popScope();
            m_currentFile = savedFile;
            if (isLocalOwner) {
                saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
                saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
                saved.activeLambdas = std::move(m_state.activeLambdas);
                saved.captureBarriers = std::move(m_state.captureBarriers);
                saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
                saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
                saved.lexicalPathStack = std::move(m_state.lexicalPathStack);
                saved.nextDeclScopeToken = m_state.nextDeclScopeToken;
                saved.allDeclCounts = std::move(m_state.allDeclCounts);
                saved.createdLocalTypes = std::move(m_state.createdLocalTypes);
            }
            m_state = std::move(saved);
        }
    }
}

void TypeChecker::synthesizeTypeSpecialMembers(StructMeta& meta, HirModule& mod) {
    const TypeInfo& sInfo = m_types.get(meta.typeId);
    const std::string& file = meta.sourceFile;
    const AstTypeDecl& stAst = *meta.astDecl;
    bool isClass = (sInfo.kind == TypeKind::Class);

    const bool synthSymActive = m_symTypeActive || !stAst.typeParams.empty();
    const SymTypeId synthOwnerSym = synthSymActive ? makeOwnerSelfSymType(meta.typeId, stAst) : INVALID_SYM_TYPE_ID;
    auto addSynthFunc = [&](const std::string& name, std::vector<HirParam> params, TypeId retType, std::unique_ptr<HirExpr> body, uint32_t localCount) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = id;
        sig.name = sInfo.mangleName + "." + name;
        sig.sourceFile = file;
        if (!name.starts_with("<any_")) {
            sig.visibility = meta.visibility;
            sig.isPublishedApi = meta.isPublishedApi;
        }
        sig.ownerModule = meta.ownerModule;
        sig.ownerNamespace = meta.ownerNamespace;
        sig.ownerFileId = meta.ownerFileId;
        sig.isDep = meta.isDep;
        sig.isStructMethod = !isClass;
        sig.isClassMethod = isClass;
        sig.ownerStructType = meta.typeId;
        sig.returnType = retType;
        sig.returnTypeKnown = true;
        sig.loc = stAst.loc;
        for (const auto& p : params) {
            sig.paramNames.push_back(p.name);
            sig.paramTypes.push_back(p.type);
            sig.paramDefaults.push_back(nullptr);
        }
        if (synthSymActive) {
            sig.ownerSymType = synthOwnerSym;
            if (name == "equals" && params.size() == 2u) {
                sig.paramSymTypes = {synthOwnerSym, synthOwnerSym};
                sig.returnSymType = concreteSym(m_types.booleanType());
            } else if (name == "<any_equals>" && params.size() == 2u) {
                sig.paramSymTypes = {synthOwnerSym, concreteSym(m_types.anyRefType())};
                sig.returnSymType = concreteSym(m_types.booleanType());
            } else if (name == "<any_to_string>" || name == "<any_hash>") {
                sig.paramSymTypes = {concreteSym(m_types.anyRefType())};
                sig.returnSymType = concreteSym(retType);
            } else if (name == "hashCode" && params.size() == 1u) {
                sig.paramSymTypes = {synthOwnerSym};
                sig.returnSymType = concreteSym(m_types.intType());
            } else if (name == "toString" && params.size() == 1u) {
                sig.paramSymTypes = {synthOwnerSym};
                sig.returnSymType = concreteSym(m_types.stringType());
            } else if (name.rfind("component", 0) == 0 && name.size() > 9u && params.size() == 1u) {
                size_t ci = static_cast<size_t>(std::atoi(name.c_str() + 9u));
                sig.paramSymTypes = {synthOwnerSym};
                sig.returnSymType = (ci >= 1u && ci - 1u < meta.fieldSymTypes.size()) ? meta.fieldSymTypes[ci - 1u] : independentConcreteSym(retType);
            }
        }
        HirFunction hf;
        hf.id = id;
        hf.loc = stAst.loc;
        hf.sourceFile = file;
        hf.ownerNamespace = meta.ownerNamespace;
        hf.name = sInfo.mangleName + "." + name;
        hf.params = std::move(params);
        hf.returnType = retType;
        hf.isStructMethod = !isClass;
        hf.isClassMethod = isClass;
        hf.ownerStructType = meta.typeId;
        hf.body = std::move(body);
        hf.localCount = localCount;
        if (synthSymActive) {
            fillFuncLogicalKeysFromSym(hf, sig.paramSymTypes, sig.returnSymType, false);
        }
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.push_back(true);
        mod.functions.push_back(std::move(hf));
        return id;
    };

    auto makeThisRef = [&](const SourceLoc& loc) {
        auto e = std::make_unique<HirExpr>();
        e->kind = HirExpr::Kind::ParamRef;
        e->loc = loc;
        e->type = meta.typeId;
        e->symbolId = 0;
        return e;
    };

    if (meta.isEnum) {
        bool anyPayload = m_types.get(meta.typeId).isPayloadEnum;
        auto makeVariantCheck = [&](uint32_t vIdx) {
            auto chk = std::make_unique<HirExpr>();
            chk->kind = HirExpr::Kind::TypeCheck;
            chk->loc = stAst.loc;
            chk->type = m_types.booleanType();
            chk->object = makeThisRef(stAst.loc);
            chk->castTargetType = meta.typeId;
            chk->checkEnumVariantOrdinal = static_cast<int32_t>(vIdx);
            return chk;
        };
        auto makeOrdinalExpr = [&](uint32_t paramSymId) {
            auto p = std::make_unique<HirExpr>();
            p->kind = HirExpr::Kind::ParamRef;
            p->loc = stAst.loc;
            p->type = meta.typeId;
            p->symbolId = paramSymId;
            auto ord = std::make_unique<HirExpr>();
            ord->kind = HirExpr::Kind::EnumOrdinal;
            ord->loc = stAst.loc;
            ord->type = m_types.intType();
            ord->object = std::move(p);
            return ord;
        };
        auto isDynamicEqField = [&](TypeId ft) {
            TypeKind uk = m_types.get(m_types.unwrapNullable(ft)).kind;
            return uk == TypeKind::AnyRef || uk == TypeKind::Interface || uk == TypeKind::Function;
        };

        if (meta.equalsFuncId == INVALID_LIR_ID) {
            std::vector<HirParam> params = {
                HirParam{0u, stAst.loc, "this", meta.typeId},
                HirParam{1u, stAst.loc, "other", meta.typeId},
            };
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = stAst.loc;
            blk->type = m_types.unitType();

            auto ordEq = std::make_unique<HirExpr>();
            ordEq->kind = HirExpr::Kind::Equals;
            ordEq->loc = stAst.loc;
            ordEq->type = m_types.booleanType();
            ordEq->lhs = makeOrdinalExpr(0u);
            ordEq->rhs = makeOrdinalExpr(1u);

            if (!anyPayload) {
                auto retOrd = std::make_unique<HirExpr>();
                retOrd->kind = HirExpr::Kind::Return;
                retOrd->loc = stAst.loc;
                retOrd->type = m_types.nothingType();
                retOrd->returnValue = std::move(ordEq);
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->loc = stAst.loc;
                st->expr = std::move(retOrd);
                blk->stmts.push_back(std::move(st));
            } else {
                auto notOrd = std::make_unique<HirExpr>();
                notOrd->kind = HirExpr::Kind::Unary;
                notOrd->loc = stAst.loc;
                notOrd->type = m_types.booleanType();
                notOrd->unaryOp = UnaryOp::Not;
                notOrd->operand = std::move(ordEq);

                auto retFalse = std::make_unique<HirExpr>();
                retFalse->kind = HirExpr::Kind::Return;
                retFalse->loc = stAst.loc;
                retFalse->type = m_types.nothingType();
                auto fb = std::make_unique<HirExpr>();
                fb->kind = HirExpr::Kind::BoolLit;
                fb->type = m_types.booleanType();
                fb->boolValue = false;
                retFalse->returnValue = std::move(fb);

                auto ifDiff = std::make_unique<HirExpr>();
                ifDiff->kind = HirExpr::Kind::If;
                ifDiff->loc = stAst.loc;
                ifDiff->type = m_types.unitType();
                ifDiff->cond = std::move(notOrd);
                ifDiff->thenBranch = std::move(retFalse);
                auto diffSt = std::make_unique<HirStmt>();
                diffSt->kind = HirStmt::Kind::Expr;
                diffSt->loc = stAst.loc;
                diffSt->expr = std::move(ifDiff);
                blk->stmts.push_back(std::move(diffSt));

                for (size_t vi = 0; vi < meta.enumVariants.size(); ++vi) {
                    const auto& vm = meta.enumVariants[vi];
                    if (!vm.hasPayload) {
                        continue;
                    }
                    auto vBlk = std::make_unique<HirExpr>();
                    vBlk->kind = HirExpr::Kind::Block;
                    vBlk->loc = stAst.loc;
                    vBlk->type = m_types.unitType();

                    for (size_t fi = 0; fi < vm.fieldTypes.size(); ++fi) {
                        TypeId ft = vm.fieldTypes[fi];
                        auto lhsFld = std::make_unique<HirExpr>();
                        lhsFld->kind = HirExpr::Kind::EnumFieldAccess;
                        lhsFld->loc = stAst.loc;
                        lhsFld->type = ft;
                        lhsFld->object = makeThisRef(stAst.loc);
                        lhsFld->enumVariantIndex = static_cast<uint32_t>(vi);
                        lhsFld->fieldIndex = vm.variantFieldIndices[fi];
                        lhsFld->symbolId = vm.physicalFieldIndices[fi];

                        auto otherRef = std::make_unique<HirExpr>();
                        otherRef->kind = HirExpr::Kind::ParamRef;
                        otherRef->loc = stAst.loc;
                        otherRef->type = meta.typeId;
                        otherRef->symbolId = 1u;

                        auto rhsFld = std::make_unique<HirExpr>();
                        rhsFld->kind = HirExpr::Kind::EnumFieldAccess;
                        rhsFld->loc = stAst.loc;
                        rhsFld->type = ft;
                        rhsFld->object = std::move(otherRef);
                        rhsFld->enumVariantIndex = static_cast<uint32_t>(vi);
                        rhsFld->fieldIndex = vm.variantFieldIndices[fi];
                        rhsFld->symbolId = vm.physicalFieldIndices[fi];

                        auto eq = std::make_unique<HirExpr>();
                        eq->kind = isDynamicEqField(ft) ? HirExpr::Kind::AnyEquals : HirExpr::Kind::Equals;
                        eq->loc = stAst.loc;
                        eq->type = m_types.booleanType();
                        eq->lhs = std::move(lhsFld);
                        eq->rhs = std::move(rhsFld);

                        auto neq = std::make_unique<HirExpr>();
                        neq->kind = HirExpr::Kind::Unary;
                        neq->loc = stAst.loc;
                        neq->type = m_types.booleanType();
                        neq->unaryOp = UnaryOp::Not;
                        neq->operand = std::move(eq);

                        auto rf = std::make_unique<HirExpr>();
                        rf->kind = HirExpr::Kind::Return;
                        rf->loc = stAst.loc;
                        rf->type = m_types.nothingType();
                        auto fb2 = std::make_unique<HirExpr>();
                        fb2->kind = HirExpr::Kind::BoolLit;
                        fb2->type = m_types.booleanType();
                        fb2->boolValue = false;
                        rf->returnValue = std::move(fb2);

                        auto ifNeq = std::make_unique<HirExpr>();
                        ifNeq->kind = HirExpr::Kind::If;
                        ifNeq->loc = stAst.loc;
                        ifNeq->type = m_types.unitType();
                        ifNeq->cond = std::move(neq);
                        ifNeq->thenBranch = std::move(rf);
                        auto nst = std::make_unique<HirStmt>();
                        nst->kind = HirStmt::Kind::Expr;
                        nst->loc = stAst.loc;
                        nst->expr = std::move(ifNeq);
                        vBlk->stmts.push_back(std::move(nst));
                    }

                    auto rt = std::make_unique<HirExpr>();
                    rt->kind = HirExpr::Kind::Return;
                    rt->loc = stAst.loc;
                    rt->type = m_types.nothingType();
                    auto tb = std::make_unique<HirExpr>();
                    tb->kind = HirExpr::Kind::BoolLit;
                    tb->type = m_types.booleanType();
                    tb->boolValue = true;
                    rt->returnValue = std::move(tb);
                    auto rtSt = std::make_unique<HirStmt>();
                    rtSt->kind = HirStmt::Kind::Expr;
                    rtSt->loc = stAst.loc;
                    rtSt->expr = std::move(rt);
                    vBlk->stmts.push_back(std::move(rtSt));

                    auto ifVar = std::make_unique<HirExpr>();
                    ifVar->kind = HirExpr::Kind::If;
                    ifVar->loc = stAst.loc;
                    ifVar->type = m_types.unitType();
                    ifVar->cond = makeVariantCheck(static_cast<uint32_t>(vi));
                    ifVar->thenBranch = std::move(vBlk);
                    auto vst = std::make_unique<HirStmt>();
                    vst->kind = HirStmt::Kind::Expr;
                    vst->loc = stAst.loc;
                    vst->expr = std::move(ifVar);
                    blk->stmts.push_back(std::move(vst));
                }

                auto retTrue = std::make_unique<HirExpr>();
                retTrue->kind = HirExpr::Kind::Return;
                retTrue->loc = stAst.loc;
                retTrue->type = m_types.nothingType();
                auto tbEnd = std::make_unique<HirExpr>();
                tbEnd->kind = HirExpr::Kind::BoolLit;
                tbEnd->type = m_types.booleanType();
                tbEnd->boolValue = true;
                retTrue->returnValue = std::move(tbEnd);
                auto retSt = std::make_unique<HirStmt>();
                retSt->kind = HirStmt::Kind::Expr;
                retSt->loc = stAst.loc;
                retSt->expr = std::move(retTrue);
                blk->stmts.push_back(std::move(retSt));
            }
            meta.equalsFuncId = addSynthFunc("equals", std::move(params), m_types.booleanType(), std::move(blk), 2u);
            meta.methodOverloads["equals"].push_back(meta.equalsFuncId);
        }

        if (meta.hashCodeFuncId == INVALID_LIR_ID) {
            std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = stAst.loc;
            blk->type = m_types.unitType();

            if (!anyPayload) {
                auto retOrd = std::make_unique<HirExpr>();
                retOrd->kind = HirExpr::Kind::Return;
                retOrd->loc = stAst.loc;
                retOrd->type = m_types.nothingType();
                retOrd->returnValue = makeOrdinalExpr(0u);
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->loc = stAst.loc;
                st->expr = std::move(retOrd);
                blk->stmts.push_back(std::move(st));
                meta.hashCodeFuncId = addSynthFunc("hashCode", std::move(params), m_types.intType(), std::move(blk), 1u);
            } else {
                auto hDecl = std::make_unique<HirStmt>();
                hDecl->kind = HirStmt::Kind::VarDecl;
                hDecl->loc = stAst.loc;
                hDecl->varId = 1u;
                hDecl->isVal = false;
                hDecl->varType = m_types.intType();
                hDecl->varName = "_h";
                hDecl->value = makeOrdinalExpr(0u);
                blk->stmts.push_back(std::move(hDecl));

                for (size_t vi = 0; vi < meta.enumVariants.size(); ++vi) {
                    const auto& vm = meta.enumVariants[vi];
                    if (!vm.hasPayload) {
                        continue;
                    }
                    auto vBlk = std::make_unique<HirExpr>();
                    vBlk->kind = HirExpr::Kind::Block;
                    vBlk->loc = stAst.loc;
                    vBlk->type = m_types.unitType();

                    for (size_t fi = 0; fi < vm.fieldTypes.size(); ++fi) {
                        TypeId ft = vm.fieldTypes[fi];
                        auto hRef = std::make_unique<HirExpr>();
                        hRef->kind = HirExpr::Kind::LocalRef;
                        hRef->type = m_types.intType();
                        hRef->symbolId = 1u;

                        auto c31 = std::make_unique<HirExpr>();
                        c31->kind = HirExpr::Kind::IntLit;
                        c31->type = m_types.intType();
                        c31->rawIntBits = 31ULL;

                        auto mul = std::make_unique<HirExpr>();
                        mul->kind = HirExpr::Kind::Binary;
                        mul->binaryOp = HirBinaryOp::Mul;
                        mul->type = m_types.intType();
                        mul->lhs = std::move(hRef);
                        mul->rhs = std::move(c31);

                        auto fldAcc = std::make_unique<HirExpr>();
                        fldAcc->kind = HirExpr::Kind::EnumFieldAccess;
                        fldAcc->loc = stAst.loc;
                        fldAcc->type = ft;
                        fldAcc->object = makeThisRef(stAst.loc);
                        fldAcc->enumVariantIndex = static_cast<uint32_t>(vi);
                        fldAcc->fieldIndex = vm.variantFieldIndices[fi];
                        fldAcc->symbolId = vm.physicalFieldIndices[fi];

                        auto fldHash = std::make_unique<HirExpr>();
                        fldHash->kind = isDynamicEqField(ft) ? HirExpr::Kind::AnyHashCode : HirExpr::Kind::HashCode;
                        fldHash->type = m_types.intType();
                        fldHash->operand = std::move(fldAcc);

                        auto add = std::make_unique<HirExpr>();
                        add->kind = HirExpr::Kind::Binary;
                        add->binaryOp = HirBinaryOp::Add;
                        add->type = m_types.intType();
                        add->lhs = std::move(mul);
                        add->rhs = std::move(fldHash);

                        auto assign = std::make_unique<HirStmt>();
                        assign->kind = HirStmt::Kind::Assign;
                        assign->assignOp = AssignOp::Assign;
                        assign->lvalue.rootKind = HirLValue::RootKind::Local;
                        assign->lvalue.rootId = 1u;
                        assign->lvalue.rootType = m_types.intType();
                        assign->value = std::move(add);
                        vBlk->stmts.push_back(std::move(assign));
                    }

                    auto ifVar = std::make_unique<HirExpr>();
                    ifVar->kind = HirExpr::Kind::If;
                    ifVar->loc = stAst.loc;
                    ifVar->type = m_types.unitType();
                    ifVar->cond = makeVariantCheck(static_cast<uint32_t>(vi));
                    ifVar->thenBranch = std::move(vBlk);
                    auto vst = std::make_unique<HirStmt>();
                    vst->kind = HirStmt::Kind::Expr;
                    vst->loc = stAst.loc;
                    vst->expr = std::move(ifVar);
                    blk->stmts.push_back(std::move(vst));
                }

                auto retH = std::make_unique<HirExpr>();
                retH->kind = HirExpr::Kind::Return;
                retH->type = m_types.nothingType();
                auto hOut = std::make_unique<HirExpr>();
                hOut->kind = HirExpr::Kind::LocalRef;
                hOut->type = m_types.intType();
                hOut->symbolId = 1u;
                retH->returnValue = std::move(hOut);
                auto retStmt = std::make_unique<HirStmt>();
                retStmt->kind = HirStmt::Kind::Expr;
                retStmt->expr = std::move(retH);
                blk->stmts.push_back(std::move(retStmt));
                meta.hashCodeFuncId = addSynthFunc("hashCode", std::move(params), m_types.intType(), std::move(blk), 2u);
            }
            meta.methodOverloads["hashCode"].push_back(meta.hashCodeFuncId);
        }

        if (meta.toStringFuncId == INVALID_LIR_ID) {
            std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->loc = stAst.loc;
            blk->type = m_types.unitType();

            if (anyPayload) {
                for (size_t vi = 0; vi < meta.enumVariants.size(); ++vi) {
                    const auto& vm = meta.enumVariants[vi];
                    if (!vm.hasPayload) {
                        continue;
                    }
                    auto tmpl = std::make_unique<HirExpr>();
                    tmpl->kind = HirExpr::Kind::StringTemplate;
                    tmpl->loc = stAst.loc;
                    tmpl->type = m_types.stringType();
                    for (size_t fi = 0; fi < vm.fieldNames.size(); ++fi) {
                        TypeId ft = vm.fieldTypes[fi];
                        if (fi == 0) {
                            tmpl->templateParts.push_back(vm.name + "(" + vm.fieldNames[fi] + "=");
                        } else {
                            tmpl->templateParts.push_back(", " + vm.fieldNames[fi] + "=");
                        }
                        auto fldAcc = std::make_unique<HirExpr>();
                        fldAcc->kind = HirExpr::Kind::EnumFieldAccess;
                        fldAcc->loc = stAst.loc;
                        fldAcc->type = ft;
                        fldAcc->object = makeThisRef(stAst.loc);
                        fldAcc->enumVariantIndex = static_cast<uint32_t>(vi);
                        fldAcc->fieldIndex = vm.variantFieldIndices[fi];
                        fldAcc->symbolId = vm.physicalFieldIndices[fi];

                        auto toStr = std::make_unique<HirExpr>();
                        toStr->kind = isDynamicEqField(ft) ? HirExpr::Kind::AnyToString : HirExpr::Kind::ToString;
                        toStr->loc = stAst.loc;
                        toStr->type = m_types.stringType();
                        toStr->operand = std::move(fldAcc);
                        tmpl->templateExprs.push_back(std::move(toStr));
                    }
                    tmpl->templateParts.push_back(")");

                    auto retV = std::make_unique<HirExpr>();
                    retV->kind = HirExpr::Kind::Return;
                    retV->loc = stAst.loc;
                    retV->type = m_types.nothingType();
                    retV->returnValue = std::move(tmpl);
                    auto ifVar = std::make_unique<HirExpr>();
                    ifVar->kind = HirExpr::Kind::If;
                    ifVar->loc = stAst.loc;
                    ifVar->type = m_types.unitType();
                    ifVar->cond = makeVariantCheck(static_cast<uint32_t>(vi));
                    ifVar->thenBranch = std::move(retV);
                    auto vst = std::make_unique<HirStmt>();
                    vst->kind = HirStmt::Kind::Expr;
                    vst->loc = stAst.loc;
                    vst->expr = std::move(ifVar);
                    blk->stmts.push_back(std::move(vst));
                }
            }

            auto pRef = makeThisRef(stAst.loc);
            auto ename = std::make_unique<HirExpr>();
            ename->kind = HirExpr::Kind::EnumName;
            ename->loc = stAst.loc;
            ename->type = m_types.stringType();
            ename->object = std::move(pRef);
            auto retN = std::make_unique<HirExpr>();
            retN->kind = HirExpr::Kind::Return;
            retN->loc = stAst.loc;
            retN->type = m_types.nothingType();
            retN->returnValue = std::move(ename);
            auto retSt = std::make_unique<HirStmt>();
            retSt->kind = HirStmt::Kind::Expr;
            retSt->loc = stAst.loc;
            retSt->expr = std::move(retN);
            blk->stmts.push_back(std::move(retSt));

            meta.toStringFuncId = addSynthFunc("toString", std::move(params), m_types.stringType(), std::move(blk), 1u);
            meta.methodOverloads["toString"].push_back(meta.toStringFuncId);
        }
        mod.objectProtocols[meta.typeId] = {meta.toStringFuncId, meta.hashCodeFuncId, meta.equalsFuncId};
        return;
    }

    // struct 与 data struct 按所有存储字段合成默认成员；data class 按主构造参数合成默认成员；普通 class 使用身份相等与身份哈希
    bool synthesizeEqHashToStr = (!isClass) || meta.isData;
    size_t synthFieldCount = isClass ? meta.primaryParamCount : (sInfo.fields.size() >= meta.captures.size() ? sInfo.fields.size() - meta.captures.size() : sInfo.fields.size());
    HirExpr::Kind fieldAccKind = isClass ? HirExpr::Kind::ClassFieldAccess : HirExpr::Kind::FieldAccess;

    if (synthesizeEqHashToStr && meta.equalsFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {
            HirParam{0u, stAst.loc, "this", meta.typeId},
            HirParam{1u, stAst.loc, "other", meta.typeId},
        };
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        for (uint32_t fi = 0; fi < static_cast<uint32_t>(synthFieldCount) && fi < static_cast<uint32_t>(sInfo.fields.size()); ++fi) {
            const auto& fld = sInfo.fields[fi];
            auto lhsFld = std::make_unique<HirExpr>();
            lhsFld->kind = fieldAccKind;
            lhsFld->loc = stAst.loc;
            lhsFld->type = fld.type;
            lhsFld->object = makeThisRef(stAst.loc);
            lhsFld->fieldIndex = fi;

            auto otherRef = std::make_unique<HirExpr>();
            otherRef->kind = HirExpr::Kind::ParamRef;
            otherRef->loc = stAst.loc;
            otherRef->type = meta.typeId;
            otherRef->symbolId = 1u;

            auto rhsFld = std::make_unique<HirExpr>();
            rhsFld->kind = fieldAccKind;
            rhsFld->loc = stAst.loc;
            rhsFld->type = fld.type;
            rhsFld->object = std::move(otherRef);
            rhsFld->fieldIndex = fi;

            auto eq = std::make_unique<HirExpr>();
            TypeKind fuk = m_types.get(m_types.unwrapNullable(fld.type)).kind;
            if (fuk == TypeKind::AnyRef || fuk == TypeKind::Interface || fuk == TypeKind::Function) {
                eq->kind = HirExpr::Kind::AnyEquals;
            } else {
                eq->kind = HirExpr::Kind::Equals;
            }
            eq->loc = stAst.loc;
            eq->type = m_types.booleanType();
            eq->lhs = std::move(lhsFld);
            eq->rhs = std::move(rhsFld);

            auto notEq = std::make_unique<HirExpr>();
            notEq->kind = HirExpr::Kind::Unary;
            notEq->loc = stAst.loc;
            notEq->type = m_types.booleanType();
            notEq->unaryOp = UnaryOp::Not;
            notEq->operand = std::move(eq);

            auto retFalse = std::make_unique<HirExpr>();
            retFalse->kind = HirExpr::Kind::Return;
            retFalse->loc = stAst.loc;
            retFalse->type = m_types.nothingType();
            auto fb = std::make_unique<HirExpr>();
            fb->kind = HirExpr::Kind::BoolLit;
            fb->type = m_types.booleanType();
            fb->boolValue = false;
            retFalse->returnValue = std::move(fb);

            auto ifNot = std::make_unique<HirExpr>();
            ifNot->kind = HirExpr::Kind::If;
            ifNot->loc = stAst.loc;
            ifNot->type = m_types.unitType();
            ifNot->cond = std::move(notEq);
            ifNot->thenBranch = std::move(retFalse);

            auto st = std::make_unique<HirStmt>();
            st->kind = HirStmt::Kind::Expr;
            st->loc = stAst.loc;
            st->expr = std::move(ifNot);
            blk->stmts.push_back(std::move(st));
        }

        auto retTrue = std::make_unique<HirExpr>();
        retTrue->kind = HirExpr::Kind::Return;
        retTrue->loc = stAst.loc;
        retTrue->type = m_types.nothingType();
        auto tb = std::make_unique<HirExpr>();
        tb->kind = HirExpr::Kind::BoolLit;
        tb->type = m_types.booleanType();
        tb->boolValue = true;
        retTrue->returnValue = std::move(tb);

        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->loc = stAst.loc;
        retStmt->expr = std::move(retTrue);
        blk->stmts.push_back(std::move(retStmt));

        meta.equalsFuncId = addSynthFunc("equals", std::move(params), m_types.booleanType(), std::move(blk), 2u);
        meta.methodOverloads["equals"].push_back(meta.equalsFuncId);
    }

    if (synthesizeEqHashToStr && meta.hashCodeFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        auto hDecl = std::make_unique<HirStmt>();
        hDecl->kind = HirStmt::Kind::VarDecl;
        hDecl->loc = stAst.loc;
        hDecl->varId = 1u;
        hDecl->isVal = false;
        hDecl->varType = m_types.intType();
        hDecl->varName = "_h";
        auto zero = std::make_unique<HirExpr>();
        zero->kind = HirExpr::Kind::IntLit;
        zero->type = m_types.intType();
        zero->rawIntBits = 0;
        hDecl->value = std::move(zero);
        blk->stmts.push_back(std::move(hDecl));

        for (uint32_t fi = 0; fi < static_cast<uint32_t>(synthFieldCount) && fi < static_cast<uint32_t>(sInfo.fields.size()); ++fi) {
            const auto& fld = sInfo.fields[fi];
            auto hRef = std::make_unique<HirExpr>();
            hRef->kind = HirExpr::Kind::LocalRef;
            hRef->type = m_types.intType();
            hRef->symbolId = 1u;

            auto c31 = std::make_unique<HirExpr>();
            c31->kind = HirExpr::Kind::IntLit;
            c31->type = m_types.intType();
            c31->rawIntBits = 31ULL;

            auto mul = std::make_unique<HirExpr>();
            mul->kind = HirExpr::Kind::Binary;
            mul->binaryOp = HirBinaryOp::Mul;
            mul->type = m_types.intType();
            mul->lhs = std::move(hRef);
            mul->rhs = std::move(c31);

            auto fldAcc = std::make_unique<HirExpr>();
            fldAcc->kind = fieldAccKind;
            fldAcc->type = fld.type;
            fldAcc->object = makeThisRef(stAst.loc);
            fldAcc->fieldIndex = fi;

            auto fldHash = std::make_unique<HirExpr>();
            TypeKind fuk = m_types.get(m_types.unwrapNullable(fld.type)).kind;
            if (fuk == TypeKind::AnyRef || fuk == TypeKind::Interface || fuk == TypeKind::Function) {
                fldHash->kind = HirExpr::Kind::AnyHashCode;
            } else {
                fldHash->kind = HirExpr::Kind::HashCode;
            }
            fldHash->type = m_types.intType();
            fldHash->operand = std::move(fldAcc);

            auto add = std::make_unique<HirExpr>();
            add->kind = HirExpr::Kind::Binary;
            add->binaryOp = HirBinaryOp::Add;
            add->type = m_types.intType();
            add->lhs = std::move(mul);
            add->rhs = std::move(fldHash);

            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = 1u;
            assign->lvalue.rootType = m_types.intType();
            assign->value = std::move(add);
            blk->stmts.push_back(std::move(assign));
        }

        auto retH = std::make_unique<HirExpr>();
        retH->kind = HirExpr::Kind::Return;
        retH->type = m_types.nothingType();
        auto hOut = std::make_unique<HirExpr>();
        hOut->kind = HirExpr::Kind::LocalRef;
        hOut->type = m_types.intType();
        hOut->symbolId = 1u;
        retH->returnValue = std::move(hOut);

        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->expr = std::move(retH);
        blk->stmts.push_back(std::move(retStmt));

        meta.hashCodeFuncId = addSynthFunc("hashCode", std::move(params), m_types.intType(), std::move(blk), 2u);
        meta.methodOverloads["hashCode"].push_back(meta.hashCodeFuncId);
    }

    if (synthesizeEqHashToStr && meta.toStringFuncId == INVALID_LIR_ID) {
        std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
        auto blk = std::make_unique<HirExpr>();
        blk->kind = HirExpr::Kind::Block;
        blk->loc = stAst.loc;
        blk->type = m_types.unitType();

        auto tmpl = std::make_unique<HirExpr>();
        tmpl->kind = HirExpr::Kind::StringTemplate;
        tmpl->loc = stAst.loc;
        tmpl->type = m_types.stringType();
        size_t fieldLimit = std::min(synthFieldCount, sInfo.fields.size());
        if (fieldLimit == 0) {
            tmpl->templateParts.push_back(sInfo.name + "()");
        } else {
            for (uint32_t fi = 0; fi < static_cast<uint32_t>(fieldLimit); ++fi) {
                const auto& fld = sInfo.fields[fi];
                if (fi == 0) {
                    tmpl->templateParts.push_back(sInfo.name + "(" + fld.name + "=");
                } else {
                    tmpl->templateParts.push_back(", " + fld.name + "=");
                }
                auto fldAcc = std::make_unique<HirExpr>();
                fldAcc->kind = fieldAccKind;
                fldAcc->loc = stAst.loc;
                fldAcc->type = fld.type;
                fldAcc->object = makeThisRef(stAst.loc);
                fldAcc->fieldIndex = fi;

                auto toStr = std::make_unique<HirExpr>();
                TypeKind fuk = m_types.get(m_types.unwrapNullable(fld.type)).kind;
                if (fuk == TypeKind::AnyRef || fuk == TypeKind::Interface || fuk == TypeKind::Function) {
                    toStr->kind = HirExpr::Kind::AnyToString;
                } else {
                    toStr->kind = HirExpr::Kind::ToString;
                }
                toStr->loc = stAst.loc;
                toStr->type = m_types.stringType();
                toStr->operand = std::move(fldAcc);
                tmpl->templateExprs.push_back(std::move(toStr));
            }
            tmpl->templateParts.push_back(")");
        }

        auto retS = std::make_unique<HirExpr>();
        retS->kind = HirExpr::Kind::Return;
        retS->loc = stAst.loc;
        retS->type = m_types.nothingType();
        retS->returnValue = std::move(tmpl);
        auto retStmt = std::make_unique<HirStmt>();
        retStmt->kind = HirStmt::Kind::Expr;
        retStmt->loc = stAst.loc;
        retStmt->expr = std::move(retS);
        blk->stmts.push_back(std::move(retStmt));

        meta.toStringFuncId = addSynthFunc("toString", std::move(params), m_types.stringType(), std::move(blk), 1u);
        meta.methodOverloads["toString"].push_back(meta.toStringFuncId);
    }

    if (meta.isData) {
        for (size_t pi = 0; pi < meta.primaryParamCount; ++pi) {
            if (pi >= meta.primaryParamIsField.size() || !meta.primaryParamIsField[pi] || pi >= sInfo.fields.size()) {
                continue;
            }
            std::string compName = "component" + std::to_string(pi + 1);
            if (meta.methodOverloads.find(compName) != meta.methodOverloads.end()) {
                continue;
            }
            TypeId fType = sInfo.fields[pi].type;
            std::vector<HirParam> params = {HirParam{0u, stAst.loc, "this", meta.typeId}};
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->type = m_types.unitType();

            auto fldAcc = std::make_unique<HirExpr>();
            fldAcc->kind = fieldAccKind;
            fldAcc->type = fType;
            fldAcc->object = makeThisRef(stAst.loc);
            fldAcc->fieldIndex = static_cast<uint32_t>(pi);

            auto ret = std::make_unique<HirExpr>();
            ret->kind = HirExpr::Kind::Return;
            ret->type = m_types.nothingType();
            ret->returnValue = std::move(fldAcc);
            auto st = std::make_unique<HirStmt>();
            st->kind = HirStmt::Kind::Expr;
            st->expr = std::move(ret);
            blk->stmts.push_back(std::move(st));

            uint32_t cid = addSynthFunc(compName, std::move(params), fType, std::move(blk), 1u);
            meta.methodOverloads[compName].push_back(cid);
            meta.componentFuncIds.push_back(cid);
        }
    }

    if (meta.toStringFuncId != INVALID_LIR_ID || meta.hashCodeFuncId != INVALID_LIR_ID || meta.equalsFuncId != INVALID_LIR_ID)
        mod.objectProtocols[meta.typeId] = {meta.toStringFuncId, meta.hashCodeFuncId, meta.equalsFuncId};

    // 为本模块定义的 class 填充固定 3 槽根引用虚表（0=toString, 1=hashCode, 2=equals）
    if (isClass && !meta.isDep) {
        if (meta.equalsFuncId != INVALID_LIR_ID) {
            std::vector<HirParam> params = {
                HirParam{0u, stAst.loc, "this", meta.typeId},
                HirParam{1u, stAst.loc, "other", m_types.anyRefType()},
            };
            auto callEq = std::make_unique<HirExpr>();
            callEq->kind = HirExpr::Kind::MethodCall;
            callEq->loc = stAst.loc;
            callEq->symbolId = meta.equalsFuncId;
            callEq->type = m_types.booleanType();
            callEq->object = makeThisRef(stAst.loc);
            auto otherRef = std::make_unique<HirExpr>();
            otherRef->kind = HirExpr::Kind::ParamRef;
            otherRef->loc = stAst.loc;
            otherRef->type = params[1].type;
            otherRef->symbolId = 1u;
            // 保留虚表入口的 AnyRef 参数类型，在转调具体 equals 时显式恢复接收者类型。
            callEq->callArgs.push_back(HirCallArgInit{1u, wrapUncheckedRefCastIfNeeded(std::move(otherRef), meta.typeId)});

            auto retEq = std::make_unique<HirExpr>();
            retEq->kind = HirExpr::Kind::Return;
            retEq->loc = stAst.loc;
            retEq->type = m_types.nothingType();
            retEq->returnValue = std::move(callEq);
            auto st = std::make_unique<HirStmt>();
            st->kind = HirStmt::Kind::Expr;
            st->expr = std::move(retEq);
            auto blk = std::make_unique<HirExpr>();
            blk->kind = HirExpr::Kind::Block;
            blk->type = m_types.unitType();
            blk->stmts.push_back(std::move(st));

            meta.anyEqualsFuncId = addSynthFunc("<any_equals>", std::move(params), m_types.booleanType(), std::move(blk), 2u);
        }
        // AnyRef 的根虚表没有隐藏实参。仅为需要取上下文的槽生成分派适配，静态调用仍只指向原声明
        auto dispatchEntry = [&](uint32_t target, const char* name, TypeId result) {
            if (!m_logical || target == INVALID_LIR_ID)
                return target;
            if (!m_logical->hasProvider(m_funcSigs.at(target).astDecl))
                return target;
            auto receiver = makeThisRef(stAst.loc);
            receiver->type = m_types.anyRefType();
            auto call = std::make_unique<HirExpr>();
            call->kind = HirExpr::Kind::MethodCall;
            call->loc = stAst.loc;
            call->symbolId = target;
            call->type = result;
            call->object = wrapUncheckedRefCastIfNeeded(std::move(receiver), meta.typeId);
            auto id = addSynthFunc(name, {HirParam{0u, stAst.loc, "this", m_types.anyRefType()}}, result, std::move(call), 1u);
            mod.functions.at(id).isExprBody = true;
            return id;
        };
        auto stringEntry = dispatchEntry(meta.toStringFuncId, "<any_to_string>", m_types.stringType());
        auto hashEntry = dispatchEntry(meta.hashCodeFuncId, "<any_hash>", m_types.intType());
        m_types.setTypeBaseVTable(meta.typeId, stringEntry, hashEntry, meta.anyEqualsFuncId);
    }
}

void TypeChecker::ensureGlobalTypeResolved(const GlobalInfo* gb, const SourceLoc& useLoc) {
    if (gb == nullptr || gb->isConst || gb->isDep || gb->isNative || gb->checked || gb->id == INVALID_LIR_ID || gb->astDecl == nullptr || m_hirMod == nullptr) {
        return;
    }
    auto* mutGb = const_cast<GlobalInfo*>(gb);
    bool needsLazyCheck = !m_types.isValid(mutGb->type) || (mutGb->astDecl->delegateExpr != nullptr);
    if (!needsLazyCheck) {
        return;
    }
    if (mutGb->checking) {
        diagError(m_currentFile, useLoc, "cannot infer type of cyclic top-level variable '" + mutGb->astDecl->name + "'; declare an explicit type");
        if (!m_types.isValid(mutGb->type)) {
            mutGb->type = m_types.invalidType();
        }
        return;
    }
    checkGlobal(*mutGb->astDecl, mutGb->id, mutGb->sourceFile, *m_hirMod);
}

void TypeChecker::checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, const std::string& file, HirModule& mod) {
    const FileScope* entryFs = fileScopeByPath(file);
    std::string entryNs = (entryFs != nullptr) ? entryFs->namespaceName : m_moduleName;
    uint32_t entryFid = (entryFs != nullptr) ? entryFs->fileId : 0u;
    std::string entryKey = (astGlobal.visibility == AstVisibility::Private) ? (entryNs + ".#f" + std::to_string(entryFid) + "." + astGlobal.name) : (entryNs + "." + astGlobal.name);
    auto entryIt = m_globals.find(entryKey);
    if (entryIt != m_globals.end()) {
        if (entryIt->second.checked || entryIt->second.checking || entryIt->second.isNative) {
            return;
        }
        entryIt->second.checking = true;
    }

    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    m_state.inGlobalInit = true;
    std::string savedFile = m_currentFile;
    m_currentFile = file;

    if (astGlobal.initExpr) {
        collectBoxedVarDeclsForExpr(astGlobal.initExpr.get());
    }

    TypeId annotType = mod.globals[globalId].type;
    if (astGlobal.delegateExpr) {
        collectBoxedVarDeclsForExpr(astGlobal.delegateExpr.get());
        auto delHir = checkExpr(*astGlobal.delegateExpr, INVALID_TYPE_ID, false);
        TypeId delType = delHir->type;
        uint32_t getFn = INVALID_LIR_ID;
        uint32_t setFn = INVALID_LIR_ID;
        bool setMut = false;
        TypeId propType = INVALID_TYPE_ID;
        if (resolvePropertyDelegate(delType, astGlobal.isVal, annotType, astGlobal.loc, file, getFn, setFn, setMut, propType)) {
            isTypeVisibleAndDegradeAnon(propType, astGlobal.visibility, astGlobal.loc, file);
            mod.globals[globalId].type = delType;
            mod.globals[globalId].isVal = false;
            mod.globals[globalId].initExpr = std::move(delHir);

            auto registerSynth = [&](FuncSig sig, HirFunction hf) -> uint32_t {
                uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
                sig.id = id;
                hf.id = id;
                m_funcSigs.push_back(std::move(sig));
                mod.functions.push_back(std::move(hf));
                if (m_funcChecked.size() <= id) {
                    m_funcChecked.resize(id + 1, false);
                }
                m_funcChecked[id] = true;
                return id;
            };

            uint32_t synthGetId = INVALID_LIR_ID;
            {
                FuncSig gsig;
                gsig.name = "<get-" + astGlobal.name + ">";
                gsig.sourceFile = file;
                gsig.visibility = astGlobal.visibility;
                gsig.loc = astGlobal.loc;
                gsig.returnType = propType;
                gsig.returnTypeKnown = true;

                auto gRef = std::make_unique<HirExpr>();
                gRef->kind = HirExpr::Kind::GlobalRef;
                gRef->loc = astGlobal.loc;
                gRef->symbolId = globalId;
                gRef->type = delType;
                auto callGet = std::make_unique<HirExpr>();
                callGet->kind = HirExpr::Kind::MethodCall;
                callGet->loc = astGlobal.loc;
                callGet->symbolId = getFn;
                callGet->type = m_funcSigs[getFn].returnType;
                callGet->object = std::move(gRef);
                auto ret = std::make_unique<HirExpr>();
                ret->kind = HirExpr::Kind::Return;
                ret->loc = astGlobal.loc;
                ret->type = m_types.nothingType();
                ret->returnValue = coerceExprToType(std::move(callGet), propType, astGlobal.loc, nullptr);
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->expr = std::move(ret);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(st));

                HirFunction ghf;
                ghf.loc = astGlobal.loc;
                ghf.sourceFile = file;
                ghf.name = gsig.name;
                ghf.returnType = propType;
                ghf.body = std::move(blk);
                ghf.localCount = 0u;
                synthGetId = registerSynth(std::move(gsig), std::move(ghf));
            }
            uint32_t synthSetId = INVALID_LIR_ID;
            if (!astGlobal.isVal && setFn != INVALID_LIR_ID) {
                FuncSig ssig;
                ssig.name = "<set-" + astGlobal.name + ">";
                ssig.sourceFile = file;
                ssig.visibility = astGlobal.visibility;
                ssig.loc = astGlobal.loc;
                ssig.paramNames = {"value"};
                ssig.paramTypes = {propType};
                ssig.paramDefaults = {nullptr};
                ssig.returnType = m_types.unitType();
                ssig.returnTypeKnown = true;

                auto callSet = std::make_unique<HirExpr>();
                callSet->kind = HirExpr::Kind::MethodCall;
                callSet->loc = astGlobal.loc;
                callSet->symbolId = setFn;
                callSet->type = m_types.unitType();
                auto valRef = std::make_unique<HirExpr>();
                valRef->kind = HirExpr::Kind::ParamRef;
                valRef->loc = astGlobal.loc;
                valRef->type = propType;
                valRef->symbolId = 0u;
                callSet->callArgs.push_back(HirCallArgInit{1u, coerceExprToType(std::move(valRef), m_funcSigs[setFn].paramTypes[1], astGlobal.loc, nullptr)});
                if (setMut) {
                    callSet->isMutatingCall = true;
                    callSet->mutatingLValue.rootKind = HirLValue::RootKind::Global;
                    callSet->mutatingLValue.rootId = globalId;
                    callSet->mutatingLValue.rootType = delType;
                } else {
                    auto gRef = std::make_unique<HirExpr>();
                    gRef->kind = HirExpr::Kind::GlobalRef;
                    gRef->loc = astGlobal.loc;
                    gRef->symbolId = globalId;
                    gRef->type = delType;
                    callSet->object = std::move(gRef);
                }
                auto st = std::make_unique<HirStmt>();
                st->kind = HirStmt::Kind::Expr;
                st->expr = std::move(callSet);
                auto blk = std::make_unique<HirExpr>();
                blk->kind = HirExpr::Kind::Block;
                blk->type = m_types.unitType();
                blk->stmts.push_back(std::move(st));

                HirFunction shf;
                shf.loc = astGlobal.loc;
                shf.sourceFile = file;
                shf.name = ssig.name;
                shf.params = {HirParam{0u, astGlobal.loc, "value", propType}};
                shf.returnType = m_types.unitType();
                shf.body = std::move(blk);
                shf.localCount = 1u;
                synthSetId = registerSynth(std::move(ssig), std::move(shf));
            }
            const FileScope* gfs = fileScopeByPath(file);
            std::string gNs = (gfs != nullptr) ? gfs->namespaceName : m_moduleName;
            uint32_t gFid = (gfs != nullptr) ? gfs->fileId : 0u;
            std::string gKey = (astGlobal.visibility == AstVisibility::Private) ? (gNs + ".#f" + std::to_string(gFid) + "." + astGlobal.name) : (gNs + "." + astGlobal.name);
            auto it = m_globals.find(gKey);
            if (it != m_globals.end()) {
                it->second.type = propType;
                it->second.isDelegated = true;
                it->second.delegateType = delType;
                it->second.getterFuncId = synthGetId;
                it->second.setterFuncId = synthSetId;
                it->second.setterIsMutating = setMut;
                it->second.initialized = true;
            }
        }
    } else if (astGlobal.initExpr) {
        auto initHir = checkExpr(*astGlobal.initExpr, annotType, false);
        TypeId finalType = annotType;
        if (!m_types.isValid(annotType)) {
            finalType = initHir->type;
            if (finalType == m_types.nothingType()) {
                diagError(file, astGlobal.loc, "cannot infer variable type from 'Nothing'");
                finalType = m_types.invalidType();
            }
            isTypeVisibleAndDegradeAnon(finalType, astGlobal.visibility, astGlobal.loc, file);
        } else if (m_types.isValid(initHir->type) && !m_types.isSubtype(initHir->type, annotType) && initHir->type != m_types.nothingType()) {
            diagError(file, astGlobal.initExpr->loc, "type mismatch: expected '" + m_types.nameOf(annotType) + "', got '" + m_types.nameOf(initHir->type) + "'");
        }
        initHir = coerceExprToType(std::move(initHir), finalType, astGlobal.initExpr->loc, nullptr);
        mod.globals[globalId].type = finalType;
        mod.globals[globalId].initExpr = std::move(initHir);
        const FileScope* gfs = fileScopeByPath(file);
        std::string gNs = (gfs != nullptr) ? gfs->namespaceName : m_moduleName;
        uint32_t gFid = (gfs != nullptr) ? gfs->fileId : 0u;
        std::string gKey = (astGlobal.visibility == AstVisibility::Private) ? (gNs + ".#f" + std::to_string(gFid) + "." + astGlobal.name) : (gNs + "." + astGlobal.name);
        auto it = m_globals.find(gKey);
        if (it != m_globals.end()) {
            it->second.type = finalType;
            it->second.initialized = true;
        }
    } else if (astGlobal.isLateinit) {
        const FileScope* gfs = fileScopeByPath(file);
        std::string gNs = (gfs != nullptr) ? gfs->namespaceName : m_moduleName;
        uint32_t gFid = (gfs != nullptr) ? gfs->fileId : 0u;
        std::string gKey = (astGlobal.visibility == AstVisibility::Private) ? (gNs + ".#f" + std::to_string(gFid) + "." + astGlobal.name) : (gNs + "." + astGlobal.name);
        auto it = m_globals.find(gKey);
        if (it != m_globals.end()) {
            it->second.initialized = true;
        }
    }
    auto finIt = m_globals.find(entryKey);
    if (finIt != m_globals.end()) {
        finIt->second.checking = false;
        finIt->second.checked = true;
    }
    if (globalId < mod.globals.size() && mod.globals[globalId].initExpr != nullptr) {
        patchCaptureDeclCounts(mod.globals[globalId].initExpr.get(), m_state.allDeclCounts);
    }
    patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

void TypeChecker::checkTypePrimaryCtor(StructMeta& meta, HirModule& mod) {
    if (meta.primaryCtorFuncId == INVALID_LIR_ID) {
        return;
    }
    uint32_t funcId = meta.primaryCtorFuncId;
    if (m_funcChecked[funcId]) {
        return;
    }
    m_funcChecked[funcId] = true;

    const auto& st = *meta.astDecl;
    const std::string& file = meta.sourceFile;
    const TypeInfo& sInfo = m_types.get(meta.typeId);
    bool isClass = (sInfo.kind == TypeKind::Class);
    HirLValueStep::Kind fldStepKind = isClass ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    bool isLocalOwner = false;
    for (const auto& lt : saved.activeLocalTypes) {
        if (lt.typeId == meta.typeId) {
            isLocalOwner = true;
            break;
        }
    }
    if (isLocalOwner) {
        size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
        m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
        m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
        m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
        m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
        m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
        m_state.activeLambdas = std::move(saved.activeLambdas);
        m_state.captureBarriers = std::move(saved.captureBarriers);
        m_state.enclosingThisStack = std::move(saved.enclosingThisStack);
        m_state.boxedVarDecls = std::move(saved.boxedVarDecls);
        m_state.lexicalPathStack = std::move(saved.lexicalPathStack);
        m_state.nextDeclScopeToken = saved.nextDeclScopeToken;
        m_state.declScopeToken = m_state.nextDeclScopeToken++;
        m_state.allDeclCounts = std::move(saved.allDeclCounts);
        m_state.createdLocalTypes = std::move(saved.createdLocalTypes);
    } else {
        collectBoxedVarDeclsForTypeBody(st, true);
    }
    m_currentFile = file;
    pushScope();
    m_state.currentReturnType = meta.typeId;
    m_state.currentStructType = meta.typeId;
    m_state.inClass = isClass;
    m_state.inStructCtorOrInit = true;
    m_state.inStructMutating = !isClass;

    auto bindConstructorParam = [&](size_t pi) {
        const auto& sig = m_funcSigs[funcId];
        LocalBinding lb;
        lb.id = static_cast<uint32_t>(pi);
        lb.isParam = true;
        lb.isVal = true;
        lb.type = sig.paramTypes[pi];
        lb.symType = pi < sig.paramSymTypes.size() ? sig.paramSymTypes[pi] : independentConcreteSym(lb.type);
        declareLocal(st.primaryParams[pi].name, lb, st.primaryParams[pi].loc);
    };
    m_state.nextLocalId = static_cast<uint32_t>(st.primaryParams.size());
    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi)
        if (!st.primaryParams[pi].hasValVar)
            bindConstructorParam(pi);

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;
    m_state.enclosingThisStack.push_back(
        EnclosingThisCtx{meta.typeId, m_state.scopes.size() - 1, selfLocalId, false, isClass, !isClass, true, m_types.nameOf(meta.typeId), "", false, {}, m_funcSigs[funcId].ownerSymType, currentLexicalPath(), ""});

    auto bodyBlk = std::make_unique<HirExpr>();
    bodyBlk->kind = HirExpr::Kind::Block;
    bodyBlk->loc = st.loc;
    bodyBlk->type = m_types.unitType();

    auto selfDecl = std::make_unique<HirStmt>();
    selfDecl->kind = HirStmt::Kind::VarDecl;
    selfDecl->loc = st.loc;
    selfDecl->varId = selfLocalId;
    selfDecl->isVal = false;
    selfDecl->varType = meta.typeId;
    selfDecl->varName = "__self";
    selfDecl->isCtorSelf = true;
    if (isClass) {
        auto alloc = std::make_unique<HirExpr>();
        alloc->kind = HirExpr::Kind::ClassAlloc;
        alloc->loc = st.loc;
        alloc->type = meta.typeId;
        selfDecl->value = std::move(alloc);
    }
    bodyBlk->stmts.push_back(std::move(selfDecl));

    FieldAssignState assignState;
    uint32_t fldCounter = 0;
    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
        if (st.primaryParams[pi].hasValVar) {
            uint32_t fidx = fldCounter++;
            assignState.def.insert(fidx);
            assignState.maybe.insert(fidx);
            TypeId pType = m_funcSigs[funcId].paramTypes[pi];
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = st.primaryParams[pi].loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = fldStepKind;
            step.fieldIndex = fidx;
            step.resultType = pType;
            assign->lvalue.steps.push_back(std::move(step));

            auto pRef = std::make_unique<HirExpr>();
            pRef->kind = HirExpr::Kind::ParamRef;
            pRef->loc = st.primaryParams[pi].loc;
            pRef->symbolId = static_cast<uint32_t>(pi);
            pRef->type = pType;
            assign->value = std::move(pRef);
            bodyBlk->stmts.push_back(std::move(assign));
        }
    }

    // 先初始化接口类委托隐藏字段（此时不可访问 this）
    if (isClass && !meta.classDelegates.empty()) {
        TypeId savedStructType = m_state.currentStructType;
        auto savedThisStack = m_state.enclosingThisStack;
        m_state.currentStructType = INVALID_TYPE_ID;
        m_state.enclosingThisStack.clear();
        // by 表达式可读全部构造参数，离开这里后 val / var 名字仍按属性解析
        pushScope();
        for (size_t pi = 0; pi < st.primaryParams.size(); ++pi)
            if (st.primaryParams[pi].hasValVar)
                bindConstructorParam(pi);
        for (const auto& cdi : meta.classDelegates) {
            assignState.def.insert(cdi.fieldIndex);
            assignState.maybe.insert(cdi.fieldIndex);
            auto delVal = checkExpr(*cdi.expr, cdi.ifaceType, false, cdi.ifaceSym);
            if (m_types.isValid(delVal->type) && !m_types.isSubtype(delVal->type, cdi.ifaceType) && delVal->type != m_types.nothingType()) {
                diagError(file, cdi.loc, "delegate expression type '" + m_types.nameOf(delVal->type) + "' does not implement interface '" + m_types.nameOf(cdi.ifaceType) + "'");
            } else {
                checkExprSymRelation(*delVal, cdi.ifaceSym, cdi.ifaceType);
            }
            delVal = coerceExprToType(std::move(delVal), cdi.ifaceType, cdi.loc, nullptr);
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = cdi.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::ClassField;
            step.fieldIndex = cdi.fieldIndex;
            step.resultType = cdi.ifaceType;
            assign->lvalue.steps.push_back(std::move(step));
            assign->value = std::move(delVal);
            bodyBlk->stmts.push_back(std::move(assign));
        }
        popScope();
        m_state.currentStructType = savedStructType;
        m_state.enclosingThisStack = std::move(savedThisStack);
    }

    for (const auto& item : st.initOrder) {
        if (item.kind == AstStructMemberItem::Kind::Field) {
            const auto& bf = st.bodyFields[item.index];
            auto pit = meta.props.find(bf.name);
            if (pit != meta.props.end() && pit->second.isDelegated && bf.delegateExpr != nullptr && pit->second.delegateFieldIndex != INVALID_LIR_ID) {
                uint32_t dfidx = pit->second.delegateFieldIndex;
                assignState.def.insert(dfidx);
                assignState.maybe.insert(dfidx);
                TypeId dType = pit->second.delegateType;
                auto delVal = checkExpr(*bf.delegateExpr, dType, false);
                delVal = coerceExprToType(std::move(delVal), dType, bf.delegateExpr->loc, nullptr);
                auto assign = std::make_unique<HirStmt>();
                assign->kind = HirStmt::Kind::Assign;
                assign->loc = bf.loc;
                assign->assignOp = AssignOp::Assign;
                assign->lvalue.rootKind = HirLValue::RootKind::Local;
                assign->lvalue.rootId = selfLocalId;
                assign->lvalue.rootType = meta.typeId;
                HirLValueStep step;
                step.kind = fldStepKind;
                step.fieldIndex = dfidx;
                step.resultType = dType;
                assign->lvalue.steps.push_back(std::move(step));
                assign->value = std::move(delVal);
                bodyBlk->stmts.push_back(std::move(assign));
                continue;
            }
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                continue;
            }
            uint32_t fidx = it->second;
            assignState.def.insert(fidx);
            assignState.maybe.insert(fidx);
            TypeId fType = m_types.get(meta.typeId).fields[fidx].type;
            const SymTypeId fieldSym = m_symTypeActive && pit != meta.props.end() ? pit->second.symType : INVALID_SYM_TYPE_ID;
            auto initVal = checkExpr(*bf.initExpr, fType, false, fieldSym);
            if (m_types.isValid(fType) && m_types.isValid(initVal->type) && !m_types.isSubtype(initVal->type, fType) && initVal->type != m_types.nothingType()) {
                diagError(file, bf.initExpr->loc, "type mismatch in field '" + bf.name + "': expected '" + m_types.nameOf(fType) + "', got '" + m_types.nameOf(initVal->type) + "'");
            } else if (m_types.isValid(fType)) {
                checkExprSymRelation(*initVal, fieldSym, fType);
            }
            initVal = coerceExprToType(std::move(initVal), fType, bf.initExpr->loc, nullptr);
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = bf.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = fldStepKind;
            step.fieldIndex = fidx;
            step.resultType = fType;
            assign->lvalue.steps.push_back(std::move(step));
            assign->value = std::move(initVal);
            bodyBlk->stmts.push_back(std::move(assign));
        } else {
            auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
            analyzeHirFieldAssignments(*blkHir, selfLocalId, meta.typeId, file, assignState, false);
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = st.initBlocks[item.index]->loc;
            stExpr->expr = std::move(blkHir);
            bodyBlk->stmts.push_back(std::move(stExpr));
        }
    }

    // 所有体字段与 init 块检查完毕后，统一将全部捕获参数（含字段初值新捕获的变量）插到 selfDecl 之后
    m_funcSigs[funcId].captureTailCount = meta.captures.size();
    std::vector<std::unique_ptr<HirStmt>> capStmts;
    for (size_t ci = 0; ci < meta.captures.size(); ++ci) {
        uint32_t pid = m_state.nextLocalId++;
        m_funcSigs[funcId].paramNames.push_back("__cap_" + std::to_string(ci));
        m_funcSigs[funcId].paramTypes.push_back(meta.captures[ci].type);
        m_funcSigs[funcId].paramDefaults.push_back(nullptr);
        mod.functions[funcId].params.push_back(HirParam{pid, st.loc, "__cap_" + std::to_string(ci), meta.captures[ci].type});

        uint32_t fidx = meta.captures[ci].innerParamIndex;
        assignState.def.insert(fidx);
        assignState.maybe.insert(fidx);
        auto assign = std::make_unique<HirStmt>();
        assign->kind = HirStmt::Kind::Assign;
        assign->loc = st.loc;
        assign->assignOp = AssignOp::Assign;
        assign->lvalue.rootKind = HirLValue::RootKind::Local;
        assign->lvalue.rootId = selfLocalId;
        assign->lvalue.rootType = meta.typeId;
        HirLValueStep step;
        step.kind = fldStepKind;
        step.fieldIndex = fidx;
        step.resultType = meta.captures[ci].type;
        assign->lvalue.steps.push_back(std::move(step));
        auto pRef = std::make_unique<HirExpr>();
        pRef->kind = HirExpr::Kind::ParamRef;
        pRef->loc = st.loc;
        pRef->symbolId = pid;
        pRef->type = meta.captures[ci].type;
        assign->value = std::move(pRef);
        capStmts.push_back(std::move(assign));
    }
    bodyBlk->stmts.insert(bodyBlk->stmts.begin() + 1, std::make_move_iterator(capStmts.begin()), std::make_move_iterator(capStmts.end()));

    if (!assignState.diverges) {
        for (const auto& pname : meta.propOrder) {
            const auto& pm = meta.props[pname];
            if (pm.hasBackingField && !pm.isLateinit && assignState.def.count(pm.physicalFieldIndex) == 0) {
                diagError(file, pm.loc, "property '" + pm.name + "' must be initialized");
            }
        }
    }

    auto ret = std::make_unique<HirExpr>();
    ret->kind = HirExpr::Kind::Return;
    ret->loc = st.loc;
    ret->type = m_types.nothingType();
    auto selfRef = std::make_unique<HirExpr>();
    selfRef->kind = HirExpr::Kind::LocalRef;
    selfRef->type = meta.typeId;
    selfRef->symbolId = selfLocalId;
    ret->returnValue = std::move(selfRef);
    auto retSt = std::make_unique<HirStmt>();
    retSt->kind = HirStmt::Kind::Expr;
    retSt->expr = std::move(ret);
    bodyBlk->stmts.push_back(std::move(retSt));

    mod.functions[funcId].body = std::move(bodyBlk);
    patchCaptureDeclCounts(mod.functions[funcId].body.get(), m_state.allDeclCounts);
    patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
    mod.functions[funcId].localCount = m_state.nextLocalId;
    finishBodyProof(mod.functions[funcId]);

    m_state.enclosingThisStack.pop_back();
    popScope();
    m_currentFile = savedFile;
    if (isLocalOwner) {
        saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
        saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
        saved.activeLambdas = std::move(m_state.activeLambdas);
        saved.captureBarriers = std::move(m_state.captureBarriers);
        saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
        saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
        saved.lexicalPathStack = std::move(m_state.lexicalPathStack);
        saved.nextDeclScopeToken = m_state.nextDeclScopeToken;
        saved.allDeclCounts = std::move(m_state.allDeclCounts);
        saved.createdLocalTypes = std::move(m_state.createdLocalTypes);
    }
    m_state = std::move(saved);
}

void TypeChecker::checkTypeSecondaryCtor(StructMeta& meta, size_t secIdx, uint32_t funcId, HirModule& mod) {
    if (m_funcChecked[funcId]) {
        return;
    }
    m_funcChecked[funcId] = true;

    const auto& st = *meta.astDecl;
    const auto& sc = st.secondaryCtors[secIdx];
    const std::string& file = meta.sourceFile;
    const TypeInfo& sInfo = m_types.get(meta.typeId);
    bool isClass = (sInfo.kind == TypeKind::Class);
    HirLValueStep::Kind fldStepKind = isClass ? HirLValueStep::Kind::ClassField : HirLValueStep::Kind::Field;

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    bool isLocalOwner = false;
    for (const auto& lt : saved.activeLocalTypes) {
        if (lt.typeId == meta.typeId) {
            isLocalOwner = true;
            break;
        }
    }
    if (isLocalOwner) {
        size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
        m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
        m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
        m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
        m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
        m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
        m_state.activeLambdas = std::move(saved.activeLambdas);
        m_state.captureBarriers = std::move(saved.captureBarriers);
        m_state.enclosingThisStack = std::move(saved.enclosingThisStack);
        m_state.boxedVarDecls = std::move(saved.boxedVarDecls);
        m_state.lexicalPathStack = std::move(saved.lexicalPathStack);
        m_state.nextDeclScopeToken = saved.nextDeclScopeToken;
        m_state.declScopeToken = m_state.nextDeclScopeToken++;
        m_state.allDeclCounts = std::move(saved.allDeclCounts);
        m_state.createdLocalTypes = std::move(saved.createdLocalTypes);
    } else {
        collectBoxedVarDeclsForTypeBody(st, !sc.hasDelegateThis, sc.body.get(), &sc.params);
    }
    m_currentFile = file;
    pushScope();
    m_state.currentReturnType = meta.typeId;
    m_state.currentStructType = meta.typeId;
    m_state.inClass = isClass;
    m_state.inStructCtorOrInit = true;
    m_state.inStructMutating = !isClass;

    auto& sig = m_funcSigs[funcId];
    auto& hf = mod.functions[funcId];
    for (size_t pi = 0; pi < sc.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = sig.paramTypes[pi];
        lb.symType = (pi < sig.paramSymTypes.size()) ? sig.paramSymTypes[pi] : independentConcreteSym(lb.type);
        declareLocal(sc.params[pi].name, lb, sc.params[pi].loc);
    }

    std::vector<uint32_t> capParamLocalIds;
    sig.captureTailCount = meta.captures.size();
    for (size_t ci = 0; ci < meta.captures.size(); ++ci) {
        uint32_t pid = m_state.nextLocalId++;
        capParamLocalIds.push_back(pid);
        sig.paramNames.push_back("__cap_" + std::to_string(ci));
        sig.paramTypes.push_back(meta.captures[ci].type);
        sig.paramDefaults.push_back(nullptr);
        hf.params.push_back(HirParam{static_cast<uint32_t>(hf.params.size()), sc.loc, "__cap_" + std::to_string(ci), meta.captures[ci].type});
    }

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;
    m_state.enclosingThisStack.push_back(EnclosingThisCtx{meta.typeId, m_state.scopes.size() - 1, selfLocalId, false, isClass, !isClass, true});
    m_state.enclosingThisStack.back().symType = sig.ownerSymType;

    auto bodyBlk = std::make_unique<HirExpr>();
    bodyBlk->kind = HirExpr::Kind::Block;
    bodyBlk->loc = sc.loc;
    bodyBlk->type = m_types.unitType();

    auto selfDecl = std::make_unique<HirStmt>();
    selfDecl->kind = HirStmt::Kind::VarDecl;
    selfDecl->loc = sc.loc;
    selfDecl->varId = selfLocalId;
    selfDecl->isVal = false;
    selfDecl->varType = meta.typeId;
    selfDecl->varName = "__self";
    selfDecl->isCtorSelf = true;

    FieldAssignState assignState;
    if (sc.hasDelegateThis) {
        std::vector<uint32_t> cands;
        if (meta.primaryCtorFuncId != INVALID_LIR_ID) {
            cands.push_back(meta.primaryCtorFuncId);
        }
        for (uint32_t sid : meta.secondaryCtorFuncIds) {
            if (sid != funcId) {
                cands.push_back(sid);
            }
        }
        uint32_t matchedId = INVALID_LIR_ID;
        auto delViews = buildCallArgViews(sc.delegateArgs, nullptr, "");
        if (matchOverload(cands, delViews, matchedId, sc.loc, m_types.nameOf(meta.typeId)) == OverloadMatch::Selected) {
            const auto& dsig = m_funcSigs[matchedId];
            const SymTypeId selfSym = m_state.enclosingThisStack.back().symType;
            auto delCall = std::make_unique<HirExpr>();
            delCall->kind = HirExpr::Kind::Call;
            delCall->loc = sc.loc;
            delCall->type = meta.typeId;
            delCall->symbolId = matchedId;
            // 委托参数仅含用户参数；委托求值时 this 尚未构造，暂禁用 this 字段绑定；若有局部类型捕获，补充转发捕获参数
            m_state.inStructCtorOrInit = false;
            size_t userCount = dsig.paramTypes.size() - meta.captures.size();
            std::vector<TypeId> userPT(dsig.paramTypes.begin(), dsig.paramTypes.begin() + static_cast<ptrdiff_t>(userCount));
            std::vector<std::string> userPN(dsig.paramNames.begin(), dsig.paramNames.begin() + static_cast<ptrdiff_t>(userCount));
            std::vector<const AstExpr*> userPD(dsig.paramDefaults.begin(), dsig.paramDefaults.begin() + static_cast<ptrdiff_t>(userCount));
            delCall->callArgs = checkAndOrderCallArgs(delViews, userPT, userPN, userPD, 0u, nullptr, nullptr, callArgSymsOf(dsig, selfSym, userPT));
            for (size_t ci = 0; ci < meta.captures.size(); ++ci) {
                auto cRef = std::make_unique<HirExpr>();
                cRef->kind = HirExpr::Kind::ParamRef;
                cRef->loc = sc.loc;
                cRef->symbolId = capParamLocalIds[ci];
                cRef->type = meta.captures[ci].type;
                delCall->callArgs.push_back(HirCallArgInit{static_cast<uint32_t>(userCount + ci), std::move(cRef)});
            }
            selfDecl->value = std::move(delCall);
        }
        // 已委托主构造/其他次构造：对象初始化已完成，次构造体内不得再篡改 val 字段
        m_state.inStructCtorOrInit = false;
        m_state.enclosingThisStack.back().isCtorOrInit = false;
        bodyBlk->stmts.push_back(std::move(selfDecl));
    } else {
        if (isClass) {
            auto alloc = std::make_unique<HirExpr>();
            alloc->kind = HirExpr::Kind::ClassAlloc;
            alloc->loc = sc.loc;
            alloc->type = meta.typeId;
            selfDecl->value = std::move(alloc);
        }
        bodyBlk->stmts.push_back(std::move(selfDecl));
        if (st.hasPrimaryCtor) {
            diagError(file, sc.loc, "secondary constructor must delegate to primary constructor via ': this(...)'");
        } else {
            for (size_t ci = 0; ci < meta.captures.size(); ++ci) {
                uint32_t fidx = meta.captures[ci].innerParamIndex;
                assignState.def.insert(fidx);
                assignState.maybe.insert(fidx);
                auto assign = std::make_unique<HirStmt>();
                assign->kind = HirStmt::Kind::Assign;
                assign->loc = sc.loc;
                assign->assignOp = AssignOp::Assign;
                assign->lvalue.rootKind = HirLValue::RootKind::Local;
                assign->lvalue.rootId = selfLocalId;
                assign->lvalue.rootType = meta.typeId;
                HirLValueStep step;
                step.kind = fldStepKind;
                step.fieldIndex = fidx;
                step.resultType = meta.captures[ci].type;
                assign->lvalue.steps.push_back(std::move(step));
                auto pRef = std::make_unique<HirExpr>();
                pRef->kind = HirExpr::Kind::ParamRef;
                pRef->loc = sc.loc;
                pRef->symbolId = capParamLocalIds[ci];
                pRef->type = meta.captures[ci].type;
                assign->value = std::move(pRef);
                bodyBlk->stmts.push_back(std::move(assign));
            }
            for (const auto& item : st.initOrder) {
                if (item.kind == AstStructMemberItem::Kind::Field) {
                    const auto& bf = st.bodyFields[item.index];
                    auto it = meta.fieldIndexByName.find(bf.name);
                    if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                        continue;
                    }
                    uint32_t fidx = it->second;
                    assignState.def.insert(fidx);
                    assignState.maybe.insert(fidx);
                    TypeId fType = sInfo.fields[fidx].type;
                    auto initVal = checkExpr(*bf.initExpr, fType, false);
                    auto assign = std::make_unique<HirStmt>();
                    assign->kind = HirStmt::Kind::Assign;
                    assign->loc = bf.loc;
                    assign->assignOp = AssignOp::Assign;
                    assign->lvalue.rootKind = HirLValue::RootKind::Local;
                    assign->lvalue.rootId = selfLocalId;
                    assign->lvalue.rootType = meta.typeId;
                    HirLValueStep step;
                    step.kind = fldStepKind;
                    step.fieldIndex = fidx;
                    step.resultType = fType;
                    assign->lvalue.steps.push_back(std::move(step));
                    assign->value = std::move(initVal);
                    bodyBlk->stmts.push_back(std::move(assign));
                } else {
                    auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
                    analyzeHirFieldAssignments(*blkHir, selfLocalId, meta.typeId, file, assignState, false);
                    auto stExpr = std::make_unique<HirStmt>();
                    stExpr->kind = HirStmt::Kind::Expr;
                    stExpr->expr = std::move(blkHir);
                    bodyBlk->stmts.push_back(std::move(stExpr));
                }
            }
        }
    }

    if (sc.body) {
        auto userBody = checkBlock(*sc.body, m_types.unitType(), true);
        if (!sc.hasDelegateThis) {
            analyzeHirFieldAssignments(*userBody, selfLocalId, meta.typeId, file, assignState, false);
        }
        auto stExpr = std::make_unique<HirStmt>();
        stExpr->kind = HirStmt::Kind::Expr;
        stExpr->loc = sc.body->loc;
        stExpr->expr = std::move(userBody);
        bodyBlk->stmts.push_back(std::move(stExpr));
    }

    if (!sc.hasDelegateThis && !st.hasPrimaryCtor && !assignState.diverges) {
        for (const auto& pname : meta.propOrder) {
            const auto& pm = meta.props[pname];
            if (pm.hasBackingField && !pm.isLateinit && assignState.def.count(pm.physicalFieldIndex) == 0) {
                diagError(file, pm.loc, "property '" + pm.name + "' must be initialized");
            }
        }
    }

    auto ret = std::make_unique<HirExpr>();
    ret->kind = HirExpr::Kind::Return;
    ret->loc = sc.loc;
    ret->type = m_types.nothingType();
    auto selfRef = std::make_unique<HirExpr>();
    selfRef->kind = HirExpr::Kind::LocalRef;
    selfRef->type = meta.typeId;
    selfRef->symbolId = selfLocalId;
    ret->returnValue = std::move(selfRef);
    auto retSt = std::make_unique<HirStmt>();
    retSt->kind = HirStmt::Kind::Expr;
    retSt->expr = std::move(ret);
    bodyBlk->stmts.push_back(std::move(retSt));

    mod.functions[funcId].body = std::move(bodyBlk);
    patchCaptureDeclCounts(mod.functions[funcId].body.get(), m_state.allDeclCounts);
    patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
    mod.functions[funcId].localCount = m_state.nextLocalId;
    finishBodyProof(mod.functions[funcId]);

    m_state.enclosingThisStack.pop_back();
    popScope();
    m_currentFile = savedFile;
    if (isLocalOwner) {
        saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
        saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
        saved.activeLambdas = std::move(m_state.activeLambdas);
        saved.captureBarriers = std::move(m_state.captureBarriers);
        saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
        saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
        saved.lexicalPathStack = std::move(m_state.lexicalPathStack);
        saved.nextDeclScopeToken = m_state.nextDeclScopeToken;
        saved.allDeclCounts = std::move(m_state.allDeclCounts);
        saved.createdLocalTypes = std::move(m_state.createdLocalTypes);
    }
    m_state = std::move(saved);
}

void TypeChecker::checkSingletonInit(StructMeta& meta, HirModule& mod) {
    if (!meta.isSingleton || meta.singletonInitFuncId == INVALID_LIR_ID) {
        return;
    }
    uint32_t funcId = meta.singletonInitFuncId;
    if (m_funcChecked[funcId]) {
        return;
    }
    m_funcChecked[funcId] = true;

    const auto& st = *meta.astDecl;
    const std::string& file = meta.sourceFile;
    const TypeInfo& sInfo = m_types.get(meta.typeId);

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    m_state = FuncCheckState{};
    collectBoxedVarDeclsForTypeBody(st, true);
    m_currentFile = file;
    pushScope();
    m_state.currentReturnType = meta.typeId;
    m_state.currentStructType = meta.typeId;
    m_state.inClass = true;
    m_state.inStructCtorOrInit = true;
    m_state.inStructMutating = false;

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;
    m_state.enclosingThisStack.push_back(EnclosingThisCtx{meta.typeId, m_state.scopes.size() - 1, selfLocalId, false, true, false, true});

    auto bodyBlk = std::make_unique<HirExpr>();
    bodyBlk->kind = HirExpr::Kind::Block;
    bodyBlk->loc = st.loc;
    bodyBlk->type = m_types.unitType();

    auto selfDecl = std::make_unique<HirStmt>();
    selfDecl->kind = HirStmt::Kind::VarDecl;
    selfDecl->loc = st.loc;
    selfDecl->varId = selfLocalId;
    selfDecl->isVal = false;
    selfDecl->varType = meta.typeId;
    selfDecl->varName = "__self";
    selfDecl->isCtorSelf = true;
    auto alloc = std::make_unique<HirExpr>();
    alloc->kind = HirExpr::Kind::ClassAlloc;
    alloc->loc = st.loc;
    alloc->type = meta.typeId;
    selfDecl->value = std::move(alloc);
    bodyBlk->stmts.push_back(std::move(selfDecl));

    FieldAssignState assignState;
    if (!meta.classDelegates.empty()) {
        TypeId savedStructType = m_state.currentStructType;
        auto savedThisStack = m_state.enclosingThisStack;
        m_state.currentStructType = INVALID_TYPE_ID;
        m_state.enclosingThisStack.clear();
        for (const auto& cdi : meta.classDelegates) {
            assignState.def.insert(cdi.fieldIndex);
            assignState.maybe.insert(cdi.fieldIndex);
            auto delVal = checkExpr(*cdi.expr, cdi.ifaceType, false, cdi.ifaceSym);
            if (m_types.isValid(delVal->type) && !m_types.isSubtype(delVal->type, cdi.ifaceType) && delVal->type != m_types.nothingType()) {
                diagError(file, cdi.loc, "delegate expression type '" + m_types.nameOf(delVal->type) + "' does not implement interface '" + m_types.nameOf(cdi.ifaceType) + "'");
            } else {
                checkExprSymRelation(*delVal, cdi.ifaceSym, cdi.ifaceType);
            }
            delVal = coerceExprToType(std::move(delVal), cdi.ifaceType, cdi.loc, nullptr);
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = cdi.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::ClassField;
            step.fieldIndex = cdi.fieldIndex;
            step.resultType = cdi.ifaceType;
            assign->lvalue.steps.push_back(std::move(step));
            assign->value = std::move(delVal);
            bodyBlk->stmts.push_back(std::move(assign));
        }
        m_state.currentStructType = savedStructType;
        m_state.enclosingThisStack = std::move(savedThisStack);
    }
    for (const auto& item : st.initOrder) {
        if (item.kind == AstStructMemberItem::Kind::Field) {
            const auto& bf = st.bodyFields[item.index];
            auto pit = meta.props.find(bf.name);
            if (pit != meta.props.end() && pit->second.isDelegated && bf.delegateExpr != nullptr && pit->second.delegateFieldIndex != INVALID_LIR_ID) {
                uint32_t dfidx = pit->second.delegateFieldIndex;
                assignState.def.insert(dfidx);
                assignState.maybe.insert(dfidx);
                TypeId dType = pit->second.delegateType;
                auto delVal = checkExpr(*bf.delegateExpr, dType, false);
                delVal = coerceExprToType(std::move(delVal), dType, bf.delegateExpr->loc, nullptr);
                auto assign = std::make_unique<HirStmt>();
                assign->kind = HirStmt::Kind::Assign;
                assign->loc = bf.loc;
                assign->assignOp = AssignOp::Assign;
                assign->lvalue.rootKind = HirLValue::RootKind::Local;
                assign->lvalue.rootId = selfLocalId;
                assign->lvalue.rootType = meta.typeId;
                HirLValueStep step;
                step.kind = HirLValueStep::Kind::ClassField;
                step.fieldIndex = dfidx;
                step.resultType = dType;
                assign->lvalue.steps.push_back(std::move(step));
                assign->value = std::move(delVal);
                bodyBlk->stmts.push_back(std::move(assign));
                continue;
            }
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                continue;
            }
            uint32_t fidx = it->second;
            assignState.def.insert(fidx);
            assignState.maybe.insert(fidx);
            TypeId fType = sInfo.fields[fidx].type;
            const SymTypeId fieldSym = m_symTypeActive && pit != meta.props.end() ? pit->second.symType : INVALID_SYM_TYPE_ID;
            auto initVal = checkExpr(*bf.initExpr, fType, false, fieldSym);
            if (m_types.isValid(fType) && m_types.isValid(initVal->type) && !m_types.isSubtype(initVal->type, fType) && initVal->type != m_types.nothingType()) {
                diagError(file, bf.initExpr->loc, "type mismatch in field '" + bf.name + "': expected '" + m_types.nameOf(fType) + "', got '" + m_types.nameOf(initVal->type) + "'");
            } else if (m_types.isValid(fType)) {
                checkExprSymRelation(*initVal, fieldSym, fType);
            }
            initVal = coerceExprToType(std::move(initVal), fType, bf.initExpr->loc, nullptr);
            auto assign = std::make_unique<HirStmt>();
            assign->kind = HirStmt::Kind::Assign;
            assign->loc = bf.loc;
            assign->assignOp = AssignOp::Assign;
            assign->lvalue.rootKind = HirLValue::RootKind::Local;
            assign->lvalue.rootId = selfLocalId;
            assign->lvalue.rootType = meta.typeId;
            HirLValueStep step;
            step.kind = HirLValueStep::Kind::ClassField;
            step.fieldIndex = fidx;
            step.resultType = fType;
            assign->lvalue.steps.push_back(std::move(step));
            assign->value = std::move(initVal);
            bodyBlk->stmts.push_back(std::move(assign));
        } else {
            auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
            analyzeHirFieldAssignments(*blkHir, selfLocalId, meta.typeId, file, assignState, false);
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = st.initBlocks[item.index]->loc;
            stExpr->expr = std::move(blkHir);
            bodyBlk->stmts.push_back(std::move(stExpr));
        }
    }

    if (!assignState.diverges) {
        for (const auto& pname : meta.propOrder) {
            const auto& pm = meta.props[pname];
            if (pm.hasBackingField && !pm.isLateinit && assignState.def.count(pm.physicalFieldIndex) == 0) {
                diagError(file, pm.loc, "property '" + pm.name + "' must be initialized");
            }
        }
    }

    auto ret = std::make_unique<HirExpr>();
    ret->kind = HirExpr::Kind::Return;
    ret->loc = st.loc;
    ret->type = m_types.nothingType();
    auto selfRef = std::make_unique<HirExpr>();
    selfRef->kind = HirExpr::Kind::LocalRef;
    selfRef->type = meta.typeId;
    selfRef->symbolId = selfLocalId;
    ret->returnValue = std::move(selfRef);
    auto retSt = std::make_unique<HirStmt>();
    retSt->kind = HirStmt::Kind::Expr;
    retSt->expr = std::move(ret);
    bodyBlk->stmts.push_back(std::move(retSt));

    mod.functions[funcId].body = std::move(bodyBlk);
    patchCaptureDeclCounts(mod.functions[funcId].body.get(), m_state.allDeclCounts);
    patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
    mod.functions[funcId].localCount = m_state.nextLocalId;
    finishBodyProof(mod.functions[funcId]);

    m_state.enclosingThisStack.pop_back();
    popScope();
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

TypeId TypeChecker::checkLocalOrAnonType(const AstTypeDecl& decl, bool isAnonymous, TypeId expectedType) {
    (void)expectedType;
    ScopedLexicalTag ltypeTag(m_state, "ltype");
    size_t prevTypeCount = m_typeOrder.size();
    size_t prevIfaceCount = m_ifaceOrder.size();
    reserveAllTypes(decl, m_currentFile, INVALID_TYPE_ID, true);
    if (m_typeOrder.size() == prevTypeCount && m_ifaceOrder.size() == prevIfaceCount) {
        return INVALID_TYPE_ID;
    }

    resolveSupertypesAndCheckInterfaces(*m_hirMod);

    if (m_typeOrder.size() == prevTypeCount) {
        // 局部 interface，无需构造器与字段布局
        return m_ifaceOrder.back();
    }

    TypeId tid = m_typeOrder[prevTypeCount];
    m_state.createdLocalTypes.push_back(tid);
    for (const auto& scope : m_state.localFuncScopes)
        for (const auto& [name, ids] : scope) {
            auto& visible = m_hirMod->localTypeFunctions[tid];
            visible.insert(visible.end(), ids.begin(), ids.end());
        }
    m_structs[tid].enclosingSymScope = currentSymDeclScope();

    // 先推入捕获屏障再注册与推断成员（确保无类型注解的属性初值也能捕获外层 val/参数）
    size_t barrierDepth = m_state.scopes.size();
    m_state.activeLocalTypes.push_back(ActiveLocalTypeCtx{tid, barrierDepth, {}});
    m_state.captureBarriers.push_back(CaptureBarrier{CaptureBarrierKind::LocalType, barrierDepth, m_state.activeLocalTypes.size() - 1});

    registerTypeMembers(tid, *m_hirMod);
    resolveOneTypeDelegatedProperties(tid, true, *m_hirMod);
    if (m_types.get(tid).kind == TypeKind::Struct || m_types.get(tid).kind == TypeKind::Enum) {
        std::vector<TypeId> cycleStack;
        if (checkNoValueCycles(decl.loc.line ? tid : tid, decl.loc, cycleStack)) {
            TypeKind lk = m_types.get(tid).kind;
            if (lk == TypeKind::Struct) {
                m_types.finalizeStructLayout(tid, m_types.get(tid).fields);
            } else {
                m_types.finalizeEnumLayout(tid, m_types.get(tid).enumVariants);
            }
        }
        m_types.refreshCompositeLayouts();
    }

    auto& meta = m_structs[tid];
    validateTypeInterfaceOverrides(meta, *m_hirMod);
    checkPropertyAccessors(meta, *m_hirMod);
    for (const auto& [mname, list] : meta.methodOverloads) {
        (void)mname;
        for (uint32_t mid : list) {
            if (!m_funcChecked[mid] && m_funcSigs[mid].astDecl != nullptr) {
                checkFunction(mid, *m_hirMod);
            }
        }
    }
    checkTypePrimaryCtor(meta, *m_hirMod);
    for (size_t si = 0; si < meta.secondaryCtorFuncIds.size(); ++si) {
        checkTypeSecondaryCtor(meta, si, meta.secondaryCtorFuncIds[si], *m_hirMod);
    }

    m_state.captureBarriers.pop_back();
    m_state.activeLocalTypes.pop_back();

    synthesizeTypeSpecialMembers(meta, *m_hirMod);
    if (!meta.captures.empty()) {
        m_hirMod->localTypeCaptures[tid] = meta.captures;
    }
    if (isAnonymous && !meta.isNoParentAnonymous) {
        // 对象表达式本身类型保留到 callSite；这里返回实际匿名类 TypeId，由调用点决定对外类型
    }
    return tid;
}

TypeChecker::DeclarationScope::DeclarationScope(TypeChecker& checker, bool inheritOuter, bool instance, bool resetImports)
    : m_checker(checker), m_symActive(checker.m_symTypeActive), m_instantiation(checker.m_inGenericInstantiation), m_suppress(checker.m_suppressImportRecording) {
    if (inheritOuter) {
        m_types = checker.m_typeParamStack;
        m_symTypes = checker.m_symTypeParamStack;
        checker.m_inGenericInstantiation |= instance;
    } else {
        m_types = std::move(checker.m_typeParamStack);
        checker.m_typeParamStack.clear();
        m_symTypes = std::move(checker.m_symTypeParamStack);
        checker.m_symTypeParamStack.clear();
        checker.m_symTypeActive = false;
        checker.m_inGenericInstantiation = instance;
    }
    if (resetImports)
        checker.m_suppressImportRecording = false;
}
TypeChecker::DeclarationScope::~DeclarationScope() {
    m_checker.m_typeParamStack = std::move(m_types);
    m_checker.m_symTypeParamStack = std::move(m_symTypes);
    m_checker.m_symTypeActive = m_symActive;
    m_checker.m_inGenericInstantiation = m_instantiation;
    m_checker.m_suppressImportRecording = m_suppress;
}

void TypeChecker::checkFunction(uint32_t funcId, HirModule& mod) {
    if (funcId >= m_funcChecked.size() || m_funcChecked[funcId]) {
        return;
    }
    if (m_funcSigs[funcId].astDecl == nullptr || m_funcSigs[funcId].checking) {
        return;
    }
    if (m_funcSigs[funcId].isDep && !m_funcSigs[funcId].isInline) {
        m_funcChecked[funcId] = true;
        return;
    }
    m_funcSigs[funcId].checking = true;
    const auto diagStart = m_diag.items().size();
    auto finishCheck = [&] {
        m_funcSigs[funcId].checking = false;
        m_funcChecked[funcId] = true;
        if (m_diag.hasErrors() && m_diag.items().size() > diagStart)
            ++m_checkedFunctionErrors;
    };

    const AstFuncDecl& astFunc = *m_funcSigs[funcId].astDecl;
    struct TemplateScope {
        bool& collect;
        bool& dependent;
        bool& collectDemands;
        bool savedCollect, savedDependent, savedCollectDemands;
        ~TemplateScope() {
            collect = savedCollect;
            dependent = savedDependent;
            collectDemands = savedCollectDemands;
        }
    } scope{m_collectTemplate, m_dependent, m_collectDemandBindings, m_collectTemplate, m_dependent, m_collectDemandBindings};
    m_collectTemplate = m_inspecting == &astFunc || (m_inspectingOwner != INVALID_TYPE_ID && m_funcSigs[funcId].ownerStructType == m_inspectingOwner && astFunc.typeParams.empty());
    m_collectDemandBindings = m_analyzingDemands && (m_demandInspecting == &astFunc || (m_demandInspectingOwner != INVALID_TYPE_ID && m_funcSigs[funcId].ownerStructType == m_demandInspectingOwner && astFunc.typeParams.empty()));
    m_dependent = false;
    const std::string file = m_funcSigs[funcId].sourceFile.empty() ? m_sourceFile : m_funcSigs[funcId].sourceFile;
    const bool isMemberExt = m_funcSigs[funcId].isMemberExtension;
    const bool isTopExt = m_funcSigs[funcId].isExtension && !isMemberExt;
    const bool isMethod = (m_funcSigs[funcId].isStructMethod || m_funcSigs[funcId].isClassMethod) && !isMemberExt;
    const TypeId ownerStructType = m_funcSigs[funcId].ownerStructType;
    const TypeId extRecvType = m_funcSigs[funcId].receiverType;
    const bool isClassMethod = m_funcSigs[funcId].isClassMethod;
    const bool isMutating = m_funcSigs[funcId].isMutating;
    const bool isNative = m_funcSigs[funcId].isNative;
    const bool isExternal = m_funcSigs[funcId].isExternal;
    const bool isBuiltin = m_funcSigs[funcId].isBuiltin;
    const bool initialRetKnown = m_funcSigs[funcId].returnTypeKnown;
    const TypeId initialRetType = m_funcSigs[funcId].returnType;
    const std::vector<TypeId> initialParamTypes = m_funcSigs[funcId].paramTypes;

    FuncCheckState saved = std::move(m_state);
    std::string savedFile = m_currentFile;
    bool isLocalOwner = false;
    if (m_types.isValid(ownerStructType)) {
        for (const auto& lt : saved.activeLocalTypes) {
            if (lt.typeId == ownerStructType) {
                isLocalOwner = true;
                break;
            }
        }
    }
    // 若该函数归属已实例化泛型类型或本身是泛型函数实例，则在此补压其类型实参绑定，
    // 防止从 main 等外部上下文按需触发 checkFunction（如 for 下标降级或返回推断）时栈空找不到 T。
    std::unordered_map<std::string, TypeId> mergedBindings;
    if (auto oit = m_structs.find(ownerStructType); m_types.isValid(ownerStructType) && oit != m_structs.end())
        mergedBindings = oit->second.typeParamBindings;
    else if (m_interfaces.contains(ownerStructType))
        mergedBindings = interfaceTypeScope(ownerStructType).bindings;
    for (const auto& [name, type] : m_funcSigs[funcId].typeParamBindings)
        mergedBindings[name] = type;
    DeclarationScope declaration(*this, isLocalOwner, !mergedBindings.empty(), !isLocalOwner);
    if (!mergedBindings.empty())
        m_typeParamStack.push_back(GenericTypeArgScope{std::move(mergedBindings)});
    if (m_types.isValid(ownerStructType)) {
        TypeId oc = m_types.canonicalOf(ownerStructType);
        if (auto oit = m_structs.find(oc); oit != m_structs.end() && oit->second.astDecl != nullptr && !oit->second.astDecl->typeParams.empty()) {
            m_symTypeParamStack.push_back(makeTypeSymParamScope(*oit->second.astDecl, oit->second.sourceFile, true, oc));
            m_symTypeActive = true;
        } else if (auto iit = m_interfaces.find(oc); iit != m_interfaces.end() && iit->second.astDecl != nullptr && !iit->second.astDecl->typeParams.empty()) {
            m_symTypeParamStack.push_back(makeTypeSymParamScope(*iit->second.astDecl, iit->second.sourceFile, true, oc));
            m_symTypeActive = true;
        }
    }
    if (!astFunc.typeParams.empty()) {
        m_symTypeParamStack.push_back(makeFuncSymParamScope(astFunc, file, &mod.functions[funcId]));
        m_symTypeActive = true;
    }
    if (m_symTypeActive && m_funcSigs[funcId].paramSymTypes.empty() && !m_funcSigs[funcId].paramTypes.empty()) {
        // 补齐按需注册函数在正式检查前的参数与返回 SymType
        auto& fsig = m_funcSigs[funcId];
        SymTypeId ownSym = INVALID_SYM_TYPE_ID;
        if (m_types.isValid(ownerStructType)) {
            TypeId oc = m_types.canonicalOf(ownerStructType);
            if (auto oit = m_structs.find(oc); oit != m_structs.end() && oit->second.astDecl != nullptr) {
                ownSym = makeOwnerSelfSymType(oc, *oit->second.astDecl);
            } else if (auto iit = m_interfaces.find(oc); iit != m_interfaces.end() && iit->second.astDecl != nullptr) {
                ownSym = makeOwnerSelfSymType(oc, *iit->second.astDecl);
            }
            fsig.ownerSymType = ownSym;
        }
        if (isMemberExt) {
            fsig.paramSymTypes.push_back(ownSym);
            fsig.paramSymTypes.push_back(astFunc.hasReceiver ? resolveSymTypeName(astFunc.receiverType, file) : concreteSym(extRecvType));
        } else if (isTopExt) {
            fsig.paramSymTypes.push_back(astFunc.hasReceiver ? resolveSymTypeName(astFunc.receiverType, file) : concreteSym(extRecvType));
        } else if (isMethod) {
            fsig.paramSymTypes.push_back(ownSym);
        }
        for (size_t pi = 0; pi < astFunc.params.size(); ++pi) {
            SymTypeId ps = resolveSymTypeName(astFunc.params[pi].type, file);
            if (astFunc.params[pi].isVararg && m_symTypes.isValid(ps)) {
                ps = m_symTypes.internGeneric("std.List", {ps});
            }
            fsig.paramSymTypes.push_back(ps);
        }
        if (astFunc.hasReturnType) {
            fsig.returnSymType = resolveSymTypeName(astFunc.returnType, file);
        } else if (!astFunc.isExprBody) {
            fsig.returnSymType = concreteSym(m_types.unitType());
        } else if (fsig.returnTypeKnown) {
            fsig.returnSymType = independentConcreteSym(fsig.returnType);
        }
        fillFuncLogicalKeysFromSym(mod.functions[funcId], fsig.paramSymTypes, fsig.returnSymType, false);
    }
    m_state = FuncCheckState{};
    m_state.inSuspend = m_funcSigs[funcId].isSuspend;
    m_state.inPublicInline = (m_funcSigs[funcId].isInline && m_funcSigs[funcId].visibility == AstVisibility::Public);
    const bool isFromCurrentMod = m_funcSigs[funcId].ownerModule.empty() || m_funcSigs[funcId].ownerModule == m_moduleName;
    if (!m_funcSigs[funcId].isDep && isFromCurrentMod && (m_state.inPublicInline || m_funcSigs[funcId].isPublishedApi)) {
        m_state.forbidPrivateDeps = true;
        m_state.privateDepContext = m_state.inPublicInline ? "public inline function" : "@PublishedApi declaration";
    }
    m_state.paramInterfaceBounds = m_funcSigs[funcId].paramInterfaceBounds;
    if (!isLocalOwner) {
        m_state.currentFuncAstDecl = &astFunc;
        for (size_t k = 0; k < astFunc.typeParams.size(); ++k) {
            m_state.currentFuncTypeParams[astFunc.typeParams[k].name] = static_cast<uint32_t>(k);
        }
    }
    if (isLocalOwner) {
        size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
        m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
        m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
        m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
        m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
        m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
        m_state.activeLambdas = std::move(saved.activeLambdas);
        m_state.captureBarriers = std::move(saved.captureBarriers);
        m_state.enclosingThisStack = std::move(saved.enclosingThisStack);
        m_state.boxedVarDecls = std::move(saved.boxedVarDecls);
        m_state.lexicalPathStack = std::move(saved.lexicalPathStack);
        m_state.nextDeclScopeToken = saved.nextDeclScopeToken;
        m_state.declScopeToken = m_state.nextDeclScopeToken++;
        m_state.allDeclCounts = std::move(saved.allDeclCounts);
        m_state.createdLocalTypes = std::move(saved.createdLocalTypes);
    } else if (!isNative && !isExternal && !isBuiltin) {
        collectBoxedVarDeclsForFunc(astFunc);
    }
    m_currentFile = file;
    pushScope();

    size_t pushedThisCount = 0;
    size_t paramStart = 0;
    if (isMemberExt) {
        m_state.currentStructType = ownerStructType;
        m_state.inClass = isClassMethod;
        m_state.inStructMutating = false;
        uint32_t dispatchId = m_state.nextLocalId++;
        SymTypeId ownerSym = m_funcSigs[funcId].ownerSymType;
        SymTypeId recvSym = (m_funcSigs[funcId].paramSymTypes.size() > 1u) ? m_funcSigs[funcId].paramSymTypes[1] : independentConcreteSym(extRecvType);
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{ownerStructType, m_state.scopes.size() - 1, dispatchId, true, isClassMethod, false, false, m_types.nameOf(ownerStructType), "", false, collectDslMarkersForType(ownerStructType),
                                                              ownerSym, currentLexicalPath(), ""});
        LocalBinding extLb;
        extLb.id = m_state.nextLocalId++;
        extLb.isParam = true;
        extLb.isVal = true;
        extLb.type = extRecvType;
        extLb.symType = recvSym;
        declareLocal("this", extLb, astFunc.loc);
        bool extIsClass = m_types.isValid(extRecvType) && !m_types.isNullable(extRecvType) && m_types.get(extRecvType).kind == TypeKind::Class;
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{extRecvType, m_state.scopes.size() - 1, extLb.id, true, extIsClass, false, false, m_types.nameOf(extRecvType), astFunc.name, false, collectDslMarkersForType(extRecvType),
                                                              recvSym, currentLexicalPath(), extLb.declCountKey});
        pushedThisCount = 2;
        paramStart = 2;
    } else if (isTopExt) {
        m_state.inStructMutating = isMutating;
        SymTypeId recvSym = !m_funcSigs[funcId].paramSymTypes.empty() ? m_funcSigs[funcId].paramSymTypes[0] : independentConcreteSym(extRecvType);
        LocalBinding extLb;
        extLb.id = m_state.nextLocalId++;
        extLb.isParam = true;
        extLb.isVal = !isMutating;
        extLb.type = extRecvType;
        extLb.symType = recvSym;
        declareLocal("this", extLb, astFunc.loc);
        bool extIsClass = m_types.isValid(extRecvType) && !m_types.isNullable(extRecvType) && m_types.get(extRecvType).kind == TypeKind::Class;
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{extRecvType, m_state.scopes.size() - 1, extLb.id, true, extIsClass, isMutating, false, m_types.nameOf(extRecvType), astFunc.name, false, collectDslMarkersForType(extRecvType),
                                                              recvSym, currentLexicalPath(), extLb.declCountKey});
        pushedThisCount = 1;
        paramStart = 1;
    } else if (isMethod) {
        m_state.currentStructType = ownerStructType;
        m_state.inClass = isClassMethod;
        m_state.inStructMutating = isMutating;
        SymTypeId ownerSym = m_funcSigs[funcId].ownerSymType;
        LocalBinding thisLb;
        thisLb.id = m_state.nextLocalId++;
        thisLb.isParam = true;
        thisLb.isVal = !isMutating;
        thisLb.type = ownerStructType;
        thisLb.symType = ownerSym;
        declareLocal("this", thisLb, astFunc.loc);
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{ownerStructType, m_state.scopes.size() - 1, thisLb.id, true, isClassMethod, isMutating, false, m_types.nameOf(ownerStructType), "", false,
                                                              collectDslMarkersForType(ownerStructType), ownerSym, currentLexicalPath(), thisLb.declCountKey});
        pushedThisCount = 1;
        paramStart = 1;
    }

    const bool funcIsInline = m_funcSigs[funcId].isInline;
    for (size_t pi = 0; pi < astFunc.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = initialParamTypes[paramStart + pi];
        lb.symType = (paramStart + pi < m_funcSigs[funcId].paramSymTypes.size()) ? m_funcSigs[funcId].paramSymTypes[paramStart + pi] : independentConcreteSym(lb.type);
        if (funcIsInline && !astFunc.params[pi].isNoinline && m_types.isValid(lb.type) && m_types.get(m_types.unwrapNullable(lb.type)).kind == TypeKind::Function) {
            lb.isInlinedFuncParam = true;
            lb.isCrossinlineFuncParam = astFunc.params[pi].isCrossinline;
        }
        declareLocal(astFunc.params[pi].name, lb, astFunc.params[pi].loc);
    }

    m_state.currentReturnType = initialRetKnown ? initialRetType : m_types.invalidType();
    m_state.currentReturnSym = m_symTypeActive && initialRetKnown ? m_funcSigs[funcId].returnSymType : INVALID_SYM_TYPE_ID;

    if (isNative || isExternal || isBuiltin) {
        mod.functions[funcId].localCount = m_state.nextLocalId;
        for (size_t pc = 0; pc < pushedThisCount; ++pc) {
            m_state.enclosingThisStack.pop_back();
        }
        popScope();
        m_currentFile = savedFile;
        if (isLocalOwner) {
            saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
            saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
            saved.activeLambdas = std::move(m_state.activeLambdas);
            saved.captureBarriers = std::move(m_state.captureBarriers);
            saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
            saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
        }
        m_state = std::move(saved);
        finishCheck();
        return;
    }

    if (initialRetKnown && m_logical && m_logical->replacedBodies.contains(&astFunc)) {
        // 整体替换已通过构建检查，等实例和隐藏参数槽就绪后直接物化新体。
        mod.functions[funcId].returnType = initialRetType;
    } else if (astFunc.isExprBody) {
        TypeId expected = initialRetKnown ? initialRetType : m_types.invalidType();
        auto bodyHir = m_logical ? checkLogicalBody(astFunc, expected) : checkExpr(*astFunc.body, expected, false, m_state.currentReturnSym);
        if (!m_funcSigs[funcId].returnTypeKnown) {
            TypeId inferredRet = m_types.invalidType();
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                inferredRet = bodyHir->type;
            } else if (bodyHir->type == m_types.nothingType()) {
                diagError(file, astFunc.loc, "cannot infer return type of expression-body function from 'Nothing'");
            }
            m_funcSigs[funcId].returnType = inferredRet;
            m_funcSigs[funcId].returnSymType = m_symTypes.isValid(bodyHir->symType) ? bodyHir->symType : (m_symTypeActive ? m_symTypes.unknown() : concreteSym(inferredRet));
            m_funcSigs[funcId].returnTypeKnown = true;
            if (m_symTypeActive) {
                fillFuncLogicalKeysFromSym(mod.functions[funcId], m_funcSigs[funcId].paramSymTypes, m_funcSigs[funcId].returnSymType, false);
            }
            isTypeVisibleAndDegradeAnon(m_funcSigs[funcId].returnType, astFunc.visibility, astFunc.loc, file);
            TypeId finalRet = m_funcSigs[funcId].returnType;
            if (m_funcSigs[funcId].pendingOverrideReturn != INVALID_TYPE_ID)
                checkOverrideReturn(m_funcSigs[funcId].ownerStructType, file, astFunc, m_funcSigs[funcId].pendingOverrideReturn, finalRet);
            if (!astFunc.isPrelude && astFunc.visibility == AstVisibility::Public && !astFunc.hasReturnType && m_types.isValid(finalRet) && finalRet != m_types.unitType()) {
                diagError(file, astFunc.loc, "'public' expression-body function must declare explicit return type (unless 'Unit')");
            }
            if (astFunc.name == "main" && !isMethod && finalRet != m_types.unitType() && finalRet != m_types.intType() && m_types.isValid(finalRet)) {
                diagError(file, astFunc.loc, "'main' must return 'Unit' or 'Int'");
            }
        } else if (m_types.isValid(bodyHir->type) && m_types.isValid(m_funcSigs[funcId].returnType) && m_funcSigs[funcId].returnType != m_types.unitType()) {
            TypeId curRet = m_funcSigs[funcId].returnType;
            if (!m_types.isSubtype(bodyHir->type, curRet) && bodyHir->type != m_types.nothingType()) {
                diagError(file, astFunc.body->loc, "return type mismatch: expected '" + m_types.nameOf(curRet) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
            } else {
                checkExprSymRelation(*bodyHir, m_funcSigs[funcId].returnSymType, curRet);
            }
            bodyHir = coerceExprToType(std::move(bodyHir), curRet, astFunc.body->loc, nullptr);
        }
        mod.functions[funcId].returnType = m_funcSigs[funcId].returnType;
        mod.functions[funcId].body = std::move(bodyHir);
    } else if (astFunc.body) {
        auto bodyHir = checkBlock(*astFunc.body, m_types.unitType(), true);
        TypeId curRet = m_funcSigs[funcId].returnType;
        if (m_types.isValid(curRet) && curRet != m_types.unitType() && curRet != m_types.nothingType()) {
            if (!exprAlwaysDiverges(*bodyHir)) {
                diagError(file, astFunc.loc, "not all code paths return a value in function '" + astFunc.name + "'");
            }
        }
        mod.functions[funcId].returnType = curRet;
        mod.functions[funcId].body = std::move(bodyHir);
    }

    // 下标、解构和元素协议等隐式调用也会嵌入下游，只检查实际使用的静态目标
    if (m_state.inPublicInline && isFromCurrentMod && !m_diag.hasErrors() && mod.functions[funcId].body) {
        auto checkTarget = [&](uint32_t id, const SourceLoc& loc) {
            if (id >= m_funcSigs.size() || !m_funcSigs[id].astDecl)
                return;
            const auto& target = m_funcSigs[id];
            checkPublicInlineAccess(target.visibility, target.isPublishedApi, target.name, loc);
            checkPrivateDepLeak(target.ownerModule, target.name, loc, m_currentFile);
        };
        walkHir(*mod.functions[funcId].body, [&]<class N>(const N& node) {
            if constexpr (std::is_same_v<N, HirExpr>) {
                using E = HirExpr::Kind;
                if ((node.kind == E::Call || node.kind == E::MethodCall) && node.symbolId < m_funcSigs.size() && m_funcSigs[node.symbolId].isOperator)
                    checkTarget(node.symbolId, node.loc);
                else
                    checkTarget(mod.protocolTarget(node, m_types), node.loc);
            } else if constexpr (std::is_base_of_v<HirImplicitCaller, N>) {
                visitImplicitCalls(node, mod, m_types, [&](const HirImplicitSite& call) {
                    if (!call.ifaceHash)
                        checkTarget(call.funcId, call.loc);
                });
            }
            return true;
        });
    }
    mod.functions[funcId].localCount = m_state.nextLocalId;
    finishBodyProof(mod.functions[funcId]);
    if (m_symTypeActive) {
        fillFuncLogicalKeysFromSym(mod.functions[funcId], m_funcSigs[funcId].paramSymTypes, m_funcSigs[funcId].returnSymType, false);
    }
    patchCaptureDeclCounts(mod.functions[funcId].body.get(), m_state.allDeclCounts);
    patchLocalTypeCaptureDeclCounts(m_state.createdLocalTypes, m_state.allDeclCounts);
    for (size_t pc = 0; pc < pushedThisCount; ++pc) {
        m_state.enclosingThisStack.pop_back();
    }
    popScope();
    m_currentFile = savedFile;
    if (isLocalOwner) {
        saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
        saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
        saved.activeLambdas = std::move(m_state.activeLambdas);
        saved.captureBarriers = std::move(m_state.captureBarriers);
        saved.enclosingThisStack = std::move(m_state.enclosingThisStack);
        saved.boxedVarDecls = std::move(m_state.boxedVarDecls);
        saved.lexicalPathStack = std::move(m_state.lexicalPathStack);
        saved.nextDeclScopeToken = m_state.nextDeclScopeToken;
        saved.allDeclCounts = std::move(m_state.allDeclCounts);
        saved.createdLocalTypes = std::move(m_state.createdLocalTypes);
    }
    m_state = std::move(saved);
    finishCheck();
}

HirModule TypeChecker::check(const AstModule& userAst) {
    std::vector<ModuleFileInput> files;
    files.push_back(ModuleFileInput{m_moduleName, m_sourceFile, false, true, &userAst});
    return checkFiles(files);
}

void TypeChecker::checkDeclarations(const std::vector<ModuleFileInput>& files, HirModule& mod) {
    m_contractInputs = files;
    m_symTypeAliasCache.clear();
    m_typeCaptureDeclCounts.clear();
    m_semantics.reset();
    m_importFunctions.clear();
    m_importGenericFunctions.clear();
    m_importTypes.clear();
    m_importDefaults.clear();
    m_defaultUses.clear();
    m_globalFacts.clear();
    m_facts.clear();
    m_usedDefaults.clear();
    m_typeFacts.clear();
    m_bodyHashes.clear();
    m_typeBodyHashes.clear();
    mod.moduleName = m_moduleName;
    mod.sourceFile = m_sourceFile;
    m_hirMod = &mod;
    m_isRootNamespace = true;

    m_fileScopes.clear();
    m_filePathToId.clear();
    m_depIsApi.clear();
    m_depModuleOrder.clear();
    m_typesByShortName.clear();
    m_globalKeysByShortName.clear();
    m_recordedBodyContracts.clear();
    m_recordedConstDeps.clear();
    m_pendingSharedGenericCalls.clear();
    m_recordedImportedTypes.clear();
    if (!m_probingShared) {
        m_symExprCheckBindings.clear();
        m_symWhenCondBindings.clear();
        m_symCallArgBindings.clear();
        m_declParamNeedsWitness.clear();
        m_declParamForceSpecialize.clear();
        m_typeDeclParamNeedsRuntime.clear();
    }

    m_allGlobals.clear();
    m_allTypes.clear();
    m_allFuncs.clear();
    m_allTypeAliases.clear();
    m_globalFiles.clear();
    m_typeFiles.clear();
    m_funcFiles.clear();
    m_typeAliasFiles.clear();
    m_typeAliases.clear();
    m_annotationClasses.clear();
    m_extFuncs.clear();
    m_extProps.clear();
    m_typeByName.clear();
    m_typePaths.clear();
    m_structs.clear();
    m_interfaces.clear();
    m_typeOrder.clear();
    m_ifaceOrder.clear();
    m_ownedAnonDecls.clear();
    m_localFuncs.clear();
    m_varBoxClasses.clear();
    m_samWrappers.clear();
    m_dispatchBridges.clear();
    m_nextLambdaId = 1;
    m_nextBoxClassId = 1;
    m_nextSamClassId = 1;
    m_nextLocalTypeUniqueId = 1;
    m_nextLoopId = 1;

    // 1. 注册全部文件作用域（解析 namespace / import 并校验 namespace 首段）
    std::unordered_set<std::string> seenDeps;
    for (const auto& f : files) {
        if (f.ast == nullptr) {
            continue;
        }
        FileScope fs;
        fs.fileId = static_cast<uint32_t>(m_fileScopes.size());
        fs.moduleName = f.moduleName.empty() ? m_moduleName : f.moduleName;
        fs.filePath = f.filePath;
        fs.isDep = f.isDep;
        fs.isApiDep = f.isApiDep;
        fs.namespaceName = fs.moduleName;
        if (f.ast->hasNamespace) {
            size_t dotPos = f.ast->namespaceName.find('.');
            std::string firstSeg = (dotPos == std::string::npos) ? f.ast->namespaceName : f.ast->namespaceName.substr(0, dotPos);
            if (!f.isDep && firstSeg != m_moduleName) {
                diagError(f.filePath, f.ast->namespaceLoc, "namespace '" + f.ast->namespaceName + "' must start with module name '" + m_moduleName + "'");
            }
            fs.namespaceName = f.ast->namespaceName;
            if (!f.isDep && f.ast->namespaceName != m_moduleName) {
                m_isRootNamespace = false;
            }
        }
        for (const auto& imp : f.ast->imports) {
            if (imp.isWildcard) {
                fs.wildcardImports.push_back(imp.path);
            } else {
                auto lastDot = imp.path.rfind('.');
                if (lastDot == std::string::npos) {
                    if (!f.isDep) {
                        diagError(f.filePath, imp.loc, "import path '" + imp.path + "' must include namespace and symbol name");
                    }
                    continue;
                }
                std::string ns = imp.path.substr(0, lastDot);
                std::string sym = imp.path.substr(lastDot + 1);
                std::string alias = imp.alias.empty() ? sym : imp.alias;
                fs.exactImports[alias] = {ns, sym};
            }
        }
        if (f.isDep) {
            if (seenDeps.insert(fs.moduleName).second) {
                m_depModuleOrder.push_back(fs.moduleName);
                m_depIsApi[fs.moduleName] = f.isApiDep;
            } else if (f.isApiDep) {
                m_depIsApi[fs.moduleName] = true;
            }
        }
        m_filePathToId[fs.filePath] = fs.fileId;
        m_fileScopes.push_back(std::move(fs));
    }

    // 2. 收集所有文件的顶层声明（本模块顶层变量严格按归一化文件路径字典序 + 文件内声明顺序排列，以保证阶段 ②/③ 装载初始化次序确定）
    auto normalizeFilePath = [](std::string p) {
        std::replace(p.begin(), p.end(), '\\', '/');
        return p;
    };
    std::vector<size_t> globalFileOrder(files.size());
    for (size_t fi = 0; fi < files.size(); ++fi) {
        globalFileOrder[fi] = fi;
    }
    std::stable_sort(globalFileOrder.begin(), globalFileOrder.end(), [&](size_t a, size_t b) {
        if (files[a].isDep != files[b].isDep) {
            return files[a].isDep > files[b].isDep;
        }
        if (!files[a].isDep) {
            return normalizeFilePath(files[a].filePath) < normalizeFilePath(files[b].filePath);
        }
        return false;
    });
    for (size_t fi : globalFileOrder) {
        const auto& f = files[fi];
        if (f.ast == nullptr) {
            continue;
        }
        for (const auto& g : f.ast->globals) {
            m_allGlobals.push_back(&g);
            m_globalFiles.push_back(f.filePath);
        }
    }
    for (const auto& f : files) {
        if (f.ast == nullptr) {
            continue;
        }
        const AstModule& ast = *f.ast;
        for (const auto& s : ast.structs) {
            m_allTypes.push_back(&s);
            m_typeFiles.push_back(f.filePath);
        }
        for (const auto& fn : ast.functions) {
            if (f.isDep && fn.name == "main" && !fn.hasReceiver) {
                continue;
            }
            m_allFuncs.push_back(&fn);
            m_funcFiles.push_back(f.filePath);
        }
        for (const auto& ta : ast.typeAliases) {
            m_allTypeAliases.push_back(&ta);
            m_typeAliasFiles.push_back(f.filePath);
        }
    }

    for (size_t i = 0; i < m_allTypeAliases.size(); ++i) {
        const auto* ta = m_allTypeAliases[i];
        const FileScope* tafs = fileScopeByPath(m_typeAliasFiles[i]);
        std::string taOwnerMod = (tafs != nullptr) ? tafs->moduleName : m_moduleName;
        std::string taOwnerNs = (tafs != nullptr) ? tafs->namespaceName : m_moduleName;
        uint32_t taOwnerFid = (tafs != nullptr) ? tafs->fileId : 0u;
        bool taIsDep = (tafs != nullptr && tafs->isDep);
        bool dup = false;
        auto tait = m_typeAliases.find(ta->name);
        if (tait != m_typeAliases.end()) {
            for (const auto& prev : tait->second) {
                if (prev.ownerNamespace == taOwnerNs && !(prev.decl->visibility == AstVisibility::Private && ta->visibility == AstVisibility::Private && prev.ownerFileId != taOwnerFid)) {
                    dup = true;
                    break;
                }
            }
        }
        if (dup) {
            diagError(m_typeAliasFiles[i], ta->loc, "duplicate typealias '" + ta->name + "'");
        } else {
            TypeAliasInfo tai;
            tai.decl = ta;
            tai.sourceFile = m_typeAliasFiles[i];
            tai.isPublishedApi = hasPublishedApiAnnotation(ta->annotations, ta->visibility, m_typeAliasFiles[i]);
            tai.ownerModule = taOwnerMod;
            tai.ownerNamespace = taOwnerNs;
            tai.ownerFileId = taOwnerFid;
            tai.isDep = taIsDep;
            m_typeAliases[ta->name].push_back(std::move(tai));
        }
    }

    collectAndCheckTypes(mod);
    analyzeGenericRuntimeTypeUsage();
    for (auto& [taKey, taVec] : m_typeAliases) {
        (void)taKey;
        for (auto& info : taVec) {
            if (info.decl == nullptr || !info.decl->typeParams.empty() || info.resolved) {
                continue;
            }
            info.resolving = true;
            TypeId target = resolveTypeName(info.decl->targetType, info.sourceFile);
            info.resolving = false;
            info.resolved = true;
            info.resolvedType = target;
            if (!info.isDep && m_types.isValid(target)) {
                isTypeVisibleAndDegradeAnon(info.resolvedType, info.decl->visibility, info.decl->loc, info.sourceFile);
                checkSignatureVisibility(info.resolvedType, info.decl->visibility, info.isPublishedApi, info.decl->loc, info.sourceFile);
            }
        }
    }
    for (const auto& sig : m_funcSigs) {
        if (!sig.isPrelude && !sig.isDep) {
            validateOperatorFunc(sig, sig.sourceFile);
            validateInfixFunc(sig, sig.sourceFile);
        }
    }
    m_funcChecked.assign(m_funcSigs.size(), false);
    m_topLevelFuncsRegistered = true;
    // 若 std 模块注册了 Comparable<T>，将 String 注册为 Comparable<String>（运行时 itable 对齐 Comparable<AnyRef> 哈希）
    if (const auto* compTmpl = lookupGenericTypeTemplate("Comparable", m_sourceFile); compTmpl != nullptr && compTmpl->ownerModule == "std") {
        TypeId compStrTid = instantiateGenericType("Comparable", {m_types.stringType()}, SourceLoc{1, 1, 0, 0}, m_sourceFile);
        if (m_types.isValid(compStrTid)) {
            m_types.setTypeInterfaces(m_types.stringType(), {compStrTid});
        }
    }
    if (!m_analyzingDemands) {
        analyzeBoundGenericRuntimeDemands(files);
    }
    inferUntypedMemberProperties(mod);
    resolveDelegatedMemberProperties(mod);

    size_t baseTypeCount = m_typeOrder.size();
    for (size_t ti = 0; ti < baseTypeCount; ++ti) {
        auto& meta = m_structs[m_typeOrder[ti]];
        if (meta.typeParamBindings.empty()) {
            validateTypeInterfaceOverrides(meta, mod);
            synthesizeTypeSpecialMembers(meta, mod);
        }
    }

    uint32_t globalIdx = 0;
    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        if (m_allGlobals[i]->hasReceiver || m_allGlobals[i]->isConst) {
            continue;
        }
        const FileScope* gfs = fileScopeByPath(m_globalFiles[i]);
        if (gfs != nullptr && gfs->isDep) {
            continue;
        }
        checkGlobal(*m_allGlobals[i], globalIdx++, m_globalFiles[i], mod);
    }

    checkInterfaceDefaults(mod);
    checkExtensionPropBodies(mod);

    drainPendingGenericInstantiations(mod);
    for (size_t ti = 0; ti < baseTypeCount; ++ti) {
        auto& meta = m_structs[m_typeOrder[ti]];
        if (meta.isDep || !meta.typeParamBindings.empty()) {
            continue;
        }
        checkPropertyAccessors(meta, mod);
        if (meta.isSingleton) {
            checkSingletonInit(meta, mod);
        } else {
            checkTypePrimaryCtor(meta, mod);
            for (size_t si = 0; si < meta.secondaryCtorFuncIds.size(); ++si) {
                checkTypeSecondaryCtor(meta, si, meta.secondaryCtorFuncIds[si], mod);
            }
        }
    }

    drainPendingGenericInstantiations(mod);
    // 正式检查已结束且无需共享比较时，隔离上下文仅按模板调用需求检查普通函数。
    if (m_templatesOnly) {
        m_hirMod = nullptr;
        return;
    }
    const uint32_t baseFuncCount = static_cast<uint32_t>(m_funcSigs.size());
    for (uint32_t fid = 0; fid < baseFuncCount; ++fid) {
        if (!m_funcChecked[fid] && !m_funcSigs[fid].isDep && m_funcSigs[fid].astDecl != nullptr) {
            checkFunction(fid, mod);
        }
    }
    if (!m_sharedVerifyProbes.empty()) {
        runSharedGenericVerifyProbes(mod);
    }

    checkGenericTemplatesForPrivateDepLeaks();
    if (!m_proof)
        materializeSharedGenericExports(mod);
    drainPendingGenericInstantiations(mod);
    if ((!m_probingShared || (m_proof && !m_templatesOnly)) && !m_diag.hasErrors())
        materializeSharedFunctions(files, mod);
    checkInterfaceDefaults(mod);
    drainPendingGenericInstantiations(mod);
    if (!m_probingShared)
        prepareDeferredCallees(mod);
    m_hirMod = nullptr;
}

} // namespace yk
