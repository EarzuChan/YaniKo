#include "frontend/typechecker.hpp"

#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "yk_prelude_embed.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>

namespace yk {

TypeChecker::TypeChecker(std::string moduleName, std::string sourceFile, DiagnosticEngine& diag) : m_moduleName(std::move(moduleName)), m_sourceFile(std::move(sourceFile)), m_currentFile(m_sourceFile), m_diag(diag) {}

void TypeChecker::diagError(const std::string& file, const SourceLoc& loc, std::string msg) {
    m_diag.error(file.empty() ? m_sourceFile : file, loc, std::move(msg));
}

uint32_t TypeChecker::nextLoopId() {
    return m_nextLoopId++;
}

uint32_t TypeChecker::allocLocalId() {
    if (!m_state.captureBarriers.empty()) {
        const auto& b = m_state.captureBarriers.back();
        if (b.kind == CaptureBarrierKind::Lambda) {
            return m_state.activeLambdas[b.ctxIndex].nextLocalId++;
        }
        if (b.kind == CaptureBarrierKind::LocalFunc) {
            return m_localFuncs[m_state.activeLocalFuncs[b.ctxIndex].localFuncId]->nextLocalId++;
        }
    }
    return m_state.nextLocalId++;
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
    top.emplace(name, binding);
    return true;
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
    origin.isBoxed = lb.isBoxed;
    origin.isLateinit = lb.isLateinit;
    origin.semanticType = lb.type;
    if (lb.isBoxed) {
        origin.storageId = lb.boxLocalId;
        origin.storageIsParam = false;
        origin.storageType = lb.boxClassType;
    } else {
        origin.storageId = lb.id;
        origin.storageIsParam = lb.isParam;
        origin.storageType = lb.type;
    }
    return origin;
}

TypeChecker::CaptureOrigin TypeChecker::makeThisCaptureOrigin(const EnclosingThisCtx& tctx) const {
    CaptureOrigin origin;
    origin.kind = CaptureOrigin::Kind::This;
    origin.originScopeIdx = tctx.scopeIdx;
    origin.varName = "this";
    origin.storageId = tctx.localId;
    origin.storageIsParam = tctx.isParam;
    origin.storageType = tctx.structType;
    origin.semanticType = tctx.structType;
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
            } else {
                out->kind = HirExpr::Kind::ThisRef;
                out->symbolId = 0u;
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
    return wrapWithSmartCastIfNeeded(std::move(out), m_state.smartCasts);
}

std::unique_ptr<HirExpr> TypeChecker::buildThisRefExpr(const EnclosingThisCtx& tctx, const SourceLoc& loc) {
    CaptureOrigin origin = makeThisCaptureOrigin(tctx);
    return buildCapturedStorageReadExpr(origin, loc);
}

std::unique_ptr<HirExpr> TypeChecker::buildThisRefExpr(const SourceLoc& loc) {
    if (m_state.enclosingThisStack.empty()) {
        auto fallback = std::make_unique<HirExpr>();
        fallback->kind = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? HirExpr::Kind::LocalRef : HirExpr::Kind::ThisRef;
        fallback->symbolId = (m_state.inStructCtorOrInit && m_state.ctorSelfLocalId != INVALID_LIR_ID) ? m_state.ctorSelfLocalId : 0u;
        fallback->loc = loc;
        fallback->type = m_state.currentStructType;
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

bool TypeChecker::extractFunInterfaceMethodSig(TypeId ifaceType, InterfaceMethodSig& outSig) const {
    auto it = m_interfaces.find(ifaceType);
    if (it == m_interfaces.end() || !it->second.isFunInterface) {
        return false;
    }
    if (!it->second.abstractMethods.empty()) {
        outSig = it->second.abstractMethods[0];
        return true;
    }
    for (TypeId sup : it->second.allSupers) {
        auto sit = m_interfaces.find(sup);
        if (sit != m_interfaces.end() && !sit->second.abstractMethods.empty()) {
            outSig = sit->second.abstractMethods[0];
            return true;
        }
    }
    return false;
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
    TypeId fnType = m_types.internFunction(samSig.paramTypes, samSig.returnType);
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

    m_types.setTypeVTable(clsId, {VTableSlotInfo{samSig.slotHash, methodId}});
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

struct PreScanContext {
    std::vector<std::unordered_map<std::string, PreScanVar>> scopes;
    int barrierDepth = 0;
    std::unordered_set<const void*>& boxedDecls;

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
    void markIfCaptured(const std::string& name) {
        for (size_t i = scopes.size(); i > 0; --i) {
            auto it = scopes[i - 1].find(name);
            if (it != scopes[i - 1].end()) {
                if (it->second.isVar && barrierDepth > it->second.barrierDepth && it->second.declPtr != nullptr) {
                    boxedDecls.insert(it->second.declPtr);
                }
                return;
            }
        }
    }
};

void preScanExpr(const AstExpr* expr, PreScanContext& ctx);
void preScanStmt(const AstStmt* stmt, PreScanContext& ctx);
void preScanTypeDecl(const AstTypeDecl* st, PreScanContext& ctx, bool includeInit);

void preScanStmt(const AstStmt* stmt, PreScanContext& ctx) {
    if (stmt == nullptr) {
        return;
    }
    switch (stmt->kind) {
    case AstStmt::Kind::VarDecl:
        preScanExpr(stmt->initExpr.get(), ctx);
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
        preScanExpr(stmt->target.get(), ctx);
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
                ctx.declare(p.name, nullptr, false);
                preScanExpr(p.defaultValue.get(), ctx);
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
}

void preScanExpr(const AstExpr* expr, PreScanContext& ctx) {
    if (expr == nullptr) {
        return;
    }
    switch (expr->kind) {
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
    if (includeInit) {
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

void TypeChecker::collectBoxedVarDeclsForFunc(const AstFuncDecl& astFunc) {
    m_state.boxedVarDecls.clear();
    PreScanContext ctx{{}, 0, m_state.boxedVarDecls};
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
    PreScanContext ctx{{}, 0, m_state.boxedVarDecls};
    ctx.pushScope();
    preScanExpr(expr, ctx);
    ctx.popScope();
}

void TypeChecker::collectBoxedVarDeclsForTypeBody(const AstTypeDecl& st, bool includeInit, const AstExpr* extraExpr, const std::vector<AstParam>* extraParams) {
    m_state.boxedVarDecls.clear();
    PreScanContext ctx{{}, 0, m_state.boxedVarDecls};
    if (includeInit) {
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

const TypeChecker::GlobalInfo* TypeChecker::lookupGlobal(const std::string& name) const {
    auto it = m_globals.find(name);
    if (it == m_globals.end()) {
        return nullptr;
    }
    return &it->second;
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
            diagError(file, ann.loc, "@Native is only allowed on top-level functions");
        } else if (ann.name == "External" && !allowExternal) {
            diagError(file, ann.loc, "@External is only allowed on top-level functions");
        } else if ((ann.name == "Ptr" || ann.name == "MutPtr" || ann.name == "WStr" || ann.name == "CStr") && !allowParamModes) {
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
        auto it = m_constVals.find(expr.name);
        if (it != m_constVals.end()) {
            out = it->second;
            return true;
        }
        return false;
    }
    case AstExpr::Kind::MemberAccess:
        if (expr.object && expr.object->kind == AstExpr::Kind::Ident) {
            if (lookupBoundaryConstant(expr.object->name, expr.name, out)) {
                return true;
            }
        }
        return false;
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

TypeId TypeChecker::lookupNamedType(const std::string& name) const {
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
    return INVALID_TYPE_ID;
}

uint64_t TypeChecker::computeVSlotHash(const std::string& ifaceMangleName, const std::string& name, const std::vector<TypeId>& paramTypes, const TypeTable& types) {
    std::string key = "vslot:" + ifaceMangleName + "." + name + "(";
    for (size_t i = 0; i < paramTypes.size(); ++i) {
        if (i > 0) {
            key += ",";
        }
        key += std::to_string(types.get(paramTypes[i]).typeHash);
    }
    key += ")";
    return TypeTable::computeTypeHash(key);
}

TypeId TypeChecker::resolveTypeName(const AstTypeName& tn, const std::string& file) {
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

    if (tn.isReceiverFuncType) {
        diagError(file, tn.loc, "function types with receiver 'T.() -> R' are not supported in M2");
        return m_types.invalidType();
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
        return wrapNullableIfNeeded(m_types.internFunction(pTypes, retType));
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

    if (!tn.typeArgs.empty()) {
        diagError(file, tn.loc, "generic type arguments on '" + tn.name + "' are not supported in M2");
        return m_types.invalidType();
    }

    TypeId builtin = m_types.lookupBuiltin(tn.name);
    if (builtin != INVALID_TYPE_ID) {
        return wrapNullableIfNeeded(builtin);
    }
    TypeId found = lookupNamedType(tn.name);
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

void TypeChecker::collectAssignedFields(const AstExpr* expr, std::unordered_map<uint32_t, bool>& outAssigned, TypeId ownerType) const {
    if (expr == nullptr) {
        return;
    }
    auto sit = m_structs.find(ownerType);
    if (sit == m_structs.end()) {
        return;
    }
    const auto& meta = sit->second;
    if (expr->kind == AstExpr::Kind::Block) {
        for (const auto& st : expr->stmts) {
            if (st->kind == AstStmt::Kind::Assign && st->target) {
                const AstExpr* t = st->target.get();
                std::string fname;
                if (t->kind == AstExpr::Kind::Ident) {
                    fname = t->name;
                } else if (t->kind == AstExpr::Kind::MemberAccess && t->object && t->object->kind == AstExpr::Kind::This) {
                    fname = t->name;
                }
                if (!fname.empty()) {
                    auto pit = meta.props.find(fname);
                    if (pit != meta.props.end() && pit->second.hasBackingField) {
                        outAssigned[pit->second.physicalFieldIndex] = true;
                    }
                }
            }
            collectAssignedFields(st->body.get(), outAssigned, ownerType);
        }
        collectAssignedFields(expr->tailExpr.get(), outAssigned, ownerType);
    }
}

bool TypeChecker::isSameOrNestedTypeAccess(TypeId ownerType) const {
    if (!m_types.isValid(ownerType)) {
        return false;
    }
    TypeId cur = m_state.currentStructType;
    while (m_types.isValid(cur)) {
        if (cur == ownerType) {
            return true;
        }
        auto sit = m_structs.find(cur);
        if (sit == m_structs.end()) {
            break;
        }
        if (sit->second.companionTypeId == ownerType || sit->second.outerTypeId == ownerType) {
            return true;
        }
        cur = sit->second.outerTypeId;
    }
    return false;
}

bool TypeChecker::isTypeVisibleAndDegradeAnon(TypeId& ioType, AstVisibility vis, const SourceLoc& loc, const std::string& file) {
    (void)loc;
    (void)file;
    if (!m_types.isValid(ioType) || m_types.get(ioType).kind != TypeKind::Class) {
        return true;
    }
    auto sit = m_structs.find(ioType);
    if (sit != m_structs.end() && sit->second.isNoParentAnonymous && vis != AstVisibility::Private) {
        ioType = m_types.anyRefType();
        return true;
    }
    return true;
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
    if (ifaceItL != m_interfaces.end() && ifaceItL->second.isSealed && !ifaceItL->second.hasOpenSubInterface) {
        for (TypeId c : ifaceItL->second.transitiveSealedImplementors) {
            if (m_types.isSubtype(c, ur)) {
                return true;
            }
        }
        return false;
    }
    if (ifaceItR != m_interfaces.end() && ifaceItR->second.isSealed && !ifaceItR->second.hasOpenSubInterface) {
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
        auto wrap = std::make_unique<HirExpr>();
        wrap->kind = HirExpr::Kind::NullableWrap;
        wrap->loc = expr->loc;
        wrap->type = targetType;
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

void TypeChecker::reserveAllTypes(const AstTypeDecl& decl, const std::string& file, TypeId outerTypeId, bool isLocal) {
    if (decl.name == "<invalid>") {
        return;
    }
    std::string outerDisplay;
    std::string outerMangle;
    if (m_types.isValid(outerTypeId)) {
        outerDisplay = m_types.get(outerTypeId).name;
        outerMangle = m_types.get(outerTypeId).mangleName;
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
        mangleName = decl.name;
    }

    if (!isLocal && !decl.isAnonymous && decl.kind != AstTypeDeclKind::Companion) {
        if (!m_types.isValid(outerTypeId)) {
            if (m_types.lookupBuiltin(decl.name) != INVALID_TYPE_ID || m_typeByName.find(decl.name) != m_typeByName.end()) {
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
        im.isSealed = decl.isSealed;
        im.isFunInterface = decl.isFunInterface;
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
        meta.isData = decl.isData;
        meta.hasPrimaryCtor = decl.hasPrimaryCtor;
        meta.isSingleton = isObj;
        meta.isEnum = isEnum;
        meta.isNoParentAnonymous = (decl.isAnonymous && decl.superInterfaces.empty());
        meta.outerTypeId = outerTypeId;
        if (isObj) {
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
        reserveAllTypes(*nt, file, tid, isLocal);
    }
}

void TypeChecker::resolveSupertypesAndCheckInterfaces(HirModule& mod) {
    (void)mod;
    for (TypeId iid : m_ifaceOrder) {
        auto& im = m_interfaces[iid];
        if (im.resolved) {
            continue;
        }
        for (const auto& supTn : im.astDecl->superInterfaces) {
            TypeId supId = resolveTypeName(supTn, im.sourceFile);
            if (!m_types.isValid(supId)) {
                continue;
            }
            if (m_types.get(supId).kind != TypeKind::Interface) {
                diagError(im.sourceFile, supTn.loc, "interface '" + m_types.nameOf(iid) + "' can only extend interfaces, not '" + m_types.nameOf(supId) + "'");
                continue;
            }
            im.directSupers.push_back(supId);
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
        }
    }

    // 检查接口继承环并计算传递父接口集合
    std::unordered_map<TypeId, int> ifaceState;
    for (TypeId iid : m_ifaceOrder) {
        if (m_interfaces[iid].resolved) {
            ifaceState[iid] = 2;
        }
    }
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
    };
    for (TypeId iid : m_ifaceOrder) {
        if (ifaceState[iid] == 0) {
            dfsIface(dfsIface, iid);
        }
    }

    // 收集接口成员并校验 fun interface
    for (TypeId iid : m_ifaceOrder) {
        auto& im = m_interfaces[iid];
        if (im.resolved) {
            continue;
        }
        im.resolved = true;
        const auto& ast = *im.astDecl;
        const std::string& mangleName = m_types.get(iid).mangleName;

        for (const auto& f : ast.bodyFields) {
            rejectAlignAnnotation(f.annotations, im.sourceFile);
            if (f.initExpr != nullptr) {
                diagError(im.sourceFile, f.loc, "interface property '" + f.name + "' cannot have an initializer");
            }
            if (!f.hasTypeAnnot) {
                diagError(im.sourceFile, f.loc, "interface property '" + f.name + "' must declare an explicit type");
            }
            TypeId pt = f.hasTypeAnnot ? resolveTypeName(f.typeAnnot, im.sourceFile) : m_types.invalidType();
            PropMeta pm;
            pm.name = f.name;
            pm.loc = f.loc;
            pm.visibility = f.visibility;
            pm.isVal = f.isVal;
            pm.type = pt;
            pm.hasBackingField = false;
            pm.slotHashGet = computeVSlotHash(mangleName, "<get-" + f.name + ">", {}, m_types);
            if (!f.isVal) {
                pm.slotHashSet = computeVSlotHash(mangleName, "<set-" + f.name + ">", {pt}, m_types);
            }
            im.abstractProps[f.name] = pm;
            im.propOrder.push_back(f.name);
        }

        for (const auto& m : ast.methods) {
            rejectAlignAnnotation(m.annotations, im.sourceFile);
            if (m.body != nullptr) {
                diagError(im.sourceFile, m.loc, "interface default method implementations are not supported in M2 (requires M4)");
            }
            InterfaceMethodSig ms;
            ms.name = m.name;
            ms.loc = m.loc;
            ms.declaringInterface = iid;
            for (const auto& p : m.params) {
                rejectAlignAnnotation(p.annotations, im.sourceFile);
                ms.paramNames.push_back(p.name);
                ms.paramTypes.push_back(resolveTypeName(p.type, im.sourceFile));
            }
            ms.returnType = m.hasReturnType ? resolveTypeName(m.returnType, im.sourceFile) : m_types.unitType();
            ms.slotHash = computeVSlotHash(mangleName, m.name, ms.paramTypes, m_types);
            im.abstractMethods.push_back(std::move(ms));
        }

        if (im.isFunInterface) {
            size_t totalAbsMethods = im.abstractMethods.size();
            size_t totalAbsProps = im.abstractProps.size();
            for (TypeId sup : im.allSupers) {
                totalAbsMethods += m_interfaces[sup].abstractMethods.size();
                totalAbsProps += m_interfaces[sup].abstractProps.size();
            }
            if (totalAbsProps > 0 || totalAbsMethods != 1) {
                diagError(im.sourceFile, ast.loc, "'fun interface' '" + m_types.nameOf(iid) + "' must have exactly one abstract method and no abstract properties");
            }
        }
    }

    // 解析具体类型实现的接口列表并校验 sealed / fun 限制
    for (TypeId tid : m_typeOrder) {
        auto& meta = m_structs[tid];
        if (meta.resolved) {
            continue;
        }
        meta.resolved = true;
        if (meta.astDecl->superInterfaces.empty()) {
            continue;
        }
        std::vector<TypeId> ifaces;
        auto addUnique = [&](TypeId x) {
            for (TypeId e : ifaces) {
                if (e == x) {
                    return;
                }
            }
            ifaces.push_back(x);
        };
        for (const auto& supTn : meta.astDecl->superInterfaces) {
            TypeId supId = resolveTypeName(supTn, meta.sourceFile);
            if (!m_types.isValid(supId)) {
                continue;
            }
            if (m_types.get(supId).kind != TypeKind::Interface) {
                diagError(meta.sourceFile, supTn.loc, "classes and structs cannot inherit from '" + m_types.nameOf(supId) + "'; only interfaces are supported");
                continue;
            }
            const auto& supIm = m_interfaces[supId];
            if (meta.declKind == AstTypeDeclKind::Struct || meta.declKind == AstTypeDeclKind::Enum) {
                if (supIm.isSealed || supIm.isFunInterface) {
                    diagError(meta.sourceFile, supTn.loc, std::string(meta.declKind == AstTypeDeclKind::Enum ? "enum '" : "struct '") + m_types.nameOf(tid) + "' cannot implement sealed or fun interface '" + m_types.nameOf(supId) + "'");
                }
            } else if (meta.astDecl->isAnonymous && supIm.isSealed) {
                diagError(meta.sourceFile, supTn.loc, "anonymous object cannot implement sealed interface '" + m_types.nameOf(supId) + "'");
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
            }
            addUnique(supId);
            for (TypeId ts : supIm.allSupers) {
                addUnique(ts);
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
    bool isClass = (m_types.get(tid).kind == TypeKind::Class);
    bool isEnum = (m_types.get(tid).kind == TypeKind::Enum);

    auto registerFuncSig = [&](FuncSig sig, HirFunction hf) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        sig.id = id;
        hf.id = id;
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
                vm.fieldNames.push_back(vp.name);
                vm.fieldTypes.push_back(ft);
                vm.variantFieldIndices.push_back(static_cast<uint32_t>(vlay.fields.size()));
                vm.physicalFieldIndices.push_back(0u);
                EnumVariantFieldInfo vfi;
                vfi.name = vp.name;
                vfi.type = ft;
                vlay.fields.push_back(std::move(vfi));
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
        TypeId pt = resolveTypeName(pp.type, file);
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
                meta.primaryParamIsField.push_back(true);

                PropMeta pm;
                pm.name = pp.name;
                pm.loc = pp.loc;
                pm.visibility = pp.visibility;
                pm.setterVisibility = pp.visibility;
                pm.isVal = pp.isVal;
                pm.isOverride = pp.isOverride;
                pm.hasBackingField = true;
                pm.physicalFieldIndex = fidx;
                pm.type = pt;
                meta.props.emplace(pp.name, std::move(pm));
                meta.propOrder.push_back(pp.name);
            }
        } else {
            rejectAlignAnnotation(pp.annotations, file);
            meta.primaryParamIsField.push_back(false);
        }
    }

    for (const auto& bf : st.bodyFields) {
        if (seenNames.find(bf.name) != seenNames.end() || meta.props.find(bf.name) != meta.props.end()) {
            diagError(file, bf.loc, "duplicate property '" + bf.name + "' in type '" + m_types.nameOf(tid) + "'");
            continue;
        }
        TypeId ft = bf.hasTypeAnnot ? resolveTypeName(bf.typeAnnot, file) : m_types.invalidType();
        if (!bf.hasTypeAnnot && bf.initExpr) {
            ConstVal cv;
            if (evalConstExpr(*bf.initExpr, INVALID_TYPE_ID, cv, file)) {
                ft = cv.type;
            }
        }

        bool hasCustomGet = bf.getter.present;
        bool hasCustomSet = bf.setter.present && bf.setter.body != nullptr;
        bool hasBacking = (bf.initExpr != nullptr) || (!hasCustomGet && !hasCustomSet) || exprUsesFieldKeyword(bf.getter.body.get()) || exprUsesFieldKeyword(bf.setter.body.get());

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
        pm.isVal = bf.isVal;
        pm.isOverride = bf.isOverride;
        pm.hasBackingField = hasBacking;
        pm.isLateinit = bf.isLateinit;
        pm.type = ft;
        pm.hasCustomGetter = hasCustomGet;
        pm.hasCustomSetter = hasCustomSet;
        pm.astField = &bf;

        if (hasBacking && !isEnum) {
            uint32_t fidx = static_cast<uint32_t>(fields.size());
            seenNames.emplace(bf.name, fidx);
            meta.fieldIndexByName.emplace(bf.name, fidx);
            uint32_t fAlign = parseAlignAnnotation(bf.annotations, file);
            fields.push_back(StructFieldInfo{bf.name, ft, 0u, fAlign, bf.isVal, false});
            pm.physicalFieldIndex = fidx;
        } else {
            rejectAlignAnnotation(bf.annotations, file);
        }

        meta.props.emplace(bf.name, std::move(pm));
        meta.propOrder.push_back(bf.name);
    }

    if (isClass) {
        m_types.finalizeClassLayout(tid, std::move(fields));
    } else if (!isEnum) {
        m_types.finalizeStructLayout(tid, std::move(fields));
    }

    // 推断未写类型标注的属性（含带初始化器的体字段或自定义 getter）
    bool changed = false;
    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (pm.astField == nullptr || m_types.isValid(pm.type)) {
            continue;
        }
        const auto& bf = *pm.astField;
        if (bf.initExpr != nullptr) {
            FuncCheckState saved = std::move(m_state);
            m_state = FuncCheckState{};
            if (!saved.activeLocalTypes.empty()) {
                size_t keepN = std::min(saved.activeLocalTypes.back().barrierScopeDepth, saved.scopes.size());
                m_state.scopes.assign(saved.scopes.begin(), saved.scopes.begin() + static_cast<ptrdiff_t>(keepN));
                m_state.localFuncScopes.assign(saved.localFuncScopes.begin(), saved.localFuncScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localFuncScopes.size())));
                m_state.localTypeScopes.assign(saved.localTypeScopes.begin(), saved.localTypeScopes.begin() + static_cast<ptrdiff_t>(std::min(keepN, saved.localTypeScopes.size())));
                m_state.activeLocalTypes = std::move(saved.activeLocalTypes);
                m_state.activeLocalFuncs = std::move(saved.activeLocalFuncs);
            }
            pushScope();
            for (const auto& pp : st.primaryParams) {
                LocalBinding lb;
                lb.id = m_state.nextLocalId++;
                lb.isParam = true;
                lb.isVal = true;
                lb.type = resolveTypeName(pp.type, file);
                declareLocal(pp.name, lb, pp.loc);
            }
            auto inf = checkExpr(*bf.initExpr, INVALID_TYPE_ID, false);
            popScope();
            if (!m_state.activeLocalTypes.empty()) {
                saved.activeLocalTypes = std::move(m_state.activeLocalTypes);
                saved.activeLocalFuncs = std::move(m_state.activeLocalFuncs);
            }
            m_state = std::move(saved);
            if (m_types.isValid(inf->type) && inf->type != m_types.nothingType()) {
                pm.type = inf->type;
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
                    changed = true;
                }
            } else {
                diagError(file, bf.loc, "cannot infer type for property '" + bf.name + "'");
            }
        } else if (!bf.getter.present) {
            diagError(file, bf.loc, "property '" + bf.name + "' must declare a type or initializer");
        }
    }
    (void)changed;

    // 注册自定义属性访问器函数签名
    for (const auto& pname : meta.propOrder) {
        auto& pm = meta.props[pname];
        if (pm.hasCustomGetter && pm.astField != nullptr) {
            FuncSig gsig;
            gsig.name = m_types.get(tid).mangleName + ".<get-" + pm.name + ">";
            gsig.sourceFile = file;
            gsig.visibility = pm.visibility;
            gsig.isStructMethod = !isClass;
            gsig.isClassMethod = isClass;
            gsig.ownerStructType = tid;
            gsig.loc = pm.astField->getter.loc;
            gsig.paramNames.push_back("this");
            gsig.paramTypes.push_back(tid);
            gsig.paramDefaults.push_back(nullptr);
            if (m_types.isValid(pm.type)) {
                gsig.returnType = pm.type;
                gsig.returnTypeKnown = true;
            }
            HirFunction ghf;
            ghf.loc = gsig.loc;
            ghf.sourceFile = file;
            ghf.name = gsig.name;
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
            ssig.isStructMethod = !isClass;
            ssig.isClassMethod = isClass;
            ssig.isMutating = !isClass; // struct setter 隐式 mutating
            ssig.ownerStructType = tid;
            ssig.loc = pm.astField->setter.loc;
            ssig.paramNames = {"this", pm.astField->setter.paramName.empty() ? "value" : pm.astField->setter.paramName};
            ssig.paramTypes = {tid, pm.type};
            ssig.paramDefaults = {nullptr, nullptr};
            ssig.returnType = m_types.unitType();
            ssig.returnTypeKnown = true;
            HirFunction shf;
            shf.loc = ssig.loc;
            shf.sourceFile = file;
            shf.name = ssig.name;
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
    } else {
        if (st.hasPrimaryCtor || st.secondaryCtors.empty()) {
            FuncSig csig;
            csig.name = m_types.get(tid).mangleName + ".<init>";
            csig.sourceFile = file;
            csig.isCtor = true;
            csig.ownerStructType = tid;
            csig.returnType = tid;
            csig.returnTypeKnown = true;
            csig.loc = st.loc;
            HirFunction chf;
            chf.loc = st.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.returnType = tid;
            chf.isCtor = true;
            chf.ownerStructType = tid;
            for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
                TypeId pt = resolveTypeName(st.primaryParams[pi].type, file);
                csig.paramNames.push_back(st.primaryParams[pi].name);
                csig.paramTypes.push_back(pt);
                csig.paramDefaults.push_back(st.primaryParams[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), st.primaryParams[pi].loc, st.primaryParams[pi].name, pt});
            }
            meta.primaryCtorFuncId = registerFuncSig(std::move(csig), std::move(chf));
            if (m_funcChecked.size() <= meta.primaryCtorFuncId) {
                m_funcChecked.resize(meta.primaryCtorFuncId + 1, false);
            }
        }
        for (size_t si = 0; si < st.secondaryCtors.size(); ++si) {
            const auto& sc = st.secondaryCtors[si];
            FuncSig csig;
            csig.name = m_types.get(tid).mangleName + ".<ctor" + std::to_string(si) + ">";
            csig.sourceFile = file;
            csig.isCtor = true;
            csig.ownerStructType = tid;
            csig.returnType = tid;
            csig.returnTypeKnown = true;
            csig.loc = sc.loc;
            HirFunction chf;
            chf.loc = sc.loc;
            chf.sourceFile = file;
            chf.name = csig.name;
            chf.returnType = tid;
            chf.isCtor = true;
            chf.ownerStructType = tid;
            for (size_t pi = 0; pi < sc.params.size(); ++pi) {
                rejectAlignAnnotation(sc.params[pi].annotations, file);
                TypeId pt = resolveTypeName(sc.params[pi].type, file);
                csig.paramNames.push_back(sc.params[pi].name);
                csig.paramTypes.push_back(pt);
                csig.paramDefaults.push_back(sc.params[pi].defaultValue.get());
                chf.params.push_back(HirParam{static_cast<uint32_t>(pi), sc.params[pi].loc, sc.params[pi].name, pt});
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
        rejectAlignAnnotation(m.annotations, file);
        rejectInteropAnnotations(m.annotations, file);
        for (size_t pi = 0; pi < m.params.size(); ++pi) {
            rejectInteropAnnotations(m.params[pi].annotations, file);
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
        msig.isStructMethod = !isClass;
        msig.isClassMethod = isClass;
        msig.ownerStructType = tid;
        msig.loc = m.loc;
        msig.astDecl = &m;
        msig.paramNames.push_back("this");
        msig.paramTypes.push_back(tid);
        msig.paramDefaults.push_back(nullptr);

        HirFunction mhf;
        mhf.loc = m.loc;
        mhf.sourceFile = file;
        mhf.name = msig.name;
        mhf.isStructMethod = !isClass;
        mhf.isClassMethod = isClass;
        mhf.isMutating = m.isMutating;
        mhf.ownerStructType = tid;
        mhf.isExprBody = m.isExprBody;
        mhf.params.push_back(HirParam{0u, m.loc, "this", tid});

        for (size_t pi = 0; pi < m.params.size(); ++pi) {
            rejectAlignAnnotation(m.params[pi].annotations, file);
            TypeId pt = resolveTypeName(m.params[pi].type, file);
            msig.paramNames.push_back(m.params[pi].name);
            msig.paramTypes.push_back(pt);
            msig.paramDefaults.push_back(m.params[pi].defaultValue.get());
            mhf.params.push_back(HirParam{static_cast<uint32_t>(pi + 1), m.params[pi].loc, m.params[pi].name, pt});
        }
        if (m.hasReturnType) {
            msig.returnType = resolveTypeName(m.returnType, file);
            msig.returnTypeKnown = true;
        } else if (!m.isExprBody) {
            msig.returnType = m_types.unitType();
            msig.returnTypeKnown = true;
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
    }
}

void TypeChecker::collectAndCheckTypes(HirModule& mod) {
    // 第一步：为所有顶层与嵌套类型预留 TypeId
    for (size_t i = 0; i < m_allTypes.size(); ++i) {
        reserveAllTypes(*m_allTypes[i], m_typeFiles[i], INVALID_TYPE_ID, false);
    }

    // 第二步：解析接口继承与类型实现接口关系
    resolveSupertypesAndCheckInterfaces(mod);

    // 第三步：收集顶层变量与 const val
    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        const auto& g = *m_allGlobals[i];
        const std::string& file = m_globalFiles[i];
        GlobalInfo info;
        info.id = static_cast<uint32_t>(mod.globals.size());
        info.isVal = g.isVal;
        info.isConst = g.isConst;
        info.isLateinit = g.isLateinit;
        info.visibility = g.visibility;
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
        if (g.name != "<invalid>" && m_globals.find(g.name) != m_globals.end()) {
            diagError(file, g.loc, "redeclaration of top-level variable '" + g.name + "'");
        } else if (g.name != "<invalid>") {
            m_globals.emplace(g.name, info);
        }
        if (g.isConst && g.initExpr) {
            ConstVal cv;
            if (evalConstExpr(*g.initExpr, info.type, cv, file)) {
                if (m_types.isValid(info.type) && cv.type != info.type) {
                    diagError(file, g.loc, "type mismatch in 'const val': expected '" + m_types.nameOf(info.type) + "', got '" + m_types.nameOf(cv.type) + "'");
                } else {
                    info.type = cv.type;
                    if (g.name != "<invalid>") {
                        m_constVals[g.name] = cv;
                        m_globals[g.name].type = cv.type;
                    }
                }
            } else {
                diagError(file, g.loc, "'const val' initializer must be a compile-time constant expression");
            }
        }
        HirGlobalVar hg;
        hg.id = info.id;
        hg.loc = g.loc;
        hg.isVal = g.isVal;
        hg.isConst = g.isConst;
        hg.isLateinit = g.isLateinit;
        rejectInteropAnnotations(g.annotations, file);
        if (g.isConst) {
            rejectAlignAnnotation(g.annotations, file);
        } else {
            hg.explicitAlign = parseAlignAnnotation(g.annotations, file);
        }
        hg.name = g.name;
        hg.type = info.type;
        mod.globals.push_back(std::move(hg));
    }

    // 第四步：注册所有 struct / class / object / companion / enum 的字段、属性访问器、构造与方法
    for (TypeId tid : m_typeOrder) {
        registerTypeMembers(tid, mod);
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

    // 第五步：注册顶层函数（prelude + 用户函数）
    for (size_t i = 0; i < m_allFuncs.size(); ++i) {
        const auto& f = *m_allFuncs[i];
        const std::string& file = m_funcFiles[i];
        FuncSig sig;
        sig.name = f.name;
        sig.sourceFile = file;
        sig.visibility = f.visibility;
        sig.isPrelude = f.isPrelude;
        sig.isOperator = f.isOperator;
        sig.isInfix = f.isInfix;
        sig.loc = f.loc;
        sig.astDecl = &f;

        HirFunction hf;
        hf.loc = f.loc;
        hf.sourceFile = file;
        hf.name = f.name;
        hf.isPrelude = f.isPrelude;
        hf.isExprBody = f.isExprBody;

        // 解析 @Native("name") 与 @External("dll", name = "...") 注解
        rejectAlignAnnotation(f.annotations, file);
        rejectInteropAnnotations(f.annotations, file, true, true, false);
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
        if (sig.isExternal && (f.isMutating || f.isOverride || f.isOperator || f.isInfix)) {
            diagError(file, f.loc, "@External function '" + f.name + "' cannot use 'mutating', 'override', 'operator', or 'infix'");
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
            ExternalParamMode pmode = ExternalParamMode::Value;
            if (sig.isExternal) {
                bool hasMode = false;
                for (const auto& pann : f.params[pi].annotations) {
                    ExternalParamMode curMode = ExternalParamMode::Value;
                    if (pann.name == "Ptr") {
                        curMode = ExternalParamMode::Ptr;
                    } else if (pann.name == "MutPtr") {
                        curMode = ExternalParamMode::MutPtr;
                    } else if (pann.name == "WStr") {
                        curMode = ExternalParamMode::WStr;
                    } else if (pann.name == "CStr") {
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
                    diagError(file, f.params[pi].loc, "@MutPtr parameter '" + f.params[pi].name + "' cannot have a default value");
                }
                if (m_types.isValid(pt)) {
                    if (pmode == ExternalParamMode::WStr || pmode == ExternalParamMode::CStr) {
                        TypeId base = m_types.unwrapNullable(pt);
                        if (base != m_types.stringType()) {
                            diagError(file, f.params[pi].loc, "@" + std::string(pmode == ExternalParamMode::WStr ? "WStr" : "CStr") + " parameter '" + f.params[pi].name + "' must have type 'String' or 'String?'");
                        }
                    } else if (pmode == ExternalParamMode::Ptr) {
                        TypeId base = m_types.unwrapNullable(pt);
                        if (!isExternalCompatibleValueType(base, true)) {
                            diagError(file, f.params[pi].loc, "unsupported @Ptr parameter type '" + m_types.nameOf(pt) + "' in @External function");
                        }
                    } else if (pmode == ExternalParamMode::MutPtr) {
                        if (m_types.isNullable(pt)) {
                            diagError(file, f.params[pi].loc, "@MutPtr parameter '" + f.params[pi].name + "' cannot be nullable");
                        } else if (!isExternalCompatibleValueType(pt, true)) {
                            diagError(file, f.params[pi].loc, "unsupported @MutPtr parameter type '" + m_types.nameOf(pt) + "' in @External function");
                        }
                    } else {
                        TypeId base = m_types.unwrapNullable(pt);
                        if (base == m_types.stringType()) {
                            diagError(file, f.params[pi].loc, "raw 'String' parameter '" + f.params[pi].name + "' is not allowed in @External function; use @WStr or @CStr");
                        } else if (m_types.get(pt).kind == TypeKind::InlineArray) {
                            diagError(file, f.params[pi].loc, "'InlineArray' parameter '" + f.params[pi].name + "' cannot be passed by value in @External function; use @Ptr or @MutPtr");
                        } else if (!isExternalCompatibleValueType(pt, false)) {
                            diagError(file, f.params[pi].loc, "unsupported parameter type '" + m_types.nameOf(pt) + "' in @External function");
                        } else if (m_types.get(pt).kind == TypeKind::Struct && m_types.sizeOf(pt) > 16u) {
                            diagError(file, f.params[pi].loc, "by-value struct parameter '" + m_types.nameOf(pt) + "' (" + std::to_string(m_types.sizeOf(pt)) + " bytes) exceeds 16-byte limit in @External function; use @Ptr or @MutPtr");
                        }
                    }
                }
            }
            if (sig.isNative && !isAllowedNativeType(pt, false)) {
                diagError(file, f.params[pi].loc, "unsupported parameter type '" + m_types.nameOf(pt) + "' in @Native function");
            }
            sig.paramNames.push_back(f.params[pi].name);
            sig.paramTypes.push_back(pt);
            sig.paramDefaults.push_back(f.params[pi].defaultValue.get());
            sig.externalParamModes.push_back(pmode);
            hf.externalParamModes.push_back(pmode);
            hf.params.push_back(HirParam{static_cast<uint32_t>(pi), f.params[pi].loc, f.params[pi].name, pt, pmode});
        }
        if (f.hasReturnType) {
            sig.returnType = resolveTypeName(f.returnType, file);
            sig.returnTypeKnown = true;
        } else if (!f.isExprBody) {
            sig.returnType = m_types.unitType();
            sig.returnTypeKnown = true;
        }
        if (sig.isNative && !isAllowedNativeType(sig.returnType, true)) {
            diagError(file, f.loc, "unsupported return type '" + m_types.nameOf(sig.returnType) + "' in @Native function");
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
            if (f.isPrelude && f.name == "panic") {
                sig.isBuiltin = true;
                hf.isBuiltin = true;
            } else {
                diagError(file, f.loc, "function '" + f.name + "' must have a body");
            }
        }
        hf.returnType = sig.returnType;

        if (!f.isPrelude) {
            auto overIt = m_funcOverloads.find(f.name);
            if (overIt != m_funcOverloads.end()) {
                if (f.name == "main") {
                    diagError(file, f.loc, "duplicate entry point 'main' in module");
                } else {
                    for (uint32_t prevId : overIt->second) {
                        if (m_funcSigs[prevId].isPrelude && m_funcSigs[prevId].paramTypes == sig.paramTypes) {
                            diagError(file, f.loc, "cannot redeclare prelude function '" + f.name + "'");
                            break;
                        }
                        if (m_funcSigs[prevId].paramTypes == sig.paramTypes) {
                            diagError(file, f.loc, "conflicting overloads for function '" + f.name + "'");
                            break;
                        }
                    }
                }
            }
            if (f.name == "main") {
                if (!m_isRootNamespace) {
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

void TypeChecker::validateTypeInterfaceOverrides(StructMeta& meta, HirModule& mod) {
    TypeId tid = meta.typeId;
    const TypeInfo& tInfo = m_types.get(tid);
    bool isClass = (tInfo.kind == TypeKind::Class);
    const std::string& file = meta.sourceFile;
    const AstTypeDecl& stAst = *meta.astDecl;

    auto addSynthBridge = [&](const std::string& name, std::vector<HirParam> params, TypeId retType, std::unique_ptr<HirExpr> body, uint32_t localCount) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = id;
        sig.name = tInfo.mangleName + "." + name;
        sig.sourceFile = file;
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
        m_funcChecked.push_back(true);

        HirFunction hf;
        hf.id = id;
        hf.loc = stAst.loc;
        hf.sourceFile = file;
        hf.name = tInfo.mangleName + "." + name;
        hf.params = std::move(params);
        hf.returnType = retType;
        hf.isStructMethod = !isClass;
        hf.isClassMethod = isClass;
        hf.ownerStructType = tid;
        hf.body = std::move(body);
        hf.localCount = localCount;
        mod.functions.push_back(std::move(hf));
        return id;
    };

    std::unordered_map<uint32_t, bool> methodIsOverriding;
    std::unordered_map<std::string, bool> propIsOverriding;
    std::vector<VTableSlotInfo> vtable = tInfo.vtable;

    for (TypeId iid : tInfo.implementedInterfaces) {
        const auto& im = m_interfaces[iid];
        for (const auto& ms : im.abstractMethods) {
            uint32_t foundMid = INVALID_LIR_ID;
            auto oit = meta.methodOverloads.find(ms.name);
            if (oit != meta.methodOverloads.end()) {
                for (uint32_t mid : oit->second) {
                    const auto& msig = m_funcSigs[mid];
                    if (msig.paramTypes.size() == ms.paramTypes.size() + 1) {
                        bool paramsMatch = true;
                        for (size_t pi = 0; pi < ms.paramTypes.size(); ++pi) {
                            if (msig.paramTypes[pi + 1] != ms.paramTypes[pi]) {
                                paramsMatch = false;
                                break;
                            }
                        }
                        if (paramsMatch) {
                            foundMid = mid;
                            break;
                        }
                    }
                }
            }
            if (foundMid == INVALID_LIR_ID) {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' does not implement interface method '" + ms.name + "' from '" + m_types.nameOf(iid) + "'");
            } else {
                const auto& msig = m_funcSigs[foundMid];
                if (!msig.isOverride) {
                    diagError(file, msig.loc, "method '" + ms.name + "' implementing interface '" + m_types.nameOf(iid) + "' must be marked 'override'");
                }
                if (msig.returnType != ms.returnType && m_types.isValid(msig.returnType) && m_types.isValid(ms.returnType)) {
                    diagError(file, msig.loc, "return type of overriding method '" + ms.name + "' does not match interface '" + m_types.nameOf(iid) + "'");
                }
                methodIsOverriding[foundMid] = true;
                if (isClass) {
                    vtable.push_back(VTableSlotInfo{ms.slotHash, foundMid});
                }
            }
        }

        for (const auto& ipname : im.propOrder) {
            const auto& ipm = im.abstractProps.at(ipname);
            auto pit = meta.props.find(ipname);
            if (pit == meta.props.end()) {
                diagError(file, stAst.loc, "type '" + tInfo.name + "' does not implement interface property '" + ipname + "' from '" + m_types.nameOf(iid) + "'");
                continue;
            }
            auto& pm = pit->second;
            if (!pm.isOverride) {
                diagError(file, pm.loc, "property '" + ipname + "' implementing interface '" + m_types.nameOf(iid) + "' must be marked 'override'");
            }
            if (m_types.isValid(pm.type) && m_types.isValid(ipm.type) && pm.type != ipm.type) {
                diagError(file, pm.loc, "type of overriding property '" + ipname + "' does not match interface '" + m_types.nameOf(iid) + "'");
            }
            if (!ipm.isVal && pm.isVal) {
                diagError(file, pm.loc, "interface 'var' property '" + ipname + "' cannot be overridden by 'val'");
            }
            propIsOverriding[ipname] = true;
            if (isClass) {
                uint32_t getFn = pm.getterFuncId;
                if (getFn == INVALID_LIR_ID && pm.hasBackingField) {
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
                    getFn = addSynthBridge("<iface_get_" + pm.name + ">", {HirParam{0u, pm.loc, "this", tid}}, pm.type, std::move(blk), 1u);
                    pm.getterFuncId = getFn;
                }
                if (getFn != INVALID_LIR_ID) {
                    vtable.push_back(VTableSlotInfo{ipm.slotHashGet, getFn});
                }
                if (!ipm.isVal) {
                    uint32_t setFn = pm.setterFuncId;
                    if (setFn == INVALID_LIR_ID && pm.hasBackingField) {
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
                        setFn = addSynthBridge("<iface_set_" + pm.name + ">", {HirParam{0u, pm.loc, "this", tid}, HirParam{1u, pm.loc, "value", pm.type}}, m_types.unitType(), std::move(blk), 2u);
                        pm.setterFuncId = setFn;
                    }
                    if (setFn != INVALID_LIR_ID) {
                        vtable.push_back(VTableSlotInfo{ipm.slotHashSet, setFn});
                    }
                }
            }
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

    if (isClass) {
        m_types.setTypeVTable(tid, std::move(vtable));
    }
}

void TypeChecker::checkPropertyAccessors(StructMeta& meta, HirModule& mod) {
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
            m_state.activePropHasBackingField = pm.hasBackingField;

            LocalBinding thisLb;
            thisLb.id = m_state.nextLocalId++;
            thisLb.isParam = true;
            thisLb.isVal = true;
            thisLb.type = tid;
            declareLocal("this", thisLb, bf.getter.loc);
            m_state.enclosingThisStack.push_back(EnclosingThisCtx{tid, m_state.scopes.size() - 1, thisLb.id, true, isClass, false, false});

            bool gKnown = m_funcSigs[gFuncId].returnTypeKnown;
            TypeId gRet = m_funcSigs[gFuncId].returnType;
            m_state.currentReturnType = gKnown ? gRet : m_types.invalidType();
            if (bf.getter.isExprBody && bf.getter.body != nullptr) {
                TypeId exp = gKnown ? gRet : INVALID_TYPE_ID;
                auto bodyHir = checkExpr(*bf.getter.body, exp, false);
                if (!m_funcSigs[gFuncId].returnTypeKnown) {
                    if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                        m_funcSigs[gFuncId].returnType = bodyHir->type;
                        m_funcSigs[gFuncId].returnTypeKnown = true;
                        pm.type = bodyHir->type;
                    } else {
                        diagError(file, bf.getter.loc, "cannot infer getter type for property '" + pm.name + "'");
                    }
                } else if (m_types.isValid(bodyHir->type) && !m_types.isSubtype(bodyHir->type, m_funcSigs[gFuncId].returnType) && bodyHir->type != m_types.nothingType()) {
                    diagError(file, bf.getter.body->loc, "getter return type mismatch: expected '" + m_types.nameOf(m_funcSigs[gFuncId].returnType) + "', got '" + m_types.nameOf(bodyHir->type) + "'");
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
            mod.functions[gFuncId].localCount = m_state.nextLocalId;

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
            m_state.activePropHasBackingField = pm.hasBackingField;

            LocalBinding thisLb;
            thisLb.id = m_state.nextLocalId++;
            thisLb.isParam = true;
            thisLb.isVal = isClass;
            thisLb.type = tid;
            declareLocal("this", thisLb, bf.setter.loc);
            m_state.enclosingThisStack.push_back(EnclosingThisCtx{tid, m_state.scopes.size() - 1, thisLb.id, true, isClass, !isClass, false});

            LocalBinding valLb;
            valLb.id = m_state.nextLocalId++;
            valLb.isParam = true;
            valLb.isVal = true;
            valLb.type = pm.type;
            declareLocal(setterParamName, valLb, bf.setter.loc);

            m_state.currentReturnType = m_types.unitType();
            if (bf.setter.isExprBody && bf.setter.body != nullptr) {
                mod.functions[pm.setterFuncId].body = checkExpr(*bf.setter.body, m_types.unitType(), true);
            } else if (bf.setter.body != nullptr) {
                mod.functions[pm.setterFuncId].body = checkBlock(*bf.setter.body, m_types.unitType(), true);
            }
            mod.functions[pm.setterFuncId].localCount = m_state.nextLocalId;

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

    auto addSynthFunc = [&](const std::string& name, std::vector<HirParam> params, TypeId retType, std::unique_ptr<HirExpr> body, uint32_t localCount) -> uint32_t {
        uint32_t id = static_cast<uint32_t>(m_funcSigs.size());
        FuncSig sig;
        sig.id = id;
        sig.name = sInfo.mangleName + "." + name;
        sig.sourceFile = file;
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
        m_funcSigs.push_back(std::move(sig));
        m_funcChecked.push_back(true);

        HirFunction hf;
        hf.id = id;
        hf.loc = stAst.loc;
        hf.sourceFile = file;
        hf.name = sInfo.mangleName + "." + name;
        hf.params = std::move(params);
        hf.returnType = retType;
        hf.isStructMethod = !isClass;
        hf.isClassMethod = isClass;
        hf.ownerStructType = meta.typeId;
        hf.body = std::move(body);
        hf.localCount = localCount;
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

    // 为 class 填充 AnyRef 动态分派虚表槽位（toString / hashCode / equals）
    if (isClass) {
        std::vector<VTableSlotInfo> vtable = m_types.get(meta.typeId).vtable;
        if (meta.toStringFuncId != INVALID_LIR_ID) {
            vtable.push_back(VTableSlotInfo{0x594B5F56545F5453ULL, meta.toStringFuncId}); // YK_VSLOT_TO_STRING
        }
        if (meta.hashCodeFuncId != INVALID_LIR_ID) {
            vtable.push_back(VTableSlotInfo{0x594B5F56545F4843ULL, meta.hashCodeFuncId}); // YK_VSLOT_HASH_CODE
        }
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
            otherRef->type = meta.typeId;
            otherRef->symbolId = 1u;
            callEq->callArgs.push_back(HirCallArgInit{1u, std::move(otherRef)});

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
            vtable.push_back(VTableSlotInfo{0x594B5F56545F4551ULL, meta.anyEqualsFuncId}); // YK_VSLOT_EQUALS
        }
        m_types.setTypeVTable(meta.typeId, std::move(vtable));
    }
}

void TypeChecker::checkGlobal(const AstGlobalVarDecl& astGlobal, uint32_t globalId, const std::string& file, HirModule& mod) {
    FuncCheckState saved = std::move(m_state);
    m_state = FuncCheckState{};
    m_state.inGlobalInit = true;
    std::string savedFile = m_currentFile;
    m_currentFile = file;

    if (astGlobal.initExpr) {
        collectBoxedVarDeclsForExpr(astGlobal.initExpr.get());
    }

    TypeId annotType = mod.globals[globalId].type;
    if (astGlobal.initExpr) {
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
        auto it = m_globals.find(astGlobal.name);
        if (it != m_globals.end()) {
            it->second.type = finalType;
            it->second.initialized = true;
        }
    } else if (astGlobal.isLateinit) {
        auto it = m_globals.find(astGlobal.name);
        if (it != m_globals.end()) {
            it->second.initialized = true;
        }
    }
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

    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
        uint32_t pid = m_state.nextLocalId++;
        if (!st.primaryParams[pi].hasValVar) {
            LocalBinding lb;
            lb.id = pid;
            lb.isParam = true;
            lb.isVal = true;
            lb.type = m_funcSigs[funcId].paramTypes[pi];
            declareLocal(st.primaryParams[pi].name, lb, st.primaryParams[pi].loc);
        }
    }

    uint32_t selfLocalId = m_state.nextLocalId++;
    m_state.ctorSelfLocalId = selfLocalId;
    m_state.enclosingThisStack.push_back(EnclosingThisCtx{meta.typeId, m_state.scopes.size() - 1, selfLocalId, false, isClass, !isClass, true});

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
    if (isClass) {
        auto alloc = std::make_unique<HirExpr>();
        alloc->kind = HirExpr::Kind::ClassAlloc;
        alloc->loc = st.loc;
        alloc->type = meta.typeId;
        selfDecl->value = std::move(alloc);
    }
    bodyBlk->stmts.push_back(std::move(selfDecl));

    std::unordered_map<uint32_t, bool> assignedFields;
    uint32_t fldCounter = 0;
    for (size_t pi = 0; pi < st.primaryParams.size(); ++pi) {
        if (st.primaryParams[pi].hasValVar) {
            uint32_t fidx = fldCounter++;
            assignedFields[fidx] = true;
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

    for (const auto& item : st.initOrder) {
        if (item.kind == AstStructMemberItem::Kind::Field) {
            const auto& bf = st.bodyFields[item.index];
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                continue;
            }
            uint32_t fidx = it->second;
            assignedFields[fidx] = true;
            TypeId fType = m_types.get(meta.typeId).fields[fidx].type;
            auto initVal = checkExpr(*bf.initExpr, fType, false);
            if (m_types.isValid(fType) && m_types.isValid(initVal->type) && !m_types.isSubtype(initVal->type, fType) && initVal->type != m_types.nothingType()) {
                diagError(file, bf.initExpr->loc, "type mismatch in field '" + bf.name + "': expected '" + m_types.nameOf(fType) + "', got '" + m_types.nameOf(initVal->type) + "'");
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
            collectAssignedFields(st.initBlocks[item.index].get(), assignedFields, meta.typeId);
            auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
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
        assignedFields[fidx] = true;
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

    if (isClass) {
        for (const auto& pname : meta.propOrder) {
            const auto& pm = meta.props[pname];
            if (pm.hasBackingField && !pm.isLateinit && !assignedFields[pm.physicalFieldIndex]) {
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
    mod.functions[funcId].localCount = m_state.nextLocalId;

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

    std::unordered_map<uint32_t, bool> assignedFields;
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
        std::vector<uint32_t> evalOrder;
        auto delViews = buildCallArgViews(sc.delegateArgs, nullptr, "");
        if (matchOverload(cands, delViews, nullptr, matchedId, evalOrder, sc.loc, m_types.nameOf(meta.typeId)) == 0) {
            const auto& dsig = m_funcSigs[matchedId];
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
            delCall->callArgs = checkAndOrderCallArgs(delViews, userPT, userPN, userPD, false);
            m_state.inStructCtorOrInit = true;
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
                assignedFields[fidx] = true;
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
                    assignedFields[fidx] = true;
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
                    collectAssignedFields(st.initBlocks[item.index].get(), assignedFields, meta.typeId);
                    auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
                    auto stExpr = std::make_unique<HirStmt>();
                    stExpr->kind = HirStmt::Kind::Expr;
                    stExpr->expr = std::move(blkHir);
                    bodyBlk->stmts.push_back(std::move(stExpr));
                }
            }
        }
    }

    if (sc.body) {
        if (!sc.hasDelegateThis) {
            collectAssignedFields(sc.body.get(), assignedFields, meta.typeId);
        }
        auto userBody = checkBlock(*sc.body, m_types.unitType(), true);
        auto stExpr = std::make_unique<HirStmt>();
        stExpr->kind = HirStmt::Kind::Expr;
        stExpr->loc = sc.body->loc;
        stExpr->expr = std::move(userBody);
        bodyBlk->stmts.push_back(std::move(stExpr));
    }

    if (isClass && !sc.hasDelegateThis && !st.hasPrimaryCtor) {
        for (const auto& pname : meta.propOrder) {
            const auto& pm = meta.props[pname];
            if (pm.hasBackingField && !pm.isLateinit && !assignedFields[pm.physicalFieldIndex]) {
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
    mod.functions[funcId].localCount = m_state.nextLocalId;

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
    auto alloc = std::make_unique<HirExpr>();
    alloc->kind = HirExpr::Kind::ClassAlloc;
    alloc->loc = st.loc;
    alloc->type = meta.typeId;
    selfDecl->value = std::move(alloc);
    bodyBlk->stmts.push_back(std::move(selfDecl));

    std::unordered_map<uint32_t, bool> assignedFields;
    for (const auto& item : st.initOrder) {
        if (item.kind == AstStructMemberItem::Kind::Field) {
            const auto& bf = st.bodyFields[item.index];
            auto it = meta.fieldIndexByName.find(bf.name);
            if (it == meta.fieldIndexByName.end() || !bf.initExpr) {
                continue;
            }
            uint32_t fidx = it->second;
            assignedFields[fidx] = true;
            TypeId fType = sInfo.fields[fidx].type;
            auto initVal = checkExpr(*bf.initExpr, fType, false);
            if (m_types.isValid(fType) && m_types.isValid(initVal->type) && !m_types.isSubtype(initVal->type, fType) && initVal->type != m_types.nothingType()) {
                diagError(file, bf.initExpr->loc, "type mismatch in field '" + bf.name + "': expected '" + m_types.nameOf(fType) + "', got '" + m_types.nameOf(initVal->type) + "'");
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
            collectAssignedFields(st.initBlocks[item.index].get(), assignedFields, meta.typeId);
            auto blkHir = checkBlock(*st.initBlocks[item.index], m_types.unitType(), true);
            auto stExpr = std::make_unique<HirStmt>();
            stExpr->kind = HirStmt::Kind::Expr;
            stExpr->loc = st.initBlocks[item.index]->loc;
            stExpr->expr = std::move(blkHir);
            bodyBlk->stmts.push_back(std::move(stExpr));
        }
    }

    for (const auto& pname : meta.propOrder) {
        const auto& pm = meta.props[pname];
        if (pm.hasBackingField && !pm.isLateinit && !assignedFields[pm.physicalFieldIndex]) {
            diagError(file, pm.loc, "property '" + pm.name + "' must be initialized");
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
    mod.functions[funcId].localCount = m_state.nextLocalId;

    m_state.enclosingThisStack.pop_back();
    popScope();
    m_currentFile = savedFile;
    m_state = std::move(saved);
}

TypeId TypeChecker::checkLocalOrAnonType(const AstTypeDecl& decl, bool isAnonymous, TypeId expectedType) {
    (void)expectedType;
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

    // 先推入捕获屏障再注册与推断成员（确保无类型注解的属性初值也能捕获外层 val/参数）
    size_t barrierDepth = m_state.scopes.size();
    m_state.activeLocalTypes.push_back(ActiveLocalTypeCtx{tid, barrierDepth, {}});
    m_state.captureBarriers.push_back(CaptureBarrier{CaptureBarrierKind::LocalType, barrierDepth, m_state.activeLocalTypes.size() - 1});

    registerTypeMembers(tid, *m_hirMod);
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

void TypeChecker::checkFunction(uint32_t funcId, HirModule& mod) {
    if (funcId >= m_funcChecked.size() || m_funcChecked[funcId]) {
        return;
    }
    if (m_funcSigs[funcId].astDecl == nullptr || m_funcSigs[funcId].checking) {
        return;
    }
    m_funcSigs[funcId].checking = true;

    const AstFuncDecl& astFunc = *m_funcSigs[funcId].astDecl;
    const std::string file = m_funcSigs[funcId].sourceFile.empty() ? m_sourceFile : m_funcSigs[funcId].sourceFile;
    const bool isMethod = m_funcSigs[funcId].isStructMethod || m_funcSigs[funcId].isClassMethod;
    const TypeId ownerStructType = m_funcSigs[funcId].ownerStructType;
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
    m_state = FuncCheckState{};
    bool isLocalOwner = false;
    if (m_types.isValid(ownerStructType)) {
        for (const auto& lt : saved.activeLocalTypes) {
            if (lt.typeId == ownerStructType) {
                isLocalOwner = true;
                break;
            }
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
    } else if (!isNative && !isExternal && !isBuiltin) {
        collectBoxedVarDeclsForFunc(astFunc);
    }
    m_currentFile = file;
    pushScope();

    if (isMethod) {
        m_state.currentStructType = ownerStructType;
        m_state.inClass = isClassMethod;
        m_state.inStructMutating = isMutating;
        LocalBinding thisLb;
        thisLb.id = m_state.nextLocalId++;
        thisLb.isParam = true;
        thisLb.isVal = !isMutating;
        thisLb.type = ownerStructType;
        declareLocal("this", thisLb, astFunc.loc);
        m_state.enclosingThisStack.push_back(EnclosingThisCtx{ownerStructType, m_state.scopes.size() - 1, thisLb.id, true, isClassMethod, isMutating, false});
    }

    size_t paramStart = isMethod ? 1 : 0;
    for (size_t pi = 0; pi < astFunc.params.size(); ++pi) {
        LocalBinding lb;
        lb.id = m_state.nextLocalId++;
        lb.isParam = true;
        lb.isVal = true;
        lb.type = initialParamTypes[paramStart + pi];
        declareLocal(astFunc.params[pi].name, lb, astFunc.params[pi].loc);
    }

    m_state.currentReturnType = initialRetKnown ? initialRetType : m_types.invalidType();

    if (isNative || isExternal || isBuiltin) {
        mod.functions[funcId].localCount = m_state.nextLocalId;
        if (isMethod) {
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
        m_funcSigs[funcId].checking = false;
        m_funcChecked[funcId] = true;
        return;
    }

    if (astFunc.isExprBody) {
        TypeId expected = initialRetKnown ? initialRetType : m_types.invalidType();
        auto bodyHir = checkExpr(*astFunc.body, expected, false);
        if (!m_funcSigs[funcId].returnTypeKnown) {
            TypeId inferredRet = m_types.invalidType();
            if (m_types.isValid(bodyHir->type) && bodyHir->type != m_types.nothingType()) {
                inferredRet = bodyHir->type;
            } else if (bodyHir->type == m_types.nothingType()) {
                diagError(file, astFunc.loc, "cannot infer return type of expression-body function from 'Nothing'");
            }
            m_funcSigs[funcId].returnType = inferredRet;
            m_funcSigs[funcId].returnTypeKnown = true;
            isTypeVisibleAndDegradeAnon(m_funcSigs[funcId].returnType, astFunc.visibility, astFunc.loc, file);
            TypeId finalRet = m_funcSigs[funcId].returnType;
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

    mod.functions[funcId].localCount = m_state.nextLocalId;
    if (isMethod) {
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
    m_funcSigs[funcId].checking = false;
    m_funcChecked[funcId] = true;
}

HirModule TypeChecker::check(const AstModule& userAst) {
    HirModule mod;
    mod.moduleName = m_moduleName;
    mod.sourceFile = m_sourceFile;
    m_hirMod = &mod;
    m_isRootNamespace = true;
    if (userAst.hasNamespace) {
        size_t dotPos = userAst.namespaceName.find('.');
        std::string firstSeg = (dotPos == std::string::npos) ? userAst.namespaceName : userAst.namespaceName.substr(0, dotPos);
        if (firstSeg != m_moduleName) {
            diagError(m_sourceFile, userAst.namespaceLoc, "namespace '" + userAst.namespaceName + "' must start with module name '" + m_moduleName + "'");
        }
        m_isRootNamespace = (userAst.namespaceName == m_moduleName);
    }

    m_allGlobals.clear();
    m_allTypes.clear();
    m_allFuncs.clear();
    m_globalFiles.clear();
    m_typeFiles.clear();
    m_funcFiles.clear();
    m_typeByName.clear();
    m_structs.clear();
    m_interfaces.clear();
    m_typeOrder.clear();
    m_ifaceOrder.clear();
    m_ownedAnonDecls.clear();
    m_localFuncs.clear();
    m_varBoxClasses.clear();
    m_samWrappers.clear();
    m_nextLocalFuncId = 0;
    m_nextLambdaId = 1;
    m_nextBoxClassId = 1;
    m_nextSamClassId = 1;
    m_nextLocalTypeUniqueId = 1;
    m_nextLoopId = 1;

    DiagnosticEngine preDiag("std/prelude/Prelude.yk");
    Lexer preLex(builtinPreludeSource(), preDiag);
    Parser preParser(preLex.tokenize(), preDiag, true);
    m_preludeAst = preParser.parseModule();
    for (const auto& d : preDiag.items()) {
        diagError("std/prelude/Prelude.yk", SourceLoc{d.line, d.column, 0, 0}, d.message);
    }
    for (auto& f : m_preludeAst.functions) {
        f.isPrelude = true;
        f.sourceFile = "std/prelude/Prelude.yk";
    }

    for (const auto& g : m_preludeAst.globals) {
        m_allGlobals.push_back(&g);
        m_globalFiles.push_back("std/prelude/Prelude.yk");
    }
    for (const auto& s : m_preludeAst.structs) {
        m_allTypes.push_back(&s);
        m_typeFiles.push_back("std/prelude/Prelude.yk");
    }
    for (const auto& f : m_preludeAst.functions) {
        m_allFuncs.push_back(&f);
        m_funcFiles.push_back("std/prelude/Prelude.yk");
    }

    for (const auto& g : userAst.globals) {
        m_allGlobals.push_back(&g);
        m_globalFiles.push_back(m_sourceFile);
    }
    for (const auto& s : userAst.structs) {
        m_allTypes.push_back(&s);
        m_typeFiles.push_back(m_sourceFile);
    }
    for (const auto& f : userAst.functions) {
        m_allFuncs.push_back(&f);
        m_funcFiles.push_back(m_sourceFile);
    }

    collectAndCheckTypes(mod);
    m_funcChecked.assign(m_funcSigs.size(), false);

    size_t baseTypeCount = m_typeOrder.size();
    for (size_t ti = 0; ti < baseTypeCount; ++ti) {
        auto& meta = m_structs[m_typeOrder[ti]];
        validateTypeInterfaceOverrides(meta, mod);
        synthesizeTypeSpecialMembers(meta, mod);
    }

    for (size_t i = 0; i < m_allGlobals.size(); ++i) {
        checkGlobal(*m_allGlobals[i], static_cast<uint32_t>(i), m_globalFiles[i], mod);
    }

    for (size_t ti = 0; ti < baseTypeCount; ++ti) {
        auto& meta = m_structs[m_typeOrder[ti]];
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

    for (uint32_t fid = 0; fid < static_cast<uint32_t>(m_funcSigs.size()); ++fid) {
        if (!m_funcChecked[fid] && m_funcSigs[fid].astDecl != nullptr) {
            checkFunction(fid, mod);
        }
    }

    m_hirMod = nullptr;
    mod.types = m_types;
    return mod;
}

} // namespace yk
